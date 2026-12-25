#include "AST/ASTBesideMove.h"

#include "AST/ASTAccessFamily.h"
#include "AST/ASTBorrowFlow.h"
#include "AST/ASTConstness.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTCopy.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTOperandKind.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTReturnedPlace.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace
{
    // a copy of a handle is one more count on the object it names
    bool is_shared_handle(const AST::ValueType &type)
    {
        return AST::classify_copy(type) == AST::CopyKind::t_retain;
    }

    const AST::ComplexType *layout_of(const AST::ValueType &type)
    {
        return type.has_complex_type() ? type.get_complex_type() : nullptr;
    }

    bool is_one_storage(const AST::ValueType &a, const AST::ValueType &b)
    {
        if (a.is_primitive() && b.is_primitive()) {
            return AST::access_family_of(a) == AST::access_family_of(b);
        }

        if (a.is_inline_array() || b.is_inline_array()) {
            return a.is_inline_array() && b.is_inline_array() && is_one_storage(a.array_element(), b.array_element());
        }

        if (layout_of(a) != nullptr || layout_of(b) != nullptr) {
            return layout_of(a) == layout_of(b);
        }

        return !a.is_primitive() && !b.is_primitive();
    }

    // may storage of the inner type lie in what a value of the outer one owns, behind a handle it may be the
    // last of too
    bool may_lie_inside(const AST::ValueType &outer, const AST::ValueType &inner)
    {
        std::vector<AST::ValueType> pending{outer};
        std::unordered_set<const AST::ComplexType *> seen;

        if (inner.is_unknown() || inner.is_void() || inner.is_type_param()) {
            return true;
        }

        while (!pending.empty()) {
            const AST::ValueType next = std::move(pending.back());
            pending.pop_back();

            // nothing says what an object behind an interface is, or what a closure captured
            const bool may_be_anything = next.is_unknown() || next.is_void() || next.is_type_param() || next.is_interface() || next.is_callable();

            if (may_be_anything || is_one_storage(next, inner)) {
                return true;
            }

            if (next.is_inline_array()) {
                pending.push_back(next.array_element());
                continue;
            }

            const AST::ComplexType *complex = layout_of(next);

            if (next.is_pointer() || next.is_weak() || complex == nullptr || !seen.insert(complex).second) {
                continue;
            }

            for (const AST::ValueType &argument : complex->instantiation_args) {
                if (!argument.is_const_value()) {
                    pending.push_back(argument);
                }
            }

            for (size_t i = 0; i < complex->property_count(); i++) {
                const AST::ValueType property = complex->get_property_type(i);

                if (!property.is_pointer()) {
                    pending.push_back(property);
                    continue;
                }

                if (!property.is_nullable()) {
                    continue;
                }

                // storage a raw pointer names may be its own, and bytes of an author's may hold anything
                if (!AST::RunningCode::is_supplied_type(*complex) && AST::access_family_of(property.pointee()) == AST::AccessFamily::t_byte) {
                    return true;
                }

                pending.push_back(property.pointee());
            }
        }

        return false;
    }

    bool any_lies_inside(const AST::ValueType &outer, const std::vector<AST::ValueType> &inner)
    {
        return std::any_of(inner.begin(), inner.end(), [&](const AST::ValueType &type) {
            return may_lie_inside(outer, type);
        });
    }

    // a value made here that names nothing: what it owns is its own, and stays in its slot until the
    // statement is over
    bool is_its_own(const AST::ExprNode &expr)
    {
        const AST::ValueType type = expr.result_type();

        return !AST::is_undetermined_type(type) && !type.is_pointer() && !type.is_void() && !type.is_callable()
            && !AST::is_place_expression(expr) && !AST::read_reaches_storage(expr) && AST::named_types(type).empty();
    }

    // a container's element lies in the container, whatever the key is
    bool answers_an_element(const AST::ExprNode &call)
    {
        const AST::FunctionDeclNode *callee = AST::called_declaration(call);

        return callee != nullptr && AST::hands_out_element(*callee);
    }

    AST::ExprNode *under_address(AST::ExprNode *expr)
    {
        expr = AST::strip_implicit_casts(expr);

        return expr != nullptr && expr->get_node_type() == AST::NodeType::n_expr_addrof
            ? AST::strip_implicit_casts(static_cast<AST::AddrOfExprNode *>(expr)->operand)
            : expr;
    }

    // names nothing, and has nothing under it to walk
    bool is_nameless_leaf(AST::NodeType kind)
    {
        switch (kind) {
            case AST::NodeType::n_null:
            case AST::NodeType::n_literal:
            case AST::NodeType::n_literal_float:
            case AST::NodeType::n_literal_int:
            case AST::NodeType::n_literal_bool:
            case AST::NodeType::n_literal_string:
            case AST::NodeType::n_expr_const_ref:
            case AST::NodeType::n_expr_generic_value:
            case AST::NodeType::n_expr_class_alloc:
            case AST::NodeType::n_expr_function_ref:
            case AST::NodeType::n_expr_constant_data:

            // with nothing written in them
            case AST::NodeType::n_expr_call:
            case AST::NodeType::n_expr_closure:
            case AST::NodeType::n_expr_array_literal:
            case AST::NodeType::n_expr_map_literal:
            case AST::NodeType::n_string_interpolation:

            // a move under a `?->` that may not run is refused, so none stands beside its marker
            case AST::NodeType::n_expr_chain_base:
                return true;

            default:
                return false;
        }
    }

    AST::ValueType type_at(const AST::AccessPath &place)
    {
        AST::ValueType at = AST::value_type_of(place.root->type());

        for (const AST::Projection &step : place.projections) {
            at = AST::type_after(at, step);
        }

        return at;
    }

    // **the types of the storage a place is found through and is in**, where that is not the variable's own, and
    // of what the value there names
    std::vector<AST::ValueType> reached_types(const AST::AccessPath &place, bool reads_value)
    {
        std::vector<AST::ValueType> found;
        AST::ValueType at = place.root->type();

        const auto add_named = [&](const AST::ValueType &type) {
            const std::vector<AST::ValueType> named = AST::named_types(type);
            found.insert(found.end(), named.begin(), named.end());
        };

        const auto step_through = [&]() {
            while (at.is_pointer()) {
                at = at.pointee();
                found.push_back(at);
            }
        };

        for (const AST::Projection &step : place.projections) {
            const bool is_raw_element = step.kind != AST::ProjectionKind::t_field && at.is_pointer() && at.is_nullable();
            step_through();

            if (is_raw_element) {
                continue;
            }

            const AST::ValueType inside = AST::type_after(at, step);

            // a container's elements are its own, or wherever what it is made of points
            if (inside.is_unknown() || (step.kind != AST::ProjectionKind::t_field && !at.is_inline_array())) {
                add_named(at);
            }

            // everything further in was counted, but for what an object in there holds
            if (inside.is_unknown()) {
                return found;
            }

            at = inside;
        }

        step_through();

        if (reads_value) {
            add_named(at);
        }

        return found;
    }

    void add_handover(
        AST::ExprNode *operand,
        const std::vector<std::string> &below,
        const TokenReference &at,
        bool is_whole,
        std::vector<AST::Handover> &into
    )
    {
        std::vector<AST::ExprNode *> places{under_address(operand)};

        // a `match` over places hands over whichever its arm names
        for (size_t i = 0; i < places.size(); i++) {
            if (places[i] == nullptr) {
                continue;
            }

            if (places[i]->get_node_type() == AST::NodeType::n_expr_match) {
                for (const AST::MatchExprNode::Arm &arm : static_cast<AST::MatchExprNode *>(places[i])->arms) {
                    places.push_back(AST::strip_implicit_casts(arm.value));
                }

                continue;
            }

            AST::AccessPath path = AST::access_path_of(places[i]);

            if (!path.is_known() || !path.root->has_type()) {
                continue;
            }

            for (const std::string &field : below) {
                path.projections.push_back(AST::Projection::of_field(field));
            }

            const AST::ValueType type = type_at(path);

            if (AST::needs_destruction(type)) {
                into.push_back(AST::Handover{std::move(path), type, at, is_whole});
            }
        }
    }

    struct HandoverCollector : public AST::RecursiveVisitor
    {
        std::vector<AST::Handover> found;
        const AST::ExprNode *whole = nullptr;
        const AST::StoredHandovers *stored = nullptr;

        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}

        // lent, the literal keeps what is in it
        void visit_addr_of_expr(AST::AddrOfExprNode &node) override
        {
            if (node.operand == nullptr || node.operand->get_node_type() != AST::NodeType::n_varref) {
                AST::RecursiveVisitor::visit_addr_of_expr(node);
            }
        }

        void visitVarRef(AST::VarRefNode &node) override
        {
            const AST::VarDeclNode *root = AST::place_root_of(&node);

            if (stored == nullptr || root == nullptr) {
                return;
            }

            if (const auto held = stored->find(root); held != stored->end()) {
                for (const auto &moved : held->second) {
                    found.push_back(*moved);
                    found.back().whole = &node == whole;
                }
            }
        }

        // what an arm that leaves hands over is gone from a statement that goes no further
        void visit_match(AST::MatchExprNode &node) override
        {
            if (node.subject != nullptr) {
                node.subject->accept(*this);
            }

            for (AST::MatchExprNode::Arm &arm : node.arms) {
                if (arm.scope != nullptr && AST::scope_always_exits(*arm.scope)) {
                    continue;
                }

                if (arm.scope != nullptr) {
                    arm.scope->accept(*this);
                }

                if (arm.value != nullptr) {
                    arm.value->accept(*this);
                }
            }
        }

        void visit_move_expr(AST::MoveExprNode &node) override
        {
            add_handover(node.operand, {}, node.token_move, &node == whole, found);
            AST::RecursiveVisitor::visit_move_expr(node);
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            AST::RecursiveVisitor::visitFunctionCallExpr(node);

            const AST::VarDeclNode *self = AST::method_this_of(node.decl);

            if (self != nullptr && self->takes_ownership && !node.arguments.empty() && node.arguments[0] != nullptr) {
                add_handover(node.arguments[0], {}, node.token_function_name, false, found);
                return;
            }

            for (AST::Handover &moved : AST::handovers_by(node)) {
                moved.whole = false;
                found.push_back(std::move(moved));
            }
        }
    };
}

std::vector<AST::Handover> AST::handovers_in(AST::ExprNode *expr, const AST::StoredHandovers *stored)
{
    HandoverCollector collector;
    collector.stored = stored;
    collector.whole = strip_implicit_casts(expr);

    if (expr != nullptr) {
        expr->accept(collector);
    }

    return std::move(collector.found);
}

std::vector<AST::Handover> AST::handovers_by(const AST::ExprNode &call)
{
    std::vector<Handover> found;

    if (call.get_node_type() != NodeType::n_expr_call) {
        return found;
    }

    const auto &node = static_cast<const FunctionCallExprNode &>(call);

    if (AST::method_this_of(node.decl) == nullptr || node.arguments.empty() || node.arguments[0] == nullptr) {
        return found;
    }

    for (const auto &path : node.decl->receiver_consumed_paths) {
        add_handover(node.arguments[0], path, node.token_function_name, true, found);
    }

    return found;
}

bool AST::is_finished(const AST::ValueType &type)
{
    return !is_undetermined_type(type) && !type.is_pointer() && !needs_destruction(type)
        && classify_copy(type) == CopyKind::t_bytes && named_types(type).empty();
}

bool AST::argument_forwards(const AST::ValueType &wanted)
{
    if (wanted.is_pointer()) {
        return true;
    }

    if (is_undetermined_type(wanted) || wanted.is_primitive() || wanted.is_void()) {
        return false;
    }

    return !needs_destruction(wanted);
}

struct AST::BesideMove::Mention
{
    ExprNode *node = nullptr;

    // no root where nobody knows what it names
    AccessPath path;

    bool is_static = false;

    // may a slot asked for here live as long as the operand
    bool slot_lasts = false;

    // written to, so what stands there is not looked at
    bool is_written = false;

    // the place it is read on the way to that a call is lent and only reads, so a copy of that does as well
    ExprNode *copied_at = nullptr;
};

// every place under an expression, the longest path at each. total over the tree through `RecursiveVisitor`,
// and a leaf it has no word for names anything
class AST::BesideMove::Mentions : public AST::RecursiveVisitor
{
public:
    std::vector<Mention> found;

    Mentions(bool reads, bool slot_lasts) : _reads(reads), _slot_lasts(slot_lasts) {};

    void look(ExprNode *expr)
    {
        if (expr == nullptr) {
            return;
        }

        if (!_reads && is_its_own(*expr)) {
            return;
        }

        AccessPath path = access_path_of(expr);

        if (path.is_known()) {
            found.push_back(Mention{expr, std::move(path), false, _slot_lasts});
            look_at_indices(expr);
            return;
        }

        const NodeType kind = expr->get_node_type();

        if (kind == NodeType::n_expr_static_property) {
            found.push_back(Mention{expr, {}, true, false});
            return;
        }

        const bool outside = std::exchange(_slot_lasts, _slot_lasts && forwards(*expr));
        const size_t before = _edges;

        expr->accept(*this);
        _slot_lasts = outside;

        if (_edges == before && !is_nameless_leaf(kind)) {
            found.push_back(Mention{expr, {}, false, false});
        }
    }

    void visitFunctionCallExpr(FunctionCallExprNode &node) override { look_at_arguments(node); };

    void visit_indirect_call_expr(IndirectCallExprNode &node) override
    {
        _edges++;
        look(node.callee);
        look_at_arguments(node);
    }

    void visitFunctionDecl(FunctionDeclNode &) override {};
    void visit_type_decl(TypeDeclNode &) override {};

protected:
    ExprNode *rewrite_value_edge(ExprNode *expr) override
    {
        _edges++;

        // the bytes of a finished value are all there is to it. a place of any other type is read for a
        // copy, a handle's for one that names the same object
        if (_reads || expr == nullptr || !AST::is_finished(value_result_type(*expr))) {
            look(expr);
        }

        return expr;
    }

    ExprNode *rewrite_place_edge(ExprNode *expr) override
    {
        _edges++;
        look(expr);
        return expr;
    }

    void statement_edge(Node *node) override
    {
        _edges++;
        const bool outside = std::exchange(_slot_lasts, false);
        RecursiveVisitor::statement_edge(node);
        _slot_lasts = outside;
    }

private:
    static bool forwards(const ExprNode &expr)
    {
        switch (expr.get_node_type()) {
            case NodeType::n_expr_addrof:
            case NodeType::n_expr_deref:
            case NodeType::n_expr_peel:
            case NodeType::n_member_access:
            case NodeType::n_expr_index:
            case NodeType::n_expr_call:
            case NodeType::n_expr_indirect_call:
                return true;

            case NodeType::n_type_cast:
                return static_cast<const TypeCastNode &>(expr).is_implcit;

            default:
                return false;
        }
    }

    void look_at_arguments(ExprNode &call)
    {
        std::vector<ExprNode *> &arguments = *call_arguments_of(call);

        for (size_t i = 0; i < arguments.size(); i++) {
            const ValueType wanted = called_parameter_type(call, i);
            _edges++;

            // a number says nothing of where it came from
            if (!_reads && (AST::is_finished(wanted) || (i > 0 && answers_an_element(call)))) {
                continue;
            }

            const bool outside = std::exchange(_slot_lasts, _slot_lasts && argument_forwards(wanted));
            const size_t before = found.size();
            look(arguments[i]);

            // the one nearest to the answer is the smallest
            if (_slot_lasts && is_const_borrow(wanted) && is_lent_a_copyable(*arguments[i])) {
                for (size_t at = before; at < found.size(); at++) {
                    found[at].copied_at = under_address(strip_implicit_casts(arguments[i]));
                }
            }

            _slot_lasts = outside;
        }
    }

    static bool is_lent_a_copyable(ExprNode &argument)
    {
        ExprNode *lent = strip_implicit_casts(&argument);

        // a place under its `&`, or what a call answered a borrow of
        if (lent->get_node_type() == NodeType::n_expr_addrof
                ? !is_place_expression(*under_address(lent))
                : call_arguments_of(*lent) == nullptr || !lent->result_type().is_pointer()) {
            return false;
        }

        const ValueType type = value_result_type(*under_address(lent));
        return !is_undetermined_type(type) && classify_copy(type) != CopyKind::t_none;
    }

    // what the brackets along a path read, which is no part of the path
    void look_at_indices(ExprNode *place)
    {
        const bool outside = std::exchange(_slot_lasts, false);

        for (; place != nullptr; place = step_into_place(place)) {
            if (place->get_node_type() != NodeType::n_expr_index) {
                continue;
            }

            auto &index = static_cast<IndexExprNode &>(*place);

            if (index.element_call == nullptr) {
                value_edges(index.indices);
                continue;
            }

            if (!_reads && answers_an_element(*index.element_call)) {
                continue;
            }

            for (size_t i = 1; i < index.element_call->arguments.size(); i++) {
                value_edge(index.element_call->arguments[i]);
            }
        }

        _slot_lasts = outside;
    }

    bool _reads;
    bool _slot_lasts;
    size_t _edges = 0;
};

bool AST::BesideMove::is_apart(const Mention &mention, const Handover &taken) const
{
    const VarDeclNode *owner = taken.place.root;

    if (mention.is_static) {
        return !_flow.escaped(owner, _around) || AST::named_types(mention.node->result_type()).empty();
    }

    const VarDeclNode *root = mention.path.root;

    if (root == nullptr || !root->has_type()) {
        return false;
    }

    if (root == owner) {
        return path_overlap(mention.path, taken.place) == Overlap::t_disjoint;
    }

    // what a borrow from outside the body names is the caller's to keep apart, of `$this` as of any other:
    // notes/view_lifetimes.md. in here another variable names it only where it was made from it
    if (!_flow.names(root, taken.place, _around)) {
        return true;
    }

    const std::vector<ValueType> reached = reached_types(mention.path, !mention.is_written);

    const bool may_meet = any_lies_inside(taken.type, reached)
        || (!taken.place.projections.empty() && std::any_of(reached.begin(), reached.end(), [&](const ValueType &type) {
            return may_lie_inside(type, taken.type);
        }));

    // storage and handles of its own, or of a kind that is not in what is taken
    return !may_meet;
}

std::vector<AST::BesideMove::Mention> AST::BesideMove::named(
    AST::ExprNode &expr,
    const AST::Handover &taken,
    bool reads,
    const AST::ExprNode *written
) const
{
    Mentions mentions(reads, true);
    mentions.look(&expr);

    std::vector<Mention> found;

    for (Mention &mention : mentions.found) {
        mention.is_written = written != nullptr && under_address(mention.node) == written;

        if (is_apart(mention, taken)) {
            continue;
        }

        // the bytes of the variable itself are there after the move, and these say nothing else
        if (mention.path.root == taken.place.root && AST::stays_in_the_frame(mention.path) && AST::is_finished(type_at(mention.path))) {
            continue;
        }

        found.push_back(std::move(mention));
    }

    return found;
}

namespace
{
    // the last handle `place` is read through that belongs to what is taken, `place` itself included
    AST::ExprNode *handle_in(AST::ExprNode *place, const AST::Handover &taken, bool below_only)
    {
        const AST::ExprNode *itself = under_address(place);

        for (AST::ExprNode *next = place; next != nullptr; next = step_into_place(next)) {
            if (!AST::is_place_expression(*next) || next->get_node_type() == AST::NodeType::n_expr_deref
                || (below_only && next == itself) || !is_shared_handle(AST::value_result_type(*next))) {
                continue;
            }

            const AST::AccessPath path = AST::access_path_of(next);

            if (path.root == taken.place.root && path.projections.size() >= taken.place.projections.size()) {
                return next;
            }
        }

        return nullptr;
    }
}

bool AST::BesideMove::can_be_copied(const Mention &mention, const Handover &taken)
{
    return mention.copied_at != nullptr
        && !any_lies_inside(taken.type, AST::named_types(value_result_type(*mention.copied_at)));
}

void AST::BesideMove::settle(const Operand &operand, const AST::Handover &taken, bool taken_after, Keeping &into) const
{
    if (operand.expr == nullptr || into.refused != nullptr) {
        return;
    }

    ExprNode &expr = *strip_implicit_casts(operand.expr);
    ExprNode *place = under_address(&expr);

    // a value lent out of a slot of its own is made where it stands, in front of what comes after it
    const bool is_made_for_it = operand.use != OperandUse::t_value && !read_reaches_storage(*place) && !place->result_type().is_pointer();
    const bool is_value = operand.use == OperandUse::t_value || is_made_for_it;

    const ValueType read = is_value && !is_made_for_it && !is_undetermined_type(operand.wanted) && !operand.wanted.is_pointer()
        ? operand.wanted
        : ValueType::make_mutable(value_result_type(*place));

    std::vector<ValueType> names = AST::named_types(read);
    const bool copy_is_enough = !any_lies_inside(taken.type, names);

    if (!is_value) {
        names.push_back(read);
    }

    std::vector<Mention> beside;

    // what is given away may be a part of what is lent
    const bool is_part_of_it = !is_value && !taken.place.projections.empty() && may_lie_inside(read, taken.type);

    if (is_part_of_it || any_lies_inside(taken.type, names)) {
        beside = named(is_made_for_it ? *place : expr, taken, false);
    }

    const bool ends_late = taken.whole && operand.reader_only_stores;

    if (ends_late && (is_value || operand.only_read || is_shared_handle(taken.type))) {
        beside.clear();
    }

    std::vector<ExprNode *> held;
    bool all_held = operand.slots_last && !ends_late;

    for (const Mention &mention : beside) {
        ExprNode *handle = nullptr;

        if (operand.slots_last && !ends_late && mention.slot_lasts && mention.path.root == taken.place.root) {
            // a write to the slot of a handle is to be seen in the object the slot is in
            if (!operand.only_read && !operand.is_receiver) {
                handle = handle_in(mention.node, taken, true);
            }

            if (handle == nullptr) {
                handle = handle_in(mention.node, taken, false);
            }
        }

        if (handle == nullptr && operand.slots_last && !ends_late && can_be_copied(mention, taken)) {
            handle = mention.copied_at;
        }

        all_held = handle != nullptr;

        if (!all_held) {
            break;
        }

        held.push_back(handle);
    }

    bool copied = false;

    if (!beside.empty() && !all_held) {
        copied = !is_value && operand.only_read && copy_is_enough && classify_copy(read) != CopyKind::t_none;

        if (!copied) {
            into.refused = &taken;
            return;
        }

        held.clear();
    }

    const bool keeps = copied || !held.empty();

    // gone once it was handed on, and the slot of either would be filled after that
    if (!taken.whole && !taken_after && keeps) {
        into.refused = &taken;
        return;
    }

    // what is still read on the way to a value or an address nobody keeps
    if (!taken.whole && operand.may_run_late && !copied && !is_made_for_it) {
        std::vector<Mention> late = named(expr, taken, true);

        std::erase_if(late, [&](const Mention &mention) {
            if (mention.copied_at != nullptr && std::find(held.begin(), held.end(), mention.copied_at) != held.end()) {
                return true;
            }

            const ExprNode *handle = mention.path.root == taken.place.root ? handle_in(mention.node, taken, false) : nullptr;
            return handle != nullptr && std::find(held.begin(), held.end(), handle) != held.end();
        });

        if (!late.empty()) {
            const ValueType made = expr.result_type();

            if (!taken_after || made.is_void() || is_undetermined_type(made)) {
                into.refused = &taken;
                return;
            }

            // a place looked at where it is has no value to put away but a copy
            if (operand.use == OperandUse::t_looked_at) {
                if (classify_copy(read) == CopyKind::t_none) {
                    into.refused = &taken;
                    return;
                }

                copied = true;
            }
            else {
                into.slotted = true;
            }
        }
    }

    into.copied |= copied;
    into.held.insert(into.held.end(), held.begin(), held.end());
}

bool AST::BesideMove::outlives(AST::ExprNode &place, const AST::Handover &taken, bool is_seated) const
{
    // the object is kept by the handle that is on its way into it
    if (taken.whole && is_shared_handle(taken.type)) {
        return true;
    }

    // in the bytes of the variable that was emptied, which are there to be filled again. an element is not known
    // to be empty, and a write to one ends what it held
    const auto is_there = [&](const Mention &mention) {
        const bool ends_an_element = needs_destruction(value_result_type(place))
            && std::any_of(mention.path.projections.begin(), mention.path.projections.end(), [](const Projection &step) {
                return step.kind != ProjectionKind::t_field;
            });

        return is_seated && !ends_an_element && under_address(mention.node) == under_address(&place)
            && mention.path.root == taken.place.root && AST::stays_in_the_frame(mention.path);
    };

    const auto outlived = [&](const std::vector<Mention> &mentions) {
        return std::all_of(mentions.begin(), mentions.end(), is_there);
    };

    std::vector<ValueType> names = AST::named_types(value_result_type(place));
    names.push_back(value_result_type(place));

    if (any_lies_inside(taken.type, names) && !outlived(named(place, taken, false, under_address(&place)))) {
        return false;
    }

    // and what is read to find it, once the value on its way was worked out
    return taken.whole || outlived(named(place, taken, true, under_address(&place)));
}

bool AST::BesideMove::reads(AST::ExprNode &expr, const AST::Handover &taken) const
{
    return !named(expr, taken, true).empty();
}

bool AST::BesideMove::names_gone(AST::Node &statement, const AST::Handover &taken) const
{
    Mentions mentions(true, false);

    if (make_ref(&statement).is_expression_node()) {
        mentions.look(static_cast<ExprNode *>(&statement));
    }
    else {
        statement.accept(mentions);
    }

    // the variable itself is known to be empty, and a use of it is refused for that
    return std::any_of(mentions.found.begin(), mentions.found.end(), [&](const Mention &mention) {
        return mention.path.root != taken.place.root && !is_apart(mention, taken);
    });
}

namespace
{
    // what arrives in the literal with the value and is not ended on the way
    void whole_values_in(AST::ExprNode *expr, std::vector<const AST::ExprNode *> &into)
    {
        expr = AST::strip_implicit_casts(expr);

        if (expr == nullptr) {
            return;
        }

        into.push_back(expr);

        if (expr->get_node_type() != AST::NodeType::n_expr_call) {
            return;
        }

        const auto &call = static_cast<const AST::FunctionCallExprNode &>(*expr);

        if (AST::only_stores_arguments(call)) {
            for (AST::ExprNode *argument : call.arguments) {
                whole_values_in(argument, into);
            }
        }
    }
}

const AST::VarDeclNode *AST::literal_built_by(const AST::Node &statement)
{
    switch (statement.get_node_type()) {
        case NodeType::n_vardecl: {
            const auto &decl = static_cast<const VarDeclNode &>(statement);
            return decl.statement_temp ? &decl : nullptr;
        }

        case NodeType::n_assign: {
            const auto &fill = static_cast<const AssignNode &>(statement);
            return fill.fills_literal ? place_root_of(fill.target) : nullptr;
        }

        case NodeType::n_expr_call: {
            const auto &fill = static_cast<const FunctionCallExprNode &>(statement);
            return fill.fills_literal && !fill.arguments.empty() ? place_root_of(fill.arguments[0]) : nullptr;
        }

        default:
            return nullptr;
    }
}

void AST::StatementPieces::note(const AST::Node &piece)
{
    HandoverCollector collector;
    collector.stored = &_stored;
    const_cast<Node &>(piece).accept(collector);

    const VarDeclNode *literal = literal_built_by(piece);
    std::vector<const ExprNode *> whole;

    if (literal != nullptr && piece.get_node_type() == NodeType::n_assign) {
        whole_values_in(static_cast<const AssignNode &>(piece).value_expr, whole);
    }
    else if (literal != nullptr && piece.get_node_type() == NodeType::n_expr_call) {
        const auto &fill = static_cast<const FunctionCallExprNode &>(piece);

        for (size_t i = 1; i < fill.arguments.size(); i++) {
            whole_values_in(fill.arguments[i], whole);
        }
    }

    std::vector<std::shared_ptr<const Handover>> kept;

    for (const ExprNode *value : whole) {
        for (Handover &moved : handovers_in(const_cast<ExprNode *>(value), &_stored)) {
            if (moved.whole) {
                kept.push_back(std::make_shared<const Handover>(std::move(moved)));
            }
        }
    }

    for (Handover &moved : collector.found) {
        const bool is_kept = std::any_of(kept.begin(), kept.end(), [&](const auto &one) {
            return one->place.root == moved.place.root && path_overlap(one->place, moved.place) != Overlap::t_disjoint;
        });

        if (!is_kept) {
            _gone.push_back(std::make_shared<const Handover>(std::move(moved)));
        }
    }

    if (!kept.empty()) {
        std::vector<std::shared_ptr<const Handover>> &in_literal = _stored[literal];
        in_literal.insert(in_literal.end(), kept.begin(), kept.end());
    }
}

const AST::Handover *AST::StatementPieces::gone_beside(AST::Node &piece, const AST::BorrowFlow &flow) const
{
    const BesideMove beside(flow, piece);

    const auto found = std::find_if(_gone.begin(), _gone.end(), [&](const auto &one) {
        return beside.names_gone(piece, *one);
    });

    return found != _gone.end() ? found->get() : nullptr;
}
