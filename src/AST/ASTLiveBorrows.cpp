#include "AST/ASTLiveBorrows.h"

#include "AST/ASTPlaceExpr.h"
#include "AST/ASTReturnedPlace.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/ForStatementNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LoopControlNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <utility>

namespace
{
    typedef AST::LiveBorrows::Names Names;
    typedef AST::LiveBorrows::Live Live;

    // a path past this many steps is cut to its prefix, which names more: what keeps a loop's fixpoint finite
    constexpr size_t k_deepest_path = 8;

    // more buffers than this inside one value are named as the whole of it
    constexpr size_t k_most_leaves = 64;

    // rounds of a loop's fixpoint before it is refused rather than settled
    constexpr size_t k_rounds = 64;

    // thrown from anywhere in the walk, caught where it began
    struct Found
    {
        AST::BorrowConflict conflict;
    };

    bool same_path(const AST::AccessPath &a, const AST::AccessPath &b)
    {
        return a.root == b.root && a.projections == b.projections;
    }

    void add(Names &into, AST::AccessPath path)
    {
        if (path.projections.size() > k_deepest_path) {
            path.projections.resize(k_deepest_path);
        }

        for (const AST::AccessPath &known : into) {
            if (same_path(known, path)) {
                return;
            }
        }

        into.push_back(std::move(path));
    }

    void add_all(Names &into, const Names &from)
    {
        for (const AST::AccessPath &path : from) {
            add(into, path);
        }
    }

    bool same_names(const Names &a, const Names &b)
    {
        if (a.size() != b.size()) {
            return false;
        }

        return std::all_of(a.begin(), a.end(), [&](const AST::AccessPath &path) {
            return std::any_of(b.begin(), b.end(), [&](const AST::AccessPath &other) { return same_path(path, other); });
        });
    }

    // storage it cannot follow overlaps everything; two roots are two storages; one root, the access rule
    bool overlaps(const AST::AccessPath &a, const AST::AccessPath &b)
    {
        if (a.root == nullptr || b.root == nullptr) {
            return true;
        }

        if (a.root != b.root) {
            return false;
        }

        return AST::path_overlap(a, b) != AST::Overlap::t_disjoint;
    }

    const AST::AccessPath *first_overlap(const Names &written, const Names &named)
    {
        for (const AST::AccessPath &a : written) {
            for (const AST::AccessPath &b : named) {
                if (overlaps(a, b)) {
                    return &a;
                }
            }
        }

        return nullptr;
    }

    std::string written_name(const AST::AccessPath &path)
    {
        return path.root != nullptr ? fmt::format("'{}'", path.root->name_full()) : std::string("storage a law cannot follow");
    }

    bool is_pointer_decl(const AST::VarDeclNode &decl)
    {
        return decl.has_type() && decl.type().is_pointer();
    }

    // the static a place is in, past the `&` it may be taken with, or null
    AST::StaticPropertyExprNode *static_of(AST::ExprNode *place)
    {
        while (place != nullptr) {
            place = AST::strip_implicit_casts(place);

            switch (place->get_node_type()) {
                case AST::NodeType::n_expr_static_property:
                    return static_cast<AST::StaticPropertyExprNode *>(place);

                case AST::NodeType::n_expr_addrof:
                    place = static_cast<AST::AddrOfExprNode *>(place)->operand;
                    break;

                case AST::NodeType::n_expr_deref:
                    place = static_cast<AST::DerefExprNode *>(place)->operand;
                    break;

                case AST::NodeType::n_expr_peel:
                    place = static_cast<AST::PointerValueNode *>(place)->operand;
                    break;

                case AST::NodeType::n_member_access: {
                    place = static_cast<AST::MemberAccessNode *>(place)->base_expr();
                    break;
                }

                case AST::NodeType::n_expr_index: {
                    auto *index = static_cast<AST::IndexExprNode *>(place);
                    place = index->element_call != nullptr && !index->element_call->arguments.empty()
                        ? index->element_call->arguments[0]
                        : index->base;
                    break;
                }

                default:
                    return nullptr;
            }
        }

        return nullptr;
    }

    // what reading the stale value would be wrong about, for a law or for the program
    const char *stale_reading(bool lifetimes)
    {
        return lifetimes ? "which may then read storage that is gone" : "which a law would read as what it named before";
    }

    std::string holder_phrase(const AST::VarDeclNode &holder, bool lifetimes)
    {
        const std::string &name = holder.name_full();

        if (name.rfind("$__it", 0) == 0) {
            return lifetimes ? "a 'foreach' over it runs, which may then step through storage that is gone"
                             : "a 'foreach' over it runs, which a law would read as what it held before";
        }

        if (name.rfind("$__", 0) == 0) {
            return fmt::format("a value that names its storage is read after it, {}", stale_reading(lifetimes));
        }

        return fmt::format("'{}', which names its storage, is read after it, {}", name, stale_reading(lifetimes));
    }
};

void AST::LiveBorrows::conflict(std::string what, const AST::Node *at)
{
    throw Found { BorrowConflict { std::move(what), at } };
}

std::string AST::LiveBorrows::held_write(AST::ExprNode &held)
{
    const VarDeclNode *holder = AST::place_root_of(&held);
    const std::string name = holder != nullptr ? fmt::format("'{}'", holder->name_full()) : std::string("a value");

    return fmt::format("a write through the borrow {} holds, which changes storage another value owns", name);
}

std::optional<AST::BorrowConflict> AST::LiveBorrows::conflict_in(const AST::FunctionDeclNode &decl)
{
    if (decl.body == nullptr) {
        return std::nullopt;
    }

    const auto read = [&](Reading reading) {
        return walk(decl.body->children, decl.args, decl.has_receiver() && !decl.args.empty() ? decl.args.front() : nullptr, decl.body, reading);
    };

    std::optional<BorrowConflict> found = read({});

    // a producer's obligation covers calls no law reads, where two of its borrow parameters may be one
    // storage: read again with each the other wherever their types allow, and only the value it makes
    // read after it
    if (!found.has_value() && !_lifetimes && _ask.params_may_alias && _ask.params_may_alias(decl)) {
        Names *returned = std::exchange(_returned, nullptr);
        found = read({ .aliased = true, .all_read_after = false });
        _returned = returned;
    }

    return found;
}

std::optional<AST::BorrowConflict> AST::LiveBorrows::walk(
    const AST::NodeReferenceList &body,
    const std::vector<AST::VarDeclNode *> &params,
    const AST::VarDeclNode *receiver,
    const AST::Node *at,
    Reading reading
)
{
    _locals.clear();
    _pending.clear();
    _parameters.clear();
    _aliases.clear();
    _exit.clear();

    // a borrow parameter is the root of the storage it lends, and the caller reads it again
    for (const VarDeclNode *arg : params) {
        if (arg != nullptr && is_pointer_decl(*arg)) {
            _parameters.push_back(arg);

            if (reading.all_read_after || arg == receiver) {
                _exit.push_back(arg);
            }
        }
    }

    try {
        _locals.read(body, _exit);

        if (_locals.unsettled() != nullptr) {
            conflict("a loop whose reads do not settle", _locals.unsettled());
        }

        // what a parameter holds may name its own storage; anything else it names is outside the body
        State state;

        for (const VarDeclNode *arg : params) {
            if (arg == nullptr || !arg->has_type()) {
                continue;
            }

            const AccessPath root { const_cast<VarDeclNode *>(arg), {} };

            if (is_pointer_decl(*arg)) {
                state.points[arg] = { root };
                state.holds[arg] = self_named(root, arg->type().pointee());
            }
            else {
                state.holds[arg] = self_named(root, arg->type());
            }
        }

        // two borrow parameters may be one storage, and what one holds may name another
        for (const VarDeclNode *arg : reading.aliased ? params : std::vector<VarDeclNode *> {}) {
            if (arg == nullptr || !arg->has_type()) {
                continue;
            }

            const ValueType held = is_pointer_decl(*arg) ? arg->type().pointee() : arg->type();

            for (const VarDeclNode *other : _parameters) {
                if (other == arg) {
                    continue;
                }

                const AccessPath root { const_cast<VarDeclNode *>(other), {} };

                // `other` may be storage inside what `arg` addresses: each is then the other's
                if (is_pointer_decl(*arg)) {
                    Names inside;
                    paths_of_type(AccessPath { const_cast<VarDeclNode *>(arg), {} }, held, other->type().pointee(), inside);

                    if (!inside.empty()) {
                        add_all(_aliases[other], inside);
                        add(_aliases[arg], root);
                    }
                }

                if (_ask.borrows(held)) {
                    add(state.holds[arg], root);
                }
            }
        }

        block(body, state, nullptr);

        if (state.reachable) {
            check_leaving(nullptr, state, at);
        }
    }
    catch (Found &found) {
        _locals.clear();
        _pending.clear();
        return found.conflict;
    }

    _locals.clear();
    return std::nullopt;
}

std::optional<AST::BorrowConflict> AST::LiveBorrows::conflict_in(AST::ExprNode &expr)
{
    _locals.clear();
    _pending.clear();
    _parameters.clear();
    _aliases.clear();
    _exit.clear();

    try {
        State state;
        eval(&expr, state, {});
    }
    catch (Found &found) {
        _pending.clear();
        return found.conflict;
    }

    return std::nullopt;
}

// ------------------------------------------------------------------------------------------
// what each local may name: forwards over the statements

void AST::LiveBorrows::block(const AST::NodeReferenceList &list, State &state, Exits *loop)
{
    for (size_t i = 0; i < list.size() && state.reachable; i++) {
        if (list[i].has()) {
            statement(*list[i].node(), state, loop);
        }
    }
}

void AST::LiveBorrows::declare(const AST::VarDeclNode &decl, const Value &value, State &state)
{
    if (is_pointer_decl(decl)) {
        Names addressed = value.addr.empty() ? value.names : value.addr;
        state.points[&decl] = std::move(addressed);
        return;
    }

    // a value of a type that names nothing holds no name, whatever made it
    state.holds[&decl] = decl.has_type() && !_ask.borrows(decl.type()) ? Names {} : value.names;
}

void AST::LiveBorrows::join(State &into, const State &from)
{
    if (!from.reachable) {
        return;
    }

    if (!into.reachable) {
        into = from;
        return;
    }

    for (const auto &[decl, names] : from.points) {
        add_all(into.points[decl], names);
    }

    for (const auto &[decl, names] : from.holds) {
        add_all(into.holds[decl], names);
    }
}

bool AST::LiveBorrows::same_state(const State &a, const State &b)
{
    typedef std::unordered_map<const VarDeclNode *, Names> Map;

    const auto same_map = [](const Map &x, const Map &y) {
        for (const auto &[decl, names] : x) {
            const auto other = y.find(decl);

            if (other == y.end() ? !names.empty() : !same_names(names, other->second)) {
                return false;
            }
        }

        for (const auto &[decl, names] : y) {
            if (!names.empty() && x.find(decl) == x.end()) {
                return false;
            }
        }

        return true;
    };

    return a.reachable == b.reachable && same_map(a.points, b.points) && same_map(a.holds, b.holds);
}

AST::LiveBorrows::State AST::LiveBorrows::unreachable()
{
    State state;
    state.reachable = false;
    return state;
}

void AST::LiveBorrows::statement(AST::Node &node, State &state, Exits *loop)
{
    switch (node.get_node_type()) {
        case NodeType::n_func_return: {
            auto &returned = static_cast<ReturnNode &>(node);
            const Value value = eval(returned.expr, state, _exit);

            if (_returned != nullptr) {
                add_all(*_returned, value.names);
            }

            // the unwind ends what the frame owns, with the value it returns waiting for the caller
            _pending.push_back(Pending { value.names, "the value it returns" });

            for (const NodeReference &drop : returned.unwind) {
                if (drop.has()) {
                    statement(*drop.node(), state, loop);
                }
            }

            _pending.pop_back();
            check_leaving(&value, state, &node);
            state.reachable = false;
            return;
        }

        case NodeType::n_loop_control: {
            auto &leaving = static_cast<LoopControlNode &>(node);

            // the frames it leaves end before it jumps
            for (const NodeReference &drop : leaving.unwind) {
                if (drop.has()) {
                    statement(*drop.node(), state, loop);
                }
            }

            if (loop != nullptr) {
                join(leaving.kind == LoopControlKind::t_break ? loop->broke : loop->continued, state);
            }

            state.reachable = false;
            return;
        }

        case NodeType::n_vardecl: {
            auto &local = static_cast<VarDeclNode &>(node);
            const Value value = eval(local.init_expr, state, LiveLocals::without(_locals.after(&node), &local));
            declare(local, value, state);
            return;
        }

        case NodeType::n_assign: {
            auto &assignment = static_cast<AssignNode &>(node);
            const VarDeclNode *replaced = LiveLocals::replaced_local(assignment.target);
            const Live live = LiveLocals::without(_locals.after(&node), replaced);

            // a law has no name for the storage, whoever reads it after
            if (ExprNode *held = _lifetimes ? nullptr : AST::held_address_in(assignment.target)) {
                conflict(held_write(*held), &node);
            }

            Live while_value = live;

            if (replaced == nullptr) {
                LiveLocals::unite(while_value, LiveLocals::reads(assignment.target));
            }

            const Value arriving = eval(assignment.value_expr, state, while_value);

            // what stands in the brackets of the place runs behind the value, and may write what others name
            if (replaced == nullptr) {
                _pending.push_back(Pending { arriving.names, "the value it stores" });
                eval(assignment.target, state, live);
                _pending.pop_back();
            }

            const Names written = place_paths(assignment.target, state);
            check_write(written, state, live, 0, &node, false, assignment.target != nullptr && may_give_back(assignment.target->result_type()));

            // a value of a type that names nothing leaves no name where it is stored
            const bool names = assignment.target == nullptr || _ask.borrows(assignment.target->result_type());

            if (replaced != nullptr) {
                state.holds[replaced] = names ? arriving.names : Names {};
                return;
            }

            for (const AccessPath &path : names ? written : Names {}) {
                if (path.root != nullptr) {
                    add_all(state.holds[path.root], arriving.names);
                }
            }

            return;
        }

        case NodeType::n_if_statement: {
            auto &branch = static_cast<IfStatementNode &>(node);
            eval(branch.condition, state, _locals.after(branch.condition));

            State other = state;

            if (branch.if_scope != nullptr) {
                block(branch.if_scope->children, state, loop);
            }

            if (branch.else_scope != nullptr) {
                block(branch.else_scope->children, other, loop);
            }

            join(state, other);
            return;
        }

        case NodeType::n_scope:
            block(static_cast<ScopeNode &>(node).children, state, loop);
            return;

        case NodeType::n_while_statement:
        case NodeType::n_for_statement: {
            const bool is_for = node.get_node_type() == NodeType::n_for_statement;
            ExprNode *condition = is_for ? static_cast<ForStatementNode &>(node).condition : static_cast<WhileStatementNode &>(node).condition;
            ScopeNode *body = is_for ? static_cast<ForStatementNode &>(node).loop_scope : static_cast<WhileStatementNode &>(node).loop_scope;
            ScopeNode *step = is_for ? static_cast<ForStatementNode &>(node).step : nullptr;

            const State entry = state;
            State head = entry;

            for (size_t round = 0; round < k_rounds; round++) {
                State tested = head;
                eval(condition, tested, _locals.after(condition));

                Exits exits { unreachable(), unreachable() };
                State round_end = tested;

                if (body != nullptr) {
                    block(body->children, round_end, &exits);
                }

                join(round_end, exits.continued);

                if (step != nullptr && round_end.reachable) {
                    block(step->children, round_end, loop);
                }

                State next = entry;
                join(next, round_end);

                if (same_state(next, head)) {
                    state = tested;
                    join(state, exits.broke);
                    return;
                }

                head = std::move(next);
            }

            conflict("a loop whose borrows do not settle", &node);
        }

        case NodeType::n_guard: {
            auto &guard = static_cast<GuardNode &>(node);
            const bool protocol = guard.presence_test != nullptr;
            ExprNode *tested = protocol ? guard.presence_test : guard.tested();
            const Value subject = eval(tested, state, _locals.after(tested));

            // the reason it failed, named in the else arm, is the subject's
            if (guard.failure != nullptr) {
                declare(*guard.failure, subject, state);
            }

            State absent = state;

            if (guard.else_scope != nullptr) {
                block(guard.else_scope->children, absent, loop);
            }

            if (guard.decl != nullptr) {
                const Value bound = protocol ? eval(guard.decl->init_expr, state, LiveLocals::without(_locals.after(&node), guard.decl)) : subject;
                declare(*guard.decl, bound, state);
            }

            join(state, absent);
            return;
        }

        case NodeType::n_release:
            return;

        default:
            if (AST::make_ref(&node).is_expression_node()) {
                eval(static_cast<ExprNode *>(&node), state, _locals.after(&node));
            }

            return;
    }
}

// ------------------------------------------------------------------------------------------
// what an expression names, in the order it is evaluated

AST::LiveBorrows::Names AST::LiveBorrows::contents(const Names &paths, State &state)
{
    Names held;

    for (const AccessPath &path : paths) {
        if (path.root == nullptr) {
            add(held, path);
            continue;
        }

        const auto known = state.holds.find(path.root);

        if (known != state.holds.end()) {
            add_all(held, known->second);
        }
    }

    return held;
}

AST::LiveBorrows::Names AST::LiveBorrows::names_of(const AST::VarDeclNode &decl, State &state)
{
    if (is_pointer_decl(decl)) {
        const auto known = state.points.find(&decl);

        if (known == state.points.end()) {
            return {};
        }

        // a parameter's reads see every write to what it addresses: only what is held there goes stale,
        // and another parameter it may be
        if (LiveLocals::contains(_parameters, &decl)) {
            Names named = contents(known->second, state);

            if (const auto aliased = _aliases.find(&decl); aliased != _aliases.end()) {
                add_all(named, aliased->second);
            }

            return named;
        }

        Names named = known->second;
        add_all(named, contents(named, state));
        return named;
    }

    const auto known = state.holds.find(&decl);
    return known != state.holds.end() ? known->second : Names {};
}

AST::LiveBorrows::Names AST::LiveBorrows::place_paths(AST::ExprNode *place, State &state)
{
    if (place == nullptr) {
        return {};
    }

    // no body a law reads writes one
    if (static_of(place) != nullptr) {
        return {};
    }

    // through an address a value holds: what that value may name
    if (ExprNode *held = AST::held_address_in(place)) {
        Names named = contents(place_paths(held, state), state);
        return named.empty() ? Names { AccessPath {} } : named;
    }

    const AccessPath path = AST::access_path_of(place);

    if (!path.is_known()) {
        return { AccessPath {} };
    }

    // a pointer local names no storage of its own: the place is in what it addresses
    if (!is_pointer_decl(*path.root)) {
        return { path };
    }

    const auto addressed = state.points.find(path.root);

    if (addressed == state.points.end()) {
        return { AccessPath {} };
    }

    Names found;

    for (AccessPath base : addressed->second) {
        base.projections.insert(base.projections.end(), path.projections.begin(), path.projections.end());
        add(found, std::move(base));
    }

    return found;
}

void AST::LiveBorrows::check_write(const Names &written, State &state, const Live &live, size_t pending, const AST::Node *at, bool ends, bool gives_back)
{
    // a value's lifetime is broken only where its storage ends or may be given back
    if (written.empty() || (_lifetimes && !ends && !gives_back)) {
        return;
    }

    const char *act = ends ? "the end of" : "a write to";

    for (size_t i = 0; i < pending && i < _pending.size(); i++) {
        if (const AccessPath *path = first_overlap(written, _pending[i].names)) {
            const std::string what = fmt::format(
                "{} {} while {} names its storage, {}",
                act, written_name(*path), _pending[i].where, stale_reading(_lifetimes)
            );

            conflict(what, at);
        }
    }

    for (const VarDeclNode *holder : live) {
        if (const AccessPath *path = first_overlap(written, names_of(*holder, state))) {
            conflict(fmt::format("{} {} while {}", act, written_name(*path), holder_phrase(*holder, _lifetimes)), at);
        }
    }
}

AST::LiveBorrows::Value AST::LiveBorrows::eval(AST::ExprNode *expr, State &state, const Live &after)
{
    if (expr == nullptr) {
        return {};
    }

    const ValueType type = expr->result_type();
    const bool borrows = _ask.borrows(type);

    // a value of a type that names nothing, whatever its operands named
    const auto answer = [&](Names named) -> Value {
        if (!borrows) {
            return {};
        }

        if (type.is_pointer()) {
            Names addressed = named;
            add_all(named, contents(addressed, state));
            return Value { std::move(addressed), std::move(named) };
        }

        return Value { {}, std::move(named) };
    };

    switch (expr->get_node_type()) {
        case NodeType::n_varref: {
            auto &read = static_cast<VarRefNode &>(*expr);

            if (!read.is_var()) {
                return {};
            }

            const VarDeclNode &decl = read.get_var().decl();

            if (is_pointer_decl(decl)) {
                const auto known = state.points.find(&decl);
                Names addressed = known != state.points.end() ? known->second : Names {};
                Names named = addressed;
                add_all(named, contents(addressed, state));
                return Value { std::move(addressed), std::move(named) };
            }

            Value read_value { {}, borrows ? names_of(decl, state) : Names {} };
            check_handed_over(expr, state, after);
            return read_value;
        }

        case NodeType::n_expr_addrof: {
            auto &taken = static_cast<AddrOfExprNode &>(*expr);
            eval(taken.operand, state, after);

            Names addressed = place_paths(taken.operand, state);
            Names named = addressed;
            add_all(named, contents(addressed, state));
            return Value { std::move(addressed), std::move(named) };
        }

        case NodeType::n_expr_deref: {
            ExprNode *operand = static_cast<DerefExprNode &>(*expr).operand;
            const Value through = eval(operand, state, after);

            if (operand == nullptr || !operand->result_type().is_pointer()) {
                return through;
            }

            return answer(contents(through.addr, state));
        }

        case NodeType::n_expr_peel:
            return eval(static_cast<PointerValueNode &>(*expr).operand, state, after);

        case NodeType::n_expr_move:
            return eval(static_cast<MoveExprNode &>(*expr).operand, state, after);

        case NodeType::n_member_access: {
            const NodeReference &base = static_cast<MemberAccessNode &>(*expr).get_base_node();

            if (!base.is_expression_node()) {
                return {};
            }

            auto *base_expr = static_cast<ExprNode *>(base.node());
            const Value whole = eval(base_expr, state, after);

            // a field of what an address points at holds what is stored there
            Value field = answer(base_expr->result_type().is_pointer() ? contents(whole.addr, state) : whole.names);
            check_handed_over(expr, state, after);
            return field;
        }

        case NodeType::n_expr_index: {
            auto &index = static_cast<IndexExprNode &>(*expr);

            // the element operator answers where the element is; read as a value, it is what is held there
            if (index.element_call != nullptr) {
                const Value element = eval_call(*index.element_call, state, after);
                return type.is_pointer() ? element : answer(contents(element.addr, state));
            }

            Live while_base = after;
            LiveLocals::unite(while_base, LiveLocals::reads_of(index.indices, 0));
            const Value whole = eval(index.base, state, while_base);

            for (size_t i = 0; i < index.indices.size(); i++) {
                Live while_index = after;
                LiveLocals::unite(while_index, LiveLocals::reads_of(index.indices, i + 1));
                eval(index.indices[i], state, while_index);
            }

            return answer(index.base != nullptr && index.base->result_type().is_pointer() ? contents(whole.addr, state) : whole.names);
        }

        case NodeType::n_expr_call:
            return eval_call(static_cast<FunctionCallExprNode &>(*expr), state, after);

        case NodeType::n_type_cast:
            return answer(eval(static_cast<TypeCastNode &>(*expr).expr, state, after).names);

        case NodeType::n_expr_unary:
            return answer(eval(static_cast<UnaryExprNode &>(*expr).expr, state, after).names);

        case NodeType::n_expr_binary:
        case NodeType::n_expr_null_coalesce: {
            const bool binary = expr->get_node_type() == NodeType::n_expr_binary;
            ExprNode *lhs = binary ? static_cast<BinaryExprNode &>(*expr).lhs : static_cast<NullCoalesceExprNode &>(*expr).lhs;
            ExprNode *rhs = binary ? static_cast<BinaryExprNode &>(*expr).rhs : static_cast<NullCoalesceExprNode &>(*expr).rhs;

            Live while_left = after;
            LiveLocals::unite(while_left, LiveLocals::reads(rhs));
            const Value left = eval(lhs, state, while_left);

            // the left operand waits for the right one
            _pending.push_back(Pending { left.names, "an operand waiting for the other" });
            const Value right = eval(rhs, state, after);
            _pending.pop_back();

            Names named = left.names;
            add_all(named, right.names);
            return answer(std::move(named));
        }

        case NodeType::n_expr_match: {
            auto &matched = static_cast<MatchExprNode &>(*expr);

            if (matched.subject == nullptr) {
                return {};
            }

            Live while_subject = after;
            LiveLocals::unite(while_subject, LiveLocals::reads(expr));
            declare(*matched.subject, eval(matched.subject->init_expr, state, while_subject), state);

            Names named;

            for (const MatchExprNode::Arm &arm : matched.arms) {
                Live while_arm = after;
                LiveLocals::unite(while_arm, LiveLocals::reads(arm.value));

                // the bindings, then the arm's value
                if (arm.scope != nullptr) {
                    for (const NodeReference &child : arm.scope->children) {
                        if (child.has() && child.node()->get_node_type() == NodeType::n_vardecl) {
                            auto &binding = static_cast<VarDeclNode &>(*child.node());
                            declare(binding, eval(binding.init_expr, state, while_arm), state);
                        }
                        else if (child.has() && child.is_expression_node()) {
                            eval(static_cast<ExprNode *>(child.node()), state, while_arm);
                        }
                    }
                }

                add_all(named, eval(arm.value, state, after).names);

                // the storage of the arm itself, and not only what is stored in it
                if (matched.arm_yields_address(arm)) {
                    add_all(named, place_paths(arm.value, state));
                }
            }

            return answer(std::move(named));
        }

        case NodeType::n_expr_temp_bind: {
            auto &bind = static_cast<TemporaryBindExprNode &>(*expr);

            for (size_t i = 0; i < bind.temporaries.size(); i++) {
                VarDeclNode *temporary = bind.temporaries[i];

                if (temporary == nullptr) {
                    continue;
                }

                Live while_temporary = after;
                LiveLocals::unite(while_temporary, LiveLocals::reads(bind.body));

                for (size_t j = i + 1; j < bind.temporaries.size(); j++) {
                    LiveLocals::unite(while_temporary, LiveLocals::reads(bind.temporaries[j] != nullptr ? bind.temporaries[j]->init_expr : nullptr));
                }

                for (const NodeReference &statement : bind.statements) {
                    LiveLocals::unite(while_temporary, LiveLocals::reads(statement.has() ? statement.node() : nullptr));
                }

                declare(*temporary, eval(temporary->init_expr, state, while_temporary), state);
            }

            // a collection filled in place: each append into the temporary
            for (size_t i = 0; i < bind.statements.size(); i++) {
                if (!bind.statements[i].has() || !bind.statements[i].is_expression_node()) {
                    continue;
                }

                Live while_statement = after;
                LiveLocals::unite(while_statement, LiveLocals::reads(bind.body));

                for (size_t j = i + 1; j < bind.statements.size(); j++) {
                    LiveLocals::unite(while_statement, LiveLocals::reads(bind.statements[j].has() ? bind.statements[j].node() : nullptr));
                }

                eval(static_cast<ExprNode *>(bind.statements[i].node()), state, while_statement);
            }

            const Value made = eval(bind.body, state, after);

            // the temporaries end once the value is made, which waits for whatever reads it
            _pending.push_back(Pending { made.names, "the value it makes" });

            for (const NodeReference &drop : bind.teardown) {
                if (drop.has() && drop.is_expression_node()) {
                    eval(static_cast<ExprNode *>(drop.node()), state, after);
                }
            }

            _pending.pop_back();
            return made;
        }

        // nothing in them is stored anywhere a program can write
        case NodeType::n_null:
        case NodeType::n_literal:
        case NodeType::n_literal_float:
        case NodeType::n_literal_int:
        case NodeType::n_literal_bool:
        case NodeType::n_literal_string:
        case NodeType::n_expr_void:
        case NodeType::n_expr_function_ref:
        case NodeType::n_expr_generic_value:
        case NodeType::n_expr_constant_data:
            return {};

        // no body a law reads writes one
        case NodeType::n_expr_static_property:
            return {};

        // a law reads none of these, and one that is lent, or kept, may name anything
        case NodeType::n_expr_array_literal:
        case NodeType::n_expr_map_literal:
        case NodeType::n_expr_chain_base:
        case NodeType::n_expr_optional_chain:
        case NodeType::n_expr_indirect_call:
        case NodeType::n_expr_closure:
        case NodeType::n_expr_class_alloc:
        case NodeType::n_expr_retain:
        case NodeType::n_expr_strong:
        case NodeType::n_expr_instanceof:
        case NodeType::n_expr_const_ref:
        case NodeType::n_expr_const:
        case NodeType::n_string_interpolation:
            return _lifetimes ? Value {} : answer({ AccessPath {} });

        case NodeType::n_void:
        case NodeType::n_scope:
        case NodeType::n_operator:
        case NodeType::n_vardecl:
        case NodeType::n_const_decl:
        case NodeType::n_var:
        case NodeType::n_assign:
        case NodeType::n_type:
        case NodeType::n_release:
        case NodeType::n_func_decl:
        case NodeType::n_func_return:
        case NodeType::n_if_statement:
        case NodeType::n_const_if:
        case NodeType::n_guard:
        case NodeType::n_while_statement:
        case NodeType::n_for_statement:
        case NodeType::n_loop_control:
        case NodeType::n_foreach:
        case NodeType::n_namespace_decl:
        case NodeType::n_use_decl:
        case NodeType::n_type_alias:
        case NodeType::n_namespace:
        case NodeType::n_attribute:
        case NodeType::n_type_decl:
            break;
    }

    // no operand is a statement
    conflict("a statement where a value is read", expr);
}

AST::LiveBorrows::Value AST::LiveBorrows::eval_call(AST::FunctionCallExprNode &call, State &state, const Live &after)
{
    const FunctionDeclNode *decl = call.decl;
    const size_t below = _pending.size();
    const std::string callee = decl != nullptr ? decl->func_name() : std::string("a call");
    const std::string where = fmt::format("an argument of '{}' waiting for the call", callee);
    std::vector<Value> args;

    // each argument in turn, the ones before it waiting for the call
    for (size_t i = 0; i < call.arguments.size(); i++) {
        Live while_argument = after;
        LiveLocals::unite(while_argument, LiveLocals::reads_of(call.arguments, i + 1));
        args.push_back(eval(call.arguments[i], state, while_argument));
        _pending.push_back(Pending { args.back().names, where });
    }

    std::vector<Names> written(args.size());

    if (decl != nullptr) {
        for (size_t i = 0; i < args.size() && i < decl->args.size(); i++) {
            const LentWrite lent = decl->args[i] != nullptr ? _ask.writes(*decl, i) : LentWrite {};

            if (!lent.any) {
                continue;
            }

            if (ExprNode *held = _lifetimes || lent.ends ? nullptr : AST::held_address_in(call.arguments[i], true)) {
                conflict(held_write(*held), &call);
            }

            // what it writes: the whole of what the argument addresses, or the fields it writes there
            for (const AccessPath &base : args[i].addr) {
                if (lent.whole || lent.fields.empty() || base.root == nullptr) {
                    add(written[i], base);
                    continue;
                }

                for (const std::string &field : lent.fields) {
                    AccessPath into = base;
                    into.projections.push_back(Projection::of_field(field));
                    add(written[i], std::move(into));
                }
            }

            // an argument that is no address it could follow
            if (args[i].addr.empty() && !args[i].names.empty()) {
                written[i] = args[i].names;
            }

            const bool gives_back = lent.reallocates || lent_gives_back(*decl->args[i], lent);
            const bool counts = !_lifetimes || lent.ends || gives_back;

            Names held = contents(args[i].addr, state);

            // to a program, storage it cannot follow holds nothing it can say
            if (_lifetimes) {
                held.erase(std::remove_if(held.begin(), held.end(), [](const AccessPath &path) { return path.root == nullptr; }), held.end());
            }

            // what the storage it writes holds may name that storage, which a teardown ends with it
            if (const AccessPath *path = lent.ends || !counts ? nullptr : first_overlap(written[i], held)) {
                const std::string what = fmt::format(
                    "a call to '{}', which writes through {} while what is stored there names it",
                    callee, written_name(*path)
                );

                conflict(what, &call);
            }

            for (size_t j = 0; j < args.size() && counts; j++) {
                if (j == i) {
                    continue;
                }

                if (const AccessPath *path = first_overlap(written[i], args[j].names)) {
                    const std::string what = fmt::format(
                        "a call to '{}', which writes through {} and is handed something else that names it",
                        callee, written_name(*path)
                    );

                    conflict(what, &call);
                }
            }

            check_write(written[i], state, after, below, &call, lent.ends, gives_back);
        }

        // fields it moves out of its receiver end there
        if (!decl->receiver_consumed_paths.empty() && !args.empty()) {
            Names ended;

            for (const auto &consumed : decl->receiver_consumed_paths) {
                for (AccessPath base : args[0].addr) {
                    for (const std::string &field : consumed) {
                        base.projections.push_back(Projection::of_field(field));
                    }

                    add(ended, std::move(base));
                }
            }

            check_write(ended, state, after, below, &call, true);
        }

        // a container or struct written through now names what it was handed beside it
        for (size_t i = 0; i < args.size() && i < decl->args.size(); i++) {
            if (written[i].empty() || decl->args[i] == nullptr || !_ask.borrows(decl->args[i]->type().pointee())) {
                continue;
            }

            const bool copies = _ask.stores_values(*decl);
            Names arriving;

            for (size_t j = 0; j < args.size(); j++) {
                if (j == i) {
                    continue;
                }

                const bool lent = j < decl->args.size() && decl->args[j] != nullptr && decl->args[j]->type().is_pointer();
                add_all(arriving, copies && lent ? contents(args[j].addr, state) : args[j].names);
            }

            for (const AccessPath &path : args[i].addr) {
                if (path.root != nullptr) {
                    add_all(state.holds[path.root], arriving);
                }
            }
        }
    }

    _pending.resize(below);

    const ValueType returned = call.result_type();

    if (!_ask.borrows(returned)) {
        return {};
    }

    // an address of the receiver, or of one of its fields, where the body says only that. a `ptr<T>` it
    // answers is a value read out of the field, not the field's address
    const bool class_receiver = decl != nullptr && decl->has_receiver() && !decl->args.empty() && decl->args[0] != nullptr
        && decl->args[0]->has_type() && decl->args[0]->type().is_pointer() && decl->args[0]->type().pointee().is_class();

    if (returned.is_pointer() && !returned.is_nullable() && decl != nullptr && decl->has_receiver() && !args.empty()
        && !(_lifetimes && class_receiver)) {
        const BorrowResult result = AST::borrow_result_of(const_cast<FunctionDeclNode *>(decl));

        if (result.kind != BorrowResultKind::t_none && !args[0].addr.empty()) {
            Names addressed;

            for (AccessPath base : args[0].addr) {
                for (const std::string &field : result.path) {
                    base.projections.push_back(Projection::of_field(field));
                }

                add(addressed, std::move(base));
            }

            Names named = addressed;
            add_all(named, contents(addressed, state));
            return Value { std::move(addressed), std::move(named) };
        }
    }

    // a value its body says names only fields of what it is lent: those, and whatever each argument holds
    if (!returned.is_pointer() && decl != nullptr && _ask.summarizes && _ask.summarizes(*decl)) {
        if (const std::optional<Names> summary = summary_of(*decl)) {
            Names named;
            bool followed = true;

            for (size_t i = 0; i < args.size(); i++) {
                const bool lent = i < decl->args.size() && decl->args[i] != nullptr && is_pointer_decl(*decl->args[i]);
                add_all(named, lent ? contents(args[i].addr, state) : args[i].names);
            }

            for (const AccessPath &path : *summary) {
                const auto param = std::find(decl->args.begin(), decl->args.end(), path.root);
                const size_t index = static_cast<size_t>(param - decl->args.begin());

                if (param == decl->args.end() || index >= args.size() || args[index].addr.empty()) {
                    followed = false;
                    break;
                }

                for (AccessPath base : args[index].addr) {
                    base.projections.insert(base.projections.end(), path.projections.begin(), path.projections.end());
                    add(named, std::move(base));
                }
            }

            if (followed) {
                return Value { {}, std::move(named) };
            }
        }
    }

    Names named;

    // a view, window or cursor names a buffer: one an argument's storage owns, or one it holds a name of
    if (!returned.is_pointer() && decl != nullptr && !holds_raw_address(returned)) {
        for (size_t i = 0; i < args.size(); i++) {
            const VarDeclNode *param = i < decl->args.size() ? decl->args[i] : nullptr;

            if (param == nullptr || !is_pointer_decl(*param)) {
                add_all(named, args[i].names);
                continue;
            }

            add_all(named, contents(args[i].addr, state));

            for (const AccessPath &base : args[i].addr) {
                if (base.root == nullptr) {
                    add(named, base);
                    continue;
                }

                named_leaves(base, param->type().pointee(), named);
            }
        }

        return Value { {}, std::move(named) };
    }

    for (size_t i = 0; i < args.size(); i++) {
        const VarDeclNode *param = decl != nullptr && i < decl->args.size() ? decl->args[i] : nullptr;

        // a view, window or cursor lent to it is a name of a buffer, not storage an address points into;
        // to a program, neither is a class handle, whose object outlives the slot holding it
        if (param != nullptr && is_pointer_decl(*param)
            && (_ask.container(param->type().pointee()) == ContainerKind::t_views || (_lifetimes && param->type().pointee().is_class()))) {
            add_all(named, contents(args[i].addr, state));
            continue;
        }

        add_all(named, args[i].names);
    }

    if (returned.is_pointer()) {
        Names addressed = named;
        add_all(named, contents(addressed, state));
        return Value { std::move(addressed), std::move(named) };
    }

    return Value { {}, std::move(named) };
}

// ------------------------------------------------------------------------------------------
// what outlives a call, and what a parameter may hold

void AST::LiveBorrows::check_handed_over(AST::ExprNode *expr, State &state, const Live &after)
{
    if (expr != nullptr && expr->hands_over) {
        check_write(place_paths(expr, state), state, after, _pending.size(), expr, true);
    }
}

bool AST::LiveBorrows::outlives_call(const AST::AccessPath &path) const
{
    return path.root == nullptr || LiveLocals::contains(_parameters, path.root);
}

void AST::LiveBorrows::check_leaving(const Value *returned, State &state, const AST::Node *at)
{
    if (returned != nullptr) {
        for (const AccessPath &path : returned->names) {
            if (!outlives_call(path)) {
                conflict(fmt::format("a value naming {}, which ends when it returns, handed back", written_name(path)), at);
            }
        }
    }

    for (const VarDeclNode *param : _parameters) {
        const auto addressed = state.points.find(param);

        if (addressed == state.points.end()) {
            continue;
        }

        for (const AccessPath &path : contents(addressed->second, state)) {
            if (!outlives_call(path)) {
                const std::string what = fmt::format(
                    "'{}' handed back holding a name of {}, which ends when it returns",
                    param->name_full(), written_name(path)
                );

                conflict(what, at);
            }
        }
    }
}

bool AST::LiveBorrows::holds_raw_address(const AST::ValueType &type, Entered &entered)
{
    if (type.is_pointer() || type.is_weak()) {
        return true;
    }

    if (type.is_inline_array()) {
        return holds_raw_address(type.array_element(), entered);
    }

    // a type asked already holds nothing new where it is held again
    if (!type.has_complex_type() || type.get_complex_type() == nullptr || !entered.insert(type.get_complex_type()).second) {
        return false;
    }

    const ComplexType *complex = type.get_complex_type();

    // a container's own words are its business: what it holds is its elements
    if (_ask.container(type) != ContainerKind::t_none) {
        return std::any_of(complex->instantiation_args.begin(), complex->instantiation_args.end(), [&](const ValueType &element) {
            return holds_raw_address(element, entered);
        });
    }

    for (size_t i = 0; i < complex->property_count(); i++) {
        if (holds_raw_address(complex->get_property_type(i), entered)) {
            return true;
        }
    }

    return false;
}

bool AST::LiveBorrows::holds_raw_address(const AST::ValueType &type)
{
    Entered entered;
    return holds_raw_address(type, entered);
}

bool AST::LiveBorrows::owns_a_buffer(const AST::ValueType &type, Entered &entered)
{
    if (type.is_inline_array()) {
        return true;
    }

    if (!type.has_complex_type() || type.get_complex_type() == nullptr) {
        return false;
    }

    if (const ContainerKind kind = _ask.container(type); kind != ContainerKind::t_none) {
        return kind == ContainerKind::t_owns;
    }

    const ComplexType *complex = type.get_complex_type();

    if (!entered.insert(complex).second) {
        return false;
    }

    for (size_t i = 0; i < complex->property_count(); i++) {
        if (owns_a_buffer(complex->get_property_type(i), entered)) {
            return true;
        }
    }

    return false;
}

void AST::LiveBorrows::named_leaves(const AST::AccessPath &path, const AST::ValueType &type, Names &into)
{
    Names found;
    std::vector<const ComplexType *> inside;
    named_leaves(path, type, found, inside);

    // too many to tell apart are the whole of it
    if (found.size() > k_most_leaves) {
        add(into, path);
        return;
    }

    add_all(into, found);
}

void AST::LiveBorrows::named_leaves(const AST::AccessPath &path, const AST::ValueType &type, Names &into, std::vector<const AST::ComplexType *> &inside)
{
    Entered entered;

    if (into.size() > k_most_leaves || !owns_a_buffer(type, entered)) {
        return;
    }

    const ComplexType *complex = type.is_inline_array() ? nullptr : type.get_complex_type();

    // a buffer, or a type inside itself: what lies below has no end, and this names all of it
    if (complex == nullptr || _ask.container(type) == ContainerKind::t_owns
        || std::find(inside.begin(), inside.end(), complex) != inside.end()) {
        add(into, path);
        return;
    }

    inside.push_back(complex);

    for (size_t i = 0; i < complex->property_count(); i++) {
        AccessPath field = path;
        field.projections.push_back(Projection::of_field(complex->get_property(i).name));
        named_leaves(field, complex->get_property_type(i), into, inside);
    }

    inside.pop_back();
}

AST::LiveBorrows::Names AST::LiveBorrows::self_named(const AST::AccessPath &path, const AST::ValueType &type)
{
    if (!_ask.borrows(type)) {
        return {};
    }

    // an address may name any of it; to a program's lifetimes a raw address is its author's to keep
    if (holds_raw_address(type)) {
        return _lifetimes ? Names {} : Names { path };
    }

    // a view, window or cursor names a buffer: one a container inside it owns
    Names named;
    named_leaves(path, type, named);
    return named;
}

bool AST::LiveBorrows::contains_type(const AST::ValueType &outer, const AST::ValueType &inner, Entered &entered)
{
    if (ValueType::make_mutable(outer) == ValueType::make_mutable(inner)) {
        return true;
    }

    if (outer.is_pointer() || outer.is_weak()) {
        return false;
    }

    if (outer.is_inline_array()) {
        return contains_type(outer.array_element(), inner, entered);
    }

    if (!outer.has_complex_type() || outer.get_complex_type() == nullptr || !entered.insert(outer.get_complex_type()).second) {
        return false;
    }

    const ComplexType *complex = outer.get_complex_type();

    for (const ValueType &argument : complex->instantiation_args) {
        if (contains_type(argument, inner, entered)) {
            return true;
        }
    }

    for (size_t i = 0; i < complex->property_count(); i++) {
        if (contains_type(complex->get_property_type(i), inner, entered)) {
            return true;
        }
    }

    return false;
}

bool AST::LiveBorrows::contains_type(const AST::ValueType &outer, const AST::ValueType &inner)
{
    Entered entered;
    return contains_type(outer, inner, entered);
}

void AST::LiveBorrows::paths_of_type(const AST::AccessPath &at, const AST::ValueType &outer, const AST::ValueType &inner, Names &into)
{
    Names found;
    std::vector<const ComplexType *> inside;
    paths_of_type(at, outer, inner, found, inside);

    if (found.size() > k_most_leaves) {
        add(into, at);
        return;
    }

    add_all(into, found);
}

void AST::LiveBorrows::paths_of_type(const AST::AccessPath &at, const AST::ValueType &outer, const AST::ValueType &inner, Names &into, std::vector<const AST::ComplexType *> &inside)
{
    if (into.size() > k_most_leaves || !contains_type(outer, inner)) {
        return;
    }

    const ComplexType *complex = outer.has_complex_type() ? outer.get_complex_type() : nullptr;

    // the type itself, an element of storage under the field holding it, or a type inside itself
    if (ValueType::make_mutable(outer) == ValueType::make_mutable(inner) || complex == nullptr
        || std::find(inside.begin(), inside.end(), complex) != inside.end()) {
        add(into, at);
        return;
    }

    const size_t before = into.size();

    if (_ask.container(outer) == ContainerKind::t_none) {
        inside.push_back(complex);

        for (size_t i = 0; i < complex->property_count(); i++) {
            AccessPath field = at;
            field.projections.push_back(Projection::of_field(complex->get_property(i).name));
            paths_of_type(field, complex->get_property_type(i), inner, into, inside);
        }

        inside.pop_back();
    }

    // what it holds through its own words: the whole of it
    if (into.size() == before) {
        add(into, at);
    }
}

std::optional<AST::LiveBorrows::Names> AST::LiveBorrows::summary_of(const AST::FunctionDeclNode &callee)
{
    if (const auto known = _summaries->find(&callee); known != _summaries->end()) {
        return known->second;
    }

    // a call back into it while it is read answers what it is handed
    (*_summaries)[&callee] = std::nullopt;

    LiveBorrows inner(_ask, _summaries);
    Names returned;
    inner._returned = &returned;

    std::optional<Names> summary;

    if (!inner.conflict_in(callee).has_value()) {
        summary = Names {};

        for (const AccessPath &path : returned) {
            if (path.root == nullptr || std::find(callee.args.begin(), callee.args.end(), path.root) == callee.args.end()
                || !is_pointer_decl(*path.root)) {
                summary.reset();
                break;
            }

            add(*summary, path);
        }
    }

    (*_summaries)[&callee] = summary;
    return summary;
}

bool AST::LiveBorrows::tells_arguments_apart(const AST::FunctionDeclNode &decl)
{
    bool writes = false;

    for (size_t i = 0; i < decl.args.size(); i++) {
        writes = writes || (decl.args[i] != nullptr && _ask.writes(decl, i).any);
    }

    if (!writes || decl.args.size() < 2) {
        return false;
    }

    // no body to read: any two borrows it is lent
    if (decl.body == nullptr) {
        return true;
    }

    return walk(decl.body->children, decl.args, nullptr, decl.body, { .aliased = true, .all_read_after = true }).has_value();
}

std::optional<AST::BorrowConflict> AST::LiveBorrows::lifetime_conflict_in(const AST::FunctionDeclNode &decl)
{
    _lifetimes = true;
    std::optional<BorrowConflict> found = conflict_in(decl);
    _lifetimes = false;
    return found;
}

bool AST::LiveBorrows::may_give_back(const AST::ValueType &type)
{
    if (type.is_pointer() || type.is_weak()) {
        return false;
    }

    Names owned;
    named_leaves(AccessPath {}, type, owned);

    if (!owned.empty()) {
        return true;
    }

    // what it reaches through words of its own, a table or a box, it may own
    return type.has_complex_type() && _ask.container(type) == ContainerKind::t_none && holds_raw_address(type);
}

bool AST::LiveBorrows::lent_gives_back(const AST::VarDeclNode &param, const AST::LentWrite &lent)
{
    if (!param.has_type() || !param.type().is_pointer()) {
        return true;
    }

    const ValueType lent_type = param.type().pointee();

    if (lent.whole || lent.fields.empty() || !lent_type.has_complex_type() || lent_type.get_complex_type() == nullptr) {
        return may_give_back(lent_type);
    }

    const ComplexType *owner = lent_type.get_complex_type();

    return std::any_of(lent.fields.begin(), lent.fields.end(), [&](const std::string &field) {
        const auto *property = owner->find_property(field);
        return property == nullptr || may_give_back(owner->get_property_type(property->index));
    });
}
