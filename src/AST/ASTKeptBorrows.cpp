#include "AST/ASTKeptBorrows.h"

#include "AST/ASTAccess.h"
#include "AST/ASTConstness.h"
#include "AST/ASTLiveLocals.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/ForStatementNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LoopControlNode.h"
#include "AST/MatchExprNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace
{
    typedef AST::Region Region;
    typedef AST::RegionKind RegionKind;
    typedef AST::Regions Regions;
    typedef AST::ValueType ValueType;
    typedef AST::LiveLocals::Live Live;

    const std::string k_shared = "a borrow kept in an object, a static or a closure";

    const std::string k_left = "a borrow left with the caller";

    ValueType plain(const ValueType &type)
    {
        return ValueType::make_mutable(type);
    }

    bool starts_with(const std::vector<AST::Projection> &path, const std::vector<AST::Projection> &prefix)
    {
        return prefix.size() <= path.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
    }
};

// one body, its statements in order. each statement is visited twice: once for the locals it reads, in the
// order it reads them, then for what it hands over, with the reads still ahead known
struct AST::KeptBorrows::Walk : AST::RecursiveVisitor
{
    KeptBorrows &owner;
    Body &body;

    Told told;
    std::vector<KeptBorrow> *kept = nullptr;

    // the functions whose `Told` this one was read from
    std::vector<const FunctionDeclNode *> asked_of;

    Walk(KeptBorrows &owner, Body &body, bool no_callers) : owner(owner), body(body), _no_callers(no_callers) {};

    void run()
    {
        // a program's borrows matter only where something is asked of them
        if (kept != nullptr) {
            _live.read(*body.statements, {});
        }

        statements(*body.statements);

        if (kept != nullptr && body.decl != nullptr) {
            frame_ends(lent_names(), _lent_types, _lent_writes, k_left, *body.decl);
            frame_ends(owner._storage.put_in_shared(body), owner._shared_names, owner._shared_writes, k_shared, *body.decl);
        }
    }

    void visitReturn(ReturnNode &node) override
    {
        // nothing after a return inside an expression runs
        const std::optional<size_t> outer = _until;
        const auto known = _return_ends.find(&node);

        if (!_collecting && known != _return_ends.end()) {
            _until = known->second;
        }

        RecursiveVisitor::visitReturn(node);
        _until = outer;

        if (_collecting) {
            _return_ends[&node] = _reads.size();
        }

        if (!_collecting && kept != nullptr && node.expr != nullptr) {
            const ValueType type = node.expr->result_type();
            frame_ends(names_of(*node.expr), owner._storage.borrowed_types(type), type, "the value it answers", node);
        }
    }

    void visitScope(ScopeNode &node) override
    {
        if (_inside) {
            RecursiveVisitor::visitScope(node);
            return;
        }

        statements(node.children);
    }

    void visitFunctionDecl(FunctionDeclNode &) override {}
    void visit_type_decl(TypeDeclNode &) override {}

    void visitVarRef(VarRefNode &node) override
    {
        if (node.is_var()) {
            if (_collecting) {
                _reads.push_back(&node.get_var().decl());
            }
            else {
                _read++;
            }
        }
    }

    // the value is worked out before the place it goes to, whose old one ends last
    void visit_assign(AssignNode &node) override
    {
        statement_edge(node.target_bind);
        value_edge(node.value_expr);
        place_edge(node.target);

        _refilled = true;
        statement_edge(node.teardown_old);
        _refilled = false;
    }

    void visit_match(MatchExprNode &node) override
    {
        statement_edge(node.subject);

        // only one arm runs: what another reads is not read after it
        for (size_t i = 0; i < node.arms.size(); i++) {
            MatchExprNode::Arm &arm = node.arms[i];
            const auto known = _arm_ends.find(&arm);

            if (!_collecting && known != _arm_ends.end()) {
                _arms.push_back(known->second);
            }

            statement_edge(arm.scope);
            value_edge(arm.value);

            if (_collecting) {
                _arm_ends[&arm] = { _reads.size(), 0 };
            }
            else if (known != _arm_ends.end()) {
                _arms.pop_back();
            }
        }

        for (MatchExprNode::Arm &arm : node.arms) {
            if (_collecting) {
                _arm_ends[&arm].second = _reads.size();
            }
        }
    }

    void visitVarDecl(VarDeclNode &node) override
    {
        if (_collecting) {
            _declared.push_back(&node);
        }

        RecursiveVisitor::visitVarDecl(node);
    }

    void visitWhileStatement(WhileStatementNode &node) override
    {
        around(node, [&]() { RecursiveVisitor::visitWhileStatement(node); });
    }

    void visit_for_statement(ForStatementNode &node) override
    {
        around(node, [&]() { RecursiveVisitor::visit_for_statement(node); });
    }

protected:
    ExprNode *rewrite_value_edge(ExprNode *expr) override
    {
        if (expr == nullptr) {
            return nullptr;
        }

        const size_t below = _pending.size();
        expr->accept(*this);
        _pending.resize(below);
        happens(*expr, below);

        if (!_collecting && expr->hands_over && !owner._storage.heap_types(expr->result_type()).empty()) {
            moved(*expr, below);
        }

        // whatever its parent goes on to evaluate, this waits for it
        _pending.push_back(expr);
        return expr;
    }

    void statement_edge(Node *node) override
    {
        const size_t below = _pending.size();
        RecursiveVisitor::statement_edge(node);
        _pending.resize(std::min(below, _pending.size()));

        if (node != nullptr) {
            happens(*node, below);
        }
    }

private:
    // the arguments of the call that took it, and the one it was taken from
    struct Beside
    {
        const std::vector<ExprNode *> *arguments = nullptr;
        size_t from = 0;

        bool operator==(const Beside &) const = default;
    };

    bool _no_callers;
    LiveLocals _live;

    // the statement being read: what is read after it, and what it reads itself, up to `_read` of them done
    const Node *_statement = nullptr;
    Live _after;
    std::vector<const VarDeclNode *> _reads;
    size_t _read = 0;

    // where an arm's reads end, and where its match's do
    std::unordered_map<const MatchExprNode::Arm *, std::pair<size_t, size_t>> _arm_ends;
    std::vector<std::pair<size_t, size_t>> _arms;

    // where a return's do, and the innermost one being read
    std::unordered_map<const ReturnNode *, size_t> _return_ends;
    std::optional<size_t> _until;

    // what a loop inside the statement reads each round, less what it makes anew, and the ones being read
    std::unordered_map<const Node *, Live> _rounds;
    std::vector<const Live *> _around;
    std::vector<const VarDeclNode *> _declared;

    bool _inside = false;
    bool _collecting = false;
    bool _refilled = false;

    // operands worked out that something still running waits to use
    std::vector<ExprNode *> _pending;

    // what is kept outside the body's own locals
    std::optional<Regions> _shared;
    std::optional<Regions> _lent;
    std::vector<ValueType> _lent_types;
    std::vector<ValueType> _lent_writes;

    std::unordered_map<const Node *, Regions> _names;
    std::unordered_map<const VarDeclNode *, Regions> _local_names;

    // a local read after the node being looked at that holds a borrow, and what a report calls it
    struct Reader
    {
        const VarDeclNode *local;
        const Regions &names;
        std::string holder;
    };

    std::optional<std::vector<Reader>> _readers;

    // what ended and what waited at that node, each said once
    std::vector<std::pair<ValueType, Beside>> _ended_here;
    std::vector<Beside> _waited_here;

    const std::vector<Reader> &readers()
    {
        if (!_readers.has_value()) {
            _readers.emplace();

            for (const VarDeclNode *local : read_after()) {
                if (local->has_type() && !owner._storage.borrowed_types(local->type()).empty()) {
                    const std::string &name = local->name_full();
                    _readers->push_back({ local, names_of(*local), name.rfind("$__", 0) == 0 ? std::string("a value") : fmt::format("'{}'", name) });
                }
            }
        }

        return *_readers;
    }

    template <typename Visit>
    void piece(const Node &at, Live after, Visit visit)
    {
        _statement = &at;
        _after = std::move(after);
        _reads.clear();
        _arm_ends.clear();
        _return_ends.clear();
        _rounds.clear();
        _declared.clear();
        _read = 0;
        _inside = true;

        // what is read after it is asked only where something is reported
        if (kept != nullptr) {
            _collecting = true;
            _pending.clear();
            visit();
        }

        _collecting = false;
        _pending.clear();
        visit();

        _inside = false;
    }

    template <typename Visit>
    void around(const Node &loop, Visit visit)
    {
        if (!_collecting) {
            _around.push_back(&_rounds[&loop]);
            visit();
            _around.pop_back();
            return;
        }

        const size_t reads = _reads.size();
        const size_t declared = _declared.size();
        visit();

        Live round;
        LiveLocals::unite(round, Live(_reads.begin() + static_cast<std::ptrdiff_t>(reads), _reads.end()));

        for (size_t i = declared; i < _declared.size(); i++) {
            round = LiveLocals::without(std::move(round), _declared[i]);
        }

        _rounds[&loop] = std::move(round);
    }

    void expression(ExprNode *expr)
    {
        if (expr != nullptr) {
            piece(*expr, _live.after(expr), [&]() { value_edge(expr); });
        }
    }

    void nested(ScopeNode *scope)
    {
        if (scope != nullptr) {
            statements(scope->children);
        }
    }

    void statements(const NodeReferenceList &list)
    {
        for (const NodeReference &child : list) {
            if (child.has()) {
                one(*child.node(), child.is_expression_node());
            }
        }
    }

    void one(Node &node, bool is_expression)
    {
        switch (node.get_node_type()) {
            case NodeType::n_scope:
                statements(static_cast<ScopeNode &>(node).children);
                return;

            case NodeType::n_if_statement: {
                auto &branch = static_cast<IfStatementNode &>(node);
                expression(branch.condition);
                nested(branch.if_scope);
                nested(branch.else_scope);
                return;
            }

            case NodeType::n_while_statement: {
                auto &loop = static_cast<WhileStatementNode &>(node);
                expression(loop.condition);
                nested(loop.loop_scope);
                return;
            }

            case NodeType::n_for_statement: {
                auto &loop = static_cast<ForStatementNode &>(node);
                expression(loop.condition);
                nested(loop.loop_scope);
                nested(loop.step);
                return;
            }

            case NodeType::n_guard: {
                auto &guard = static_cast<GuardNode &>(node);
                ExprNode *tested = guard.presence_test != nullptr ? guard.presence_test : guard.tested();

                piece(node, tested != nullptr ? _live.after(tested) : _live.after(&node), [&]() {
                    value_edge(guard.subject);
                    value_edge(guard.presence_test);
                    statement_edge(guard.decl);
                });

                nested(guard.else_scope);
                return;
            }

            default:
                break;
        }

        Live after = _live.after(&node);

        // what it makes or replaces is not read before it is
        if (node.get_node_type() == NodeType::n_vardecl) {
            after = LiveLocals::without(std::move(after), static_cast<VarDeclNode *>(&node));
        }
        else if (node.get_node_type() == NodeType::n_assign) {
            after = LiveLocals::without(std::move(after), LiveLocals::replaced_local(static_cast<AssignNode &>(node).target));
        }

        piece(node, std::move(after), [&]() {
            if (is_expression) {
                ExprNode *expr = static_cast<ExprNode *>(&node);
                value_edge(expr);
            }
            else {
                statement_edge(&node);
            }
        });
    }

    // every local still read: later in this statement, or after it
    Live read_after() const
    {
        Live found = _after;
        size_t at = _read;

        if (_until.has_value()) {
            for (found.clear(); at < *_until && at < _reads.size(); at++) {
                LiveLocals::unite(found, { _reads[at] });
            }

            return found;
        }

        for (size_t i = _arms.size(); i-- > 0;) {
            for (; at < _arms[i].first && at < _reads.size(); at++) {
                LiveLocals::unite(found, { _reads[at] });
            }

            at = std::max(at, _arms[i].second);
        }

        for (; at < _reads.size(); at++) {
            LiveLocals::unite(found, { _reads[at] });
        }

        // and in the next round of a loop inside the statement
        for (const Live *round : _around) {
            LiveLocals::unite(found, *round);
        }

        return found;
    }

    const Regions &names_of(ExprNode &expr)
    {
        const auto known = _names.find(&expr);
        return known != _names.end() ? known->second : _names.emplace(&expr, owner._storage.names_of(expr, body)).first->second;
    }

    const Regions &names_of(const VarDeclNode &local)
    {
        const auto known = _local_names.find(&local);
        return known != _local_names.end() ? known->second : _local_names.emplace(&local, owner._storage.names_of(local, body)).first->second;
    }

    // what outlives the call names no local of it
    template <typename Writes>
    void frame_ends(const Regions &names, const std::vector<ValueType> &types, const Writes &writes, const std::string &holder, const Node &at)
    {
        if (types.empty()) {
            return;
        }

        for (const Region &region : Regions(names)) {
            if (region.kind == RegionKind::t_local) {
                check(Handed { region, plain(region.type), true, false, true }, names, types, writes, holder, {}, at);
            }
        }

        if (ArgumentStorage::is_cut_off(names)) {
            check(Handed { Region {}, ValueType::make_unknown(), true, false, true }, names, types, writes, holder, {}, at);
        }
    }

    static bool is_said_of_param(const Handed &one)
    {
        return one.region.kind == RegionKind::t_lent || one.region.kind == RegionKind::t_held;
    }

    // everything a value takes with it, its last owner gone
    void ended(const ValueType &type, size_t below, Beside beside, const Node &at)
    {
        if (kept == nullptr) {
            if (std::find(told.ended.begin(), told.ended.end(), type) == told.ended.end()) {
                told.ended.push_back(type);
            }

            return;
        }

        const std::pair<ValueType, Beside> ending { type, beside };

        if (std::find(_ended_here.begin(), _ended_here.end(), ending) != _ended_here.end()) {
            return;
        }

        _ended_here.push_back(ending);
        const Told &with = owner.ended_by(type);

        for (const Handed &one : with.handed) {
            went(one, nullptr, below, beside, at);
        }

        if (with.waits) {
            waited(below, beside, at);
        }
    }

    // another thread may have done whatever the program does anywhere
    void waited(size_t below, Beside beside, const Node &at)
    {
        told.waits = true;

        if (std::find(_waited_here.begin(), _waited_here.end(), beside) != _waited_here.end()) {
            return;
        }

        _waited_here.push_back(beside);

        for (const Handed &one : body.decl != nullptr && owner._code.runs_beside(*body.decl) ? owner._by_anybody : owner._by_threads) {
            went(one, nullptr, below, beside, at);
        }
    }

    void moved(ExprNode &place, size_t below)
    {
        _readers.reset();
        const ValueType what = plain(AST::value_type_of(place.result_type()));

        // a value naming its own allocation names it from the new owner on as the old one's
        for (const Region &region : owner._storage.place_of(place, body)) {
            Handed handed { region, what, true, true };
            went(handed, AST::place_root_of(&place), below, {}, place);

            if (kept != nullptr) {
                check(handed, names_of(place), what, "the value itself", {}, place);
            }
        }
    }

    // what runs here beside the nodes under it
    void happens(Node &node, size_t below)
    {
        if (_collecting) {
            return;
        }

        _readers.reset();
        _ended_here.clear();
        _waited_here.clear();
        const Running running = owner._code.at(node);

        // the end of a value replaced is where it is replaced, not where it was declared
        const Node &at = _refilled ? *_statement : node;
        static const std::vector<ExprNode *> none;
        const std::vector<ExprNode *> &arguments = node.get_node_type() == NodeType::n_expr_call ? static_cast<FunctionCallExprNode &>(node).arguments
            : node.get_node_type() == NodeType::n_expr_indirect_call ? static_cast<IndirectCallExprNode &>(node).arguments
            : none;

        for (const size_t index : running.takes) {
            lent(static_cast<FunctionCallExprNode &>(node), index, below, at);
        }

        // what a value ending as a whole holds is read again only by a destructor inside it
        const bool whole = running.is_end && !arguments.empty() && !owner._storage.ends_a_borrower(AST::value_type_of(arguments[0]->result_type()));
        const std::vector<ExprNode *> *read_after = whole ? nullptr : &arguments;

        for (const Running::End &one : running.ends) {
            ended(one.type, below, { read_after, one.argument }, at);
        }

        for (const FunctionDeclNode *run : running.functions) {
            ran(*run, arguments, { read_after, arguments.size() }, below, at);
        }

        if (running.called_back != nullptr) {
            for (const FunctionDeclNode *run : *running.called_back) {
                called_back(*run, arguments, { read_after, arguments.size() }, below, at);
            }
        }

        // a method of the library's is done with its receiver when it has waited
        if (running.waits) {
            const auto *call = node.get_node_type() == NodeType::n_expr_call ? static_cast<const FunctionCallExprNode *>(&node) : nullptr;
            const bool method = call != nullptr && call->decl != nullptr && call->decl->has_receiver();
            waited(below, { read_after, method ? 0 : arguments.size() }, at);
        }
    }

    // a function of the library, or one with no body, takes what it writes of what it is lent
    void lent(FunctionCallExprNode &call, size_t index, size_t below, const Node &at)
    {
        const FunctionDeclNode &callee = *call.decl;

        if (index >= call.arguments.size() || call.arguments[index] == nullptr) {
            return;
        }

        const bool teardown = RunningCode::is_teardown(callee);
        const ValueType what = plain(callee.args[index]->type().pointee());
        const std::vector<ValueType> &kept_inside = owner._storage.heap_types(what);
        const Beside beside = teardown && !owner._storage.ends_a_borrower(what) ? Beside {} : Beside { &call.arguments, index };

        if (kept_inside.empty()) {
            return;
        }

        // an element replaced in place leaves the allocation where it was, and what it owned goes
        const bool stores = !teardown && owner._ask.stores_values(callee);
        const bool nested = std::any_of(kept_inside.begin(), kept_inside.end(), [&](const ValueType &one) {
            return !owner._storage.heap_types(one).empty();
        });

        if (stores && !owner._ask.writes(callee, index).reallocates && !nested) {
            return;
        }

        for (const Region &region : owner._storage.place_of(*call.arguments[index], body)) {
            went(Handed { region, what, teardown && !_refilled, !teardown && (!stores || nested) }, nullptr, below, beside, at);
        }
    }

    // what a function of the program does, as this call names it
    void ran(const FunctionDeclNode &callee, const std::vector<ExprNode *> &arguments, Beside beside, size_t below, const Node &at)
    {
        asked_of.push_back(&callee);
        const auto known = owner._told.find(&callee);

        if (known == owner._told.end()) {
            return;
        }

        const Told &done = known->second;

        for (const Handed &one : done.handed) {
            if (!is_said_of_param(one)) {
                went(one, nullptr, below, beside, at);
                continue;
            }

            const auto param = std::find(callee.args.begin(), callee.args.end(), one.region.root);
            const size_t index = static_cast<size_t>(param - callee.args.begin());

            for (const Region &region : owner._storage.at_call(one.region, callee, arguments, body)) {
                Handed handed = one;
                handed.region = region;

                // what a borrow held in the argument names is nothing of the argument's own
                went(handed, nullptr, below, { beside.arguments, one.region.kind == RegionKind::t_lent ? index : arguments.size() }, at);
            }
        }

        with_it(done, beside, below, at);
    }

    // a function a callable or the library may run, handed any of these
    void called_back(const FunctionDeclNode &callee, const std::vector<ExprNode *> &arguments, Beside beside, size_t below, const Node &at)
    {
        asked_of.push_back(&callee);
        const auto known = owner._told.find(&callee);

        if (known == owner._told.end()) {
            return;
        }

        const Told &done = known->second;

        for (const Handed &one : done.handed) {
            if (!is_said_of_param(one)) {
                went(one, nullptr, below, beside, at);
                continue;
            }

            for (size_t i = 0; i < arguments.size(); i++) {
                if (arguments[i] == nullptr) {
                    continue;
                }

                for (const Region &region : Regions(names_of(*arguments[i]))) {
                    if (owner._storage.may_be_one(region.type, one.what)) {
                        went(Handed { region, one.what, one.hollow, one.moved, one.gone }, nullptr, below, { beside.arguments, i }, at);
                    }
                }
            }
        }

        with_it(done, beside, below, at);
    }

    void with_it(const Told &done, Beside beside, size_t below, const Node &at)
    {
        for (const ValueType &one : done.ended) {
            ended(one, below, beside, at);
        }

        if (done.waits) {
            waited(below, beside, at);
        }
    }

    void went(const Handed &handed, const VarDeclNode *place_root, size_t below, Beside beside, const Node &at)
    {
        if (handed.region.kind == RegionKind::t_fresh) {
            return;
        }

        if (handed.region.kind != RegionKind::t_local) {
            Handed out = handed;

            // whatever storage nobody followed, which no callee could name for the caller
            if (out.region.kind == RegionKind::t_unknown) {
                out.region.type = out.region.base = out.what;
                out.outside = true;
            }

            // the end of the value a teardown is handed is said whole where it is called
            if (body.decl == nullptr || !RunningCode::is_teardown(*body.decl) || out.region.kind != RegionKind::t_lent || out.moved) {
                owner.add(told.handed, std::move(out), k_most_handed);
            }
        }

        if (kept == nullptr) {
            return;
        }

        for (const Reader &reader : readers()) {
            if (reader.local != place_root) {
                check(handed, reader.names, reader.local->type(), reader.holder, beside, at);
            }
        }

        for (size_t i = 0; i < below && i < _pending.size(); i++) {
            check(handed, names_of(*_pending[i]), _pending[i]->result_type(), "a value waiting for the same expression", beside, at);
        }

        for (size_t i = 0; beside.arguments != nullptr && i < beside.arguments->size(); i++) {
            ExprNode *argument = (*beside.arguments)[i];

            if (argument == nullptr) {
                continue;
            }

            const ValueType type = argument->result_type();

            // the one it was taken from names it itself: only what is held there can be left behind
            if (i == beside.from && type.is_pointer()) {
                check(handed, owner._storage.held_behind(*argument, body), type.pointee(), "the value itself", beside, at);
            }
            else {
                check(handed, names_of(*argument), type, "another argument of the call", beside, at);
            }
        }

        check(handed, shared_names(), owner._shared_names, owner._shared_writes, k_shared, beside, at);
        check(handed, lent_names(), _lent_types, _lent_writes, k_left, beside, at);
    }

    void check(
        const Handed &handed,
        const Regions &names,
        const ValueType &type,
        const std::string &holder,
        Beside beside,
        const Node &at
    )
    {
        check(handed, names, owner._storage.borrowed_types(type), type, holder, beside, at);
    }

    // `writes` is what the holder can write, or the type it has
    template <typename Writes>
    void check(
        const Handed &handed,
        const Regions &names,
        const std::vector<ValueType> &types,
        const Writes &writes,
        const std::string &holder,
        Beside beside,
        const Node &at
    )
    {
        if (types.empty()) {
            return;
        }

        for (const Region &region : names) {
            if (handed.outside && region.kind == RegionKind::t_local && !is_exposed(*region.root, beside)) {
                continue;
            }

            std::vector<ValueType> inside = owner.named_inside(handed, region, types, _no_callers);

            if (inside.empty()) {
                continue;
            }

            std::vector<size_t> &here = owner._kept_at[&at];
            const auto known = std::find_if(here.begin(), here.end(), [&](size_t i) { return (*kept)[i].holder == holder; });

            std::vector<ValueType> written;

            if constexpr (std::is_same_v<Writes, ValueType>) {
                written = owner._ask.written_through(writes);
            }
            else {
                written = writes;
            }

            // no value moves out of a local by ending where it lies
            const bool frame = handed.gone && !handed.moved && (handed.region.kind == RegionKind::t_local || handed.region.kind == RegionKind::t_unknown);

            // two borrows a sentence calls the same are one, with all that either does
            if (known != here.end()) {
                KeptBorrow &one = (*kept)[*known];
                unite(one.names, inside);
                unite(one.writes, written);
                one.of_a_frame = one.of_a_frame || frame;
                continue;
            }

            here.push_back(kept->size());
            kept->push_back(KeptBorrow { &at, _statement, body.decl, holder, std::move(written), std::move(inside), false, frame });
        }
    }

    static void unite(std::vector<ValueType> &into, const std::vector<ValueType> &from)
    {
        for (const ValueType &one : from) {
            if (std::find(into.begin(), into.end(), one) == into.end()) {
                into.push_back(one);
            }
        }
    }

    // what an object, a static or a closure may name here, and what was stored in something lent
    const Regions &shared_names()
    {
        if (!_shared.has_value()) {
            _shared = owner._shared_names.empty() ? Regions {} : owner._storage.left_shared(body);
        }

        return *_shared;
    }

    const Regions &lent_names()
    {
        if (!_lent.has_value()) {
            _lent.emplace();

            if (body.decl != nullptr) {
                for (const VarDeclNode *param : body.decl->args) {
                    if (param != nullptr && param->has_type()) {
                        const ValueType type = AST::value_type_of(param->type());
                        const std::vector<ValueType> writes = owner._ask.written_through(type);
                        const std::vector<ValueType> &names = owner._storage.borrowed_types(type);
                        _lent_types.insert(_lent_types.end(), names.begin(), names.end());
                        _lent_writes.insert(_lent_writes.end(), writes.begin(), writes.end());
                    }
                }
            }

            if (!_lent_types.empty()) {
                _lent = owner._storage.left_lent(body);
            }
        }

        return *_lent;
    }

    // could a function called here reach this local without being told of it by name
    bool is_exposed(const VarDeclNode &local, Beside beside)
    {
        const auto names = [&](const Regions &regions) {
            return std::any_of(regions.begin(), regions.end(), [&](const Region &region) {
                return region.kind == RegionKind::t_local && region.root == &local;
            });
        };

        if (names(owner._storage.kept_elsewhere(body))) {
            return true;
        }

        return beside.arguments != nullptr && std::any_of(beside.arguments->begin(), beside.arguments->end(), [&](ExprNode *argument) {
            return argument != nullptr && names(names_of(*argument));
        });
    }
};

void AST::KeptBorrows::set_shared(const std::vector<AST::ValueType> &types)
{
    const auto note = [](std::vector<ValueType> &into, const std::vector<ValueType> &from) {
        for (const ValueType &one : from) {
            if (std::find(into.begin(), into.end(), one) == into.end()) {
                into.push_back(one);
            }
        }
    };

    for (const ValueType &type : types) {
        note(_shared_names, _storage.borrowed_types(type));
        note(_shared_writes, _ask.written_through(type));
    }
}

bool AST::KeptBorrows::add(AST::KeptBorrows::HandedOver &into, AST::KeptBorrows::Handed handed, size_t most)
{
    const auto same = [&](const Handed &one) {
        return ArgumentStorage::same(one.region, handed.region) && one.what == handed.what
            && one.hollow == handed.hollow && one.moved == handed.moved && one.gone == handed.gone && one.outside == handed.outside;
    };

    if (std::any_of(into.begin(), into.end(), same)) {
        return false;
    }

    if (into.size() >= most) {
        // any storage at all, of any type: said once
        Region any;
        const Handed whichever { any, ValueType::make_unknown(), true, true, true, true };

        if (into.size() == 1 && into.front().what.is_unknown()) {
            return false;
        }

        into = { whichever };
        return true;
    }

    if (into.size() == 1 && into.front().what.is_unknown() && into.front().outside) {
        return false;
    }

    into.push_back(std::move(handed));
    return true;
}

bool AST::KeptBorrows::add(AST::KeptBorrows::Told &into, const AST::KeptBorrows::Told &from, size_t most)
{
    bool grew = from.waits && !into.waits;
    into.waits = into.waits || from.waits;

    for (const Handed &one : from.handed) {
        grew = add(into.handed, one, most) || grew;
    }

    for (const ValueType &one : from.ended) {
        if (std::find(into.ended.begin(), into.ended.end(), one) == into.ended.end()) {
            into.ended.push_back(one);
            grew = true;
        }
    }

    return grew;
}

const AST::KeptBorrows::Told &AST::KeptBorrows::ended_by(const AST::ValueType &type)
{
    const auto known = _ended_by.find(type);

    if (known != _ended_by.end()) {
        return known->second;
    }

    Told found;
    found.ended.push_back(type);

    // a destructor may end more, which joins the list being read
    for (size_t i = 0; i < found.ended.size(); i++) {
        const Ending &ending = _code.ending(ValueType(found.ended[i]));
        found.waits = found.waits || ending.waits;

        if (ending.any_object) {
            Region object;
            object.kind = RegionKind::t_object;
            add(found.handed, Handed { object, ValueType::make_unknown(), true, false, true }, k_most_ended);
        }

        std::vector<const ComplexType *> objects = ending.objects;

        for (const ComplexType *environment : ending.environments) {
            if (_storage.is_named_outside(*environment)) {
                objects.push_back(environment);
            }
        }

        for (const ComplexType *owner : objects) {
            Region object;
            object.kind = RegionKind::t_object;
            object.owner = owner;
            object.base = object.type = plain(ValueType::make_complex(const_cast<ComplexType *>(owner)));

            for (size_t at = 0; at < owner->property_count(); at++) {
                Region field = object;
                field.path.push_back(Projection::of_field(owner->get_property(at).name));
                field.type = plain(owner->get_property_type(at));
                add(found.handed, Handed { field, field.type, true, false, true }, k_most_ended);
            }
        }

        for (const FunctionDeclNode *destructor : ending.destructors) {
            Told run = _told[destructor];

            // what it names through its value is nothing the place it ran at can name
            for (Handed &one : run.handed) {
                if (one.region.kind == RegionKind::t_lent || one.region.kind == RegionKind::t_held) {
                    one.region = Region { RegionKind::t_unknown, nullptr, nullptr, one.what, one.what, {} };
                    one.outside = true;
                }
            }

            add(found, run, k_most_ended);
        }
    }

    return _ended_by.emplace(type, std::move(found)).first->second;
}

std::vector<AST::ValueType> AST::KeptBorrows::named_inside(
    const AST::KeptBorrows::Handed &handed,
    const AST::Region &region,
    const std::vector<AST::ValueType> &types,
    bool no_callers
)
{
    std::vector<ValueType> found;
    const ValueType &what = handed.what;

    if (what.is_unknown()) {
        found = types;
    }
    else {
        const std::vector<ValueType> &kept_inside = _storage.heap_types(what);

        for (const ValueType &one : types) {
            const bool inside = one.is_unknown() || std::any_of(kept_inside.begin(), kept_inside.end(), [&](const ValueType &kept) {
                return _storage.holds(kept, one);
            });

            const bool ended = handed.gone && _storage.holds(what, one);

            // the place it left still holds the address of what went
            const bool left = handed.hollow && (_storage.holds(one, what) || (!_storage.heap_types(one).empty() && _storage.holds(what, one)));

            if (inside || ended || left) {
                found.push_back(one);
            }
        }
    }

    if (found.empty()) {
        return {};
    }

    // whichever class an interface's object is of
    if (handed.region.kind == RegionKind::t_object && handed.region.owner == nullptr) {
        return region.kind == RegionKind::t_object || region.kind == RegionKind::t_unknown ? found : std::vector<ValueType> {};
    }

    const Separation apart = _storage.separation(handed.region, region);

    if (apart == Separation::t_separate || (apart == Separation::t_caller_decides && !no_callers)) {
        return {};
    }

    // both followed to the step, from one start: is the way from what went to what is named through an allocation
    const Region &from = handed.region;
    const bool exact = from.kind == region.kind && from.kind != RegionKind::t_unknown && from.root == region.root && from.owner == region.owner
        && plain(from.type) == plain(what)
        && std::any_of(types.begin(), types.end(), [&](const ValueType &one) { return plain(one) == plain(region.type); });

    if (!exact) {
        return found;
    }

    if (starts_with(from.path, region.path)) {
        return handed.hollow || handed.gone ? found : std::vector<ValueType> {};
    }

    if (starts_with(region.path, from.path)) {
        ValueType at = what;

        for (size_t i = from.path.size(); i < region.path.size(); i++) {
            const Projection &step = region.path[i];

            if (at.is_unknown() || (step.kind != ProjectionKind::t_field && !at.is_inline_array())) {
                return found;
            }

            if (const ComplexType *complex = at.has_complex_type() ? at.get_complex_type() : nullptr; complex != nullptr) {
                const auto *property = complex->find_property(step.field);

                if (property == nullptr || complex->property_is_heap_payload(property->index)) {
                    return found;
                }
            }

            at = AST::type_after(at, step);
        }

        return handed.gone || (handed.hollow && !_storage.heap_types(region.type).empty()) ? found : std::vector<ValueType> {};
    }

    return found;
}

AST::KeptBorrows::HandedOver AST::KeptBorrows::done_by(const AST::KeptBorrows::Told &told)
{
    Told found = told;

    for (const ValueType &type : told.ended) {
        add(found, Told(ended_by(type)), k_most_ended);
    }

    std::erase_if(found.handed, [](const Handed &one) { return one.region.kind == RegionKind::t_lent || one.region.kind == RegionKind::t_held; });
    return std::move(found.handed);
}

std::vector<AST::KeptBorrow> AST::KeptBorrows::find(const std::vector<Body *> &bodies)
{
    const std::vector<const FunctionDeclNode *> &callbacks = _code.program().callbacks;
    const std::unordered_set<const FunctionDeclNode *> no_callers(callbacks.begin(), callbacks.end());

    // what each function does to its callers' storage, until none is new
    std::unordered_map<const FunctionDeclNode *, size_t> grew_at;
    std::vector<size_t> read_at(bodies.size(), 0);
    std::vector<std::vector<const FunctionDeclNode *>> asked_of(bodies.size());
    size_t now = 0;

    for (bool grew = true; grew;) {
        grew = false;

        for (size_t i = 0; i < bodies.size(); i++) {
            // reading it again says the same until one it was read from says more
            const bool stale = read_at[i] == 0 || std::any_of(asked_of[i].begin(), asked_of[i].end(), [&](const FunctionDeclNode *one) {
                const auto at = grew_at.find(one);
                return at != grew_at.end() && at->second >= read_at[i];
            });

            if (!stale) {
                continue;
            }

            const FunctionDeclNode *decl = bodies[i]->decl;
            Walk walk(*this, *bodies[i], false);
            read_at[i] = ++now;
            walk.run();
            asked_of[i] = std::move(walk.asked_of);

            if (add(decl != nullptr ? _told[decl] : _started, walk.told, k_most_handed)) {
                grew = true;

                if (decl != nullptr) {
                    grew_at[decl] = now;
                }
            }
        }
    }

    Told by_values;

    for (const FunctionDeclNode *decl : _code.program().values) {
        add(by_values, _told[decl], k_most_ended);
    }

    _by_threads = done_by(by_values);
    _by_anybody = _by_threads;

    for (const Handed &one : done_by(_started)) {
        add(_by_anybody, one, k_most_ended);
    }

    std::vector<KeptBorrow> kept;
    _kept_at.clear();

    for (Body *body : bodies) {
        // a teardown reads nothing but the next field to end
        if (body->decl != nullptr && !body->decl->is_destructor() && RunningCode::is_teardown(*body->decl)) {
            continue;
        }

        Walk walk(*this, *body, body->decl == nullptr || body->decl->is_closure || no_callers.contains(body->decl));
        walk.kept = &kept;
        walk.run();
    }

    return kept;
}

std::optional<AST::KeptBorrow> AST::KeptBorrows::left_by(Body &method)
{
    const FunctionDeclNode &decl = *method.decl;

    if (!decl.has_receiver() || decl.args.empty() || decl.args[0] == nullptr || !decl.args[0]->type().is_pointer() || AST::receiver_is_const(decl)) {
        return std::nullopt;
    }

    const VarDeclNode *receiver = decl.args[0];
    const ValueType owner = plain(receiver->type().pointee());
    const KeptBorrow left { &decl, &decl, &decl, "", {}, {}, true };

    const auto own = [&](const Region &region) {
        return (region.kind == RegionKind::t_lent && region.root == receiver)
            || (region.kind == RegionKind::t_unknown && _storage.may_be_one(region.type, owner));
    };

    // a whole value is written through its own members alone
    const auto stores = [&](const ValueType &written) {
        return written.is_unknown() || (plain(written) != owner && _storage.holds(owner, written));
    };

    for (const Region &region : _shared_writes.empty() ? Regions {} : _storage.left_shared(method)) {
        for (const ValueType &written : _shared_writes) {
            if (own(region) && stores(written) && _storage.may_be_one(region.type, written)) {
                KeptBorrow found = left;
                found.holder = "an object, a static or a closure";
                found.writes = { written };
                return found;
            }
        }
    }

    const Regions lent = _storage.left_lent(method);

    for (const VarDeclNode *param : decl.args) {
        if (param == nullptr || !param->has_type() || !param->type().is_pointer()) {
            continue;
        }

        // a way to write a part of what `$this` stores, whether it was there before or not
        for (const ValueType &written : _ask.written_through(param->type().pointee())) {
            if (!stores(written)) {
                continue;
            }

            for (const Region &region : lent) {
                if (own(region) && _storage.may_be_one(region.type, written)) {
                    KeptBorrow found = left;
                    found.holder = fmt::format("'{}'", param->name_full());
                    found.writes = { written };
                    return found;
                }
            }
        }
    }

    return std::nullopt;
}

bool AST::KeptBorrows::reaches_inside(const AST::KeptBorrow &kept, const AST::ValueType &owner)
{
    std::vector<ValueType> inside = _storage.heap_types(owner);

    if (kept.of_a_frame) {
        inside.push_back(owner);
    }

    const auto reaches = [&](const ValueType &one) {
        return std::any_of(inside.begin(), inside.end(), [&](const ValueType &part) { return one.is_unknown() || _storage.holds(part, one); });
    };

    return std::any_of(kept.writes.begin(), kept.writes.end(), [&](const ValueType &one) {
        const std::vector<ValueType> behind = one.is_unknown() ? std::vector<ValueType> {} : _storage.heap_types(one);
        return reaches(one) || std::any_of(behind.begin(), behind.end(), reaches);
    });
}

bool AST::KeptBorrows::owns_beside_a_borrow(const AST::FunctionDeclNode &decl)
{
    for (size_t i = 0; i < decl.args.size(); i++) {
        if (decl.args[i] == nullptr || !decl.args[i]->has_type() || decl.args[i]->type().is_pointer()) {
            continue;
        }

        for (const ValueType &owned : std::vector<ValueType>(_storage.heap_types(decl.args[i]->type()))) {
            for (size_t j = 0; j < decl.args.size(); j++) {
                if (j == i || decl.args[j] == nullptr || !decl.args[j]->has_type()) {
                    continue;
                }

                const std::vector<ValueType> &named = _storage.held_types(decl.args[j]->type());

                if (std::any_of(named.begin(), named.end(), [&](const ValueType &one) { return _storage.may_be_one(owned, one); })) {
                    return true;
                }
            }
        }
    }

    return false;
}

std::vector<AST::ValueType> AST::KeptBorrows::allocated_for(const AST::ValueType &type)
{
    std::vector<ValueType> found = _storage.heap_types(type);

    for (size_t i = 0; type.is_class() && i < type.get_complex_type()->property_count(); i++) {
        const ValueType property = type.get_complex_type()->get_property_type(i);
        const std::vector<ValueType> &behind = _storage.heap_types(property);
        found.push_back(property);
        found.insert(found.end(), behind.begin(), behind.end());
    }

    return found;
}

bool AST::KeptBorrows::joins_arguments(
    const AST::KeptBorrow &kept,
    const AST::FunctionDeclNode &decl,
    bool apart,
    const std::vector<AST::ValueType> &made
)
{
    std::vector<ValueType> joined = kept.names;

    for (const ValueType &one : kept.names) {
        if (!one.is_unknown()) {
            const std::vector<ValueType> behind = _storage.heap_types(one);
            joined.insert(joined.end(), behind.begin(), behind.end());
        }
    }

    const auto met_by = [&](const std::vector<ValueType> &types) {
        return std::any_of(types.begin(), types.end(), [&](const ValueType &type) {
            return std::any_of(joined.begin(), joined.end(), [&](const ValueType &one) { return _storage.may_be_one(type, one); });
        });
    };

    size_t named = 0;
    size_t owned = 0;

    for (const VarDeclNode *param : decl.args) {
        if (param == nullptr || !param->has_type()) {
            continue;
        }

        if (met_by(_storage.held_types(param->type()))) {
            named++;
        }
        else if (!param->type().is_pointer() && met_by(_storage.heap_types(param->type()))) {
            owned++;
        }
    }

    return named > 0 && ((apart && named + owned > 1) || met_by(made));
}
