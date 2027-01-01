#include "AST/ASTOperandKind.h"

#include "AST/ASTBesideMove.h"
#include "AST/ASTBorrowFlow.h"
#include "AST/ASTConstness.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTQuietOperand.h"
#include "AST/ASTRunningCode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/OperatorNode.h"
#include "AST/ScopeNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "Compiler/CompilerException.h"

#include <algorithm>

namespace
{
    using namespace AST;

    // a method of the library's that hands out a window and only looks its receiver up: it is const, or stands beside
    // one that is. a `T` it answers is somebody's value and no window
    bool is_window_of_receiver(const FunctionDeclNode &decl)
    {
        const FunctionDeclNode &written = *decl.template_or_self();

        if (!RunningCode::is_supplied(decl) || !decl.has_receiver() || written.return_type == nullptr
            || written.get_return_type().is_pointer() || written.get_return_type().is_type_param()) {
            return false;
        }

        if (receiver_is_const(decl)) {
            return true;
        }

        const ValueType receiver = target_type_of(decl.args[0]->type());
        const std::vector<FunctionDeclNode *> beside = receiver.has_complex_type()
            ? find_member_functions(receiver.get_complex_type(), decl.func_name())
            : std::vector<FunctionDeclNode *> {};

        return std::any_of(beside.begin(), beside.end(), [&](const FunctionDeclNode *other) {
            return other->args.size() == decl.args.size() && receiver_is_const(*other);
        });
    }

    // what a call says: a part of what it is lent, a view of it, a borrow, or a value
    OperandNode call_node(FunctionCallExprNode &call)
    {
        ExprNode *first = call.arguments.empty() ? nullptr : call.arguments[0];

        if (call.decl != nullptr && first != nullptr) {
            if (answers_a_part(*call.decl)) {
                return {OperandShape::t_element, first};
            }

            // a window written out, `$l->sub()`, names what it was asked of as a converted one does
            if ((call.is_conversion || is_window_of_receiver(*call.decl)) && !named_types(call.result_type()).empty()) {
                return {OperandShape::t_view, first};
            }
        }

        return {call.result_type().is_pointer() ? OperandShape::t_handed_out : OperandShape::t_made, nullptr};
    }

    OperandNode index_node(IndexExprNode &index)
    {
        if (index.element_call == nullptr) {
            return {OperandShape::t_step, index.base};
        }

        const FunctionCallExprNode &call = *index.element_call;

        if (call.decl == nullptr || call.arguments.empty()) {
            return {OperandShape::t_bound, call.arguments.empty() ? index.base : call.arguments[0]};
        }

        if (answers_a_part(*call.decl)) {
            return {OperandShape::t_element, call.arguments[0]};
        }

        return {call.result_type().is_pointer() ? OperandShape::t_written_bracket : OperandShape::t_made, call.arguments[0]};
    }

    // an address cast to an address is on the way to a place. any other cast makes a value, whatever it read
    OperandNode cast_node(TypeCastNode &cast)
    {
        const ValueType &to = cast.cast_to;
        return {to.is_pointer() || to.is_c_function() ? OperandShape::t_step : OperandShape::t_made, cast.expr};
    }

    // what stands in the brackets of one step
    std::vector<ExprNode *> keys_of(ExprNode &place)
    {
        if (place.get_node_type() == NodeType::n_expr_index) {
            auto &index = static_cast<IndexExprNode &>(place);

            if (index.element_call == nullptr) {
                return index.indices;
            }

            return {index.element_call->arguments.begin() + 1, index.element_call->arguments.end()};
        }

        const std::vector<ExprNode *> *arguments = call_arguments_of(place);

        if (arguments == nullptr || arguments->empty()) {
            return {};
        }

        return {arguments->begin() + 1, arguments->end()};
    }

    // an address somebody stored is a value like any other
    bool is_worked_out(ExprNode &expr)
    {
        switch (operand_node(expr).shape) {
            case OperandShape::t_element:
            case OperandShape::t_written_bracket:
            case OperandShape::t_handed_out:
            case OperandShape::t_branch:
            case OperandShape::t_bound:
                return true;

            case OperandShape::t_step: {
                if (expr.get_node_type() == NodeType::n_type_cast) {
                    ExprNode *inner = static_cast<TypeCastNode &>(expr).expr;
                    return inner != nullptr && is_worked_out(*inner);
                }

                return expr.get_node_type() == NodeType::n_expr_addrof || expr.get_node_type() == NodeType::n_expr_index;
            }

            case OperandShape::t_constant:
            case OperandShape::t_variable:
            case OperandShape::t_static:
            case OperandShape::t_marker:
            case OperandShape::t_view:
            case OperandShape::t_made:
                return false;
        }

        return true;
    }

    OperandKind place_kind(ExprNode &expr)
    {
        bool is_written = false;

        // on the way through an object, which others hold as well
        bool is_shared = false;

        // the address of a variable is as good as the variable
        ExprNode *named = strip_implicit_casts(&expr);

        if (named->get_node_type() == NodeType::n_expr_addrof) {
            named = static_cast<AddrOfExprNode *>(named)->operand;
        }

        for (ExprNode *place = &expr; place != nullptr;) {
            const OperandNode node = operand_node(*place);

            switch (node.shape) {
                case OperandShape::t_constant:
                    return OperandKind::t_quiet;

                case OperandShape::t_variable:
                    return is_written ? OperandKind::t_written_bracket
                        : is_in_the_frame(*named) ? OperandKind::t_frame
                        : OperandKind::t_found_again;

                // the marker by itself is the slot the question left
                case OperandShape::t_marker:
                    if (place == &expr) {
                        return OperandKind::t_quiet;
                    }

                    return is_written ? OperandKind::t_written_bracket : OperandKind::t_found_again;

                case OperandShape::t_static:
                    return is_written ? OperandKind::t_written_bracket : OperandKind::t_found_again;

                case OperandShape::t_step:
                case OperandShape::t_element:
                    break;

                case OperandShape::t_written_bracket:
                    is_written = true;
                    break;

                case OperandShape::t_view:
                    is_written = is_written || !RunningCode::is_supplied(*static_cast<FunctionCallExprNode &>(*place).decl);
                    break;

                case OperandShape::t_branch:
                    return is_written ? OperandKind::t_kept : OperandKind::t_branch;

                case OperandShape::t_handed_out:
                    return OperandKind::t_handed_out;

                // what is made for a value lasts as long as the value does
                case OperandShape::t_bound:
                    if (node.inner == nullptr || place_kind(*node.inner) != OperandKind::t_value) {
                        return OperandKind::t_kept;
                    }

                    [[fallthrough]];

                // a value is its reader's, and what lies in an object it holds is not
                case OperandShape::t_made:
                    return !is_shared ? OperandKind::t_value : is_written ? OperandKind::t_written_bracket : OperandKind::t_found_again;
            }

            const bool reaches_in = place->get_node_type() == NodeType::n_member_access || place->get_node_type() == NodeType::n_expr_index
                || place->get_node_type() == NodeType::n_expr_call;
            place = node.inner;

            if (place != nullptr && reaches_in) {
                const ValueType held = value_result_type(*place);
                is_shared = is_shared || held.is_class() || held.is_interface();
            }
        }

        return OperandKind::t_kept;
    }
}

bool AST::answers_a_part(const FunctionDeclNode &decl)
{
    return answers_an_element_alone(decl)
        || (RunningCode::is_supplied(decl) && decl.has_receiver() && decl.return_type != nullptr && decl.get_return_type().is_pointer()
            && !decl.get_return_type().is_nullable());
}

AST::OperandNode AST::operand_node(ExprNode &expr)
{
    switch (expr.get_node_type()) {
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

        // empty by now, what was in it is statements ahead
        case NodeType::n_expr_array_literal:
        case NodeType::n_expr_map_literal:
            return {OperandShape::t_constant, nullptr};

        case NodeType::n_varref:
            return {OperandShape::t_variable, nullptr};

        case NodeType::n_expr_static_property:
            return {OperandShape::t_static, nullptr};

        case NodeType::n_expr_chain_base:
            return {OperandShape::t_marker, nullptr};

        case NodeType::n_type_cast:
            return cast_node(static_cast<TypeCastNode &>(expr));

        case NodeType::n_expr_addrof:
            return {OperandShape::t_step, static_cast<AddrOfExprNode &>(expr).operand};

        case NodeType::n_expr_deref:
            return {OperandShape::t_step, static_cast<DerefExprNode &>(expr).operand};

        case NodeType::n_expr_peel:
            return {OperandShape::t_step, static_cast<PointerValueNode &>(expr).operand};

        case NodeType::n_member_access:
            return {OperandShape::t_step, static_cast<MemberAccessNode &>(expr).base_expr()};

        case NodeType::n_expr_index:
            return index_node(static_cast<IndexExprNode &>(expr));

        case NodeType::n_expr_call:
            return call_node(static_cast<FunctionCallExprNode &>(expr));

        case NodeType::n_expr_match:
            return {value_is_an_address(expr) ? OperandShape::t_branch : OperandShape::t_made, nullptr};

        // each answers a value, or a borrow somebody handed it
        case NodeType::n_expr_indirect_call:
        case NodeType::n_expr_null_coalesce:
        case NodeType::n_expr_optional_chain:
            return {expr.result_type().is_pointer() ? OperandShape::t_handed_out : OperandShape::t_made, nullptr};

        case NodeType::n_expr_binary:
        case NodeType::n_expr_unary:
        case NodeType::n_expr_move:
        case NodeType::n_expr_class_alloc:
        case NodeType::n_expr_retain:
        case NodeType::n_expr_strong:
        case NodeType::n_expr_closure:
        case NodeType::n_expr_instanceof:
        case NodeType::n_expr_const_ref:
        case NodeType::n_expr_const:
        case NodeType::n_string_interpolation:
            return {OperandShape::t_made, nullptr};

        case NodeType::n_expr_temp_bind:
            return {OperandShape::t_bound, static_cast<TemporaryBindExprNode &>(expr).body};

        // no operand is one of these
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

    throw Compiler::InternalCompilerException("a statement stands where an operand is asked for");
}

AST::OperandKind AST::operand_kind(ExprNode &expr, OperandUse use)
{
    const OperandKind kind = place_kind(expr);

    if (kind == OperandKind::t_quiet) {
        return kind;
    }

    switch (use) {
        // read where it stands, unless what was read still names the place
        case OperandUse::t_value:
            return operand_node(*strip_implicit_casts(&expr)).shape == OperandShape::t_view ? kind : OperandKind::t_value;

        case OperandUse::t_lent:
            return is_worked_out(expr) ? kind : OperandKind::t_value;

        case OperandUse::t_looked_at:
            return kind;
    }

    return OperandKind::t_kept;
}

bool AST::is_found_last(OperandKind kind)
{
    switch (kind) {
        case OperandKind::t_found_again:
        case OperandKind::t_written_bracket:
        case OperandKind::t_branch:
            return true;

        case OperandKind::t_quiet:
        case OperandKind::t_value:
        case OperandKind::t_frame:
        case OperandKind::t_handed_out:
        case OperandKind::t_kept:
            return false;
    }

    return false;
}

bool AST::lies_behind_an_address(ExprNode &place, const std::function<bool(const ChainBaseNode &)> &marker)
{
    // in a block, or an object, that somebody else can write
    bool is_behind = false;

    // in a block of an object a value holds: the value keeps the object, and nobody the block
    bool is_in_an_object = false;

    for (ExprNode *expr = &place; expr != nullptr;) {
        const OperandNode node = operand_node(*expr);

        switch (node.shape) {
            case OperandShape::t_variable:
            case OperandShape::t_static:
                return is_behind;

            case OperandShape::t_marker:
                return marker(static_cast<const ChainBaseNode &>(*expr));

            case OperandShape::t_element:
            case OperandShape::t_written_bracket:
                is_behind = true;
                break;

            // it names what it is a view of
            case OperandShape::t_view:
                break;

            case OperandShape::t_step: {
                if (node.inner == nullptr) {
                    return false;
                }

                const NodeType type = expr->get_node_type();
                const ValueType inner = node.inner->result_type();

                // what a raw address names is nobody's
                if (type == NodeType::n_expr_deref && inner.is_pointer() && inner.is_nullable()) {
                    return false;
                }

                if (type == NodeType::n_expr_index && static_cast<IndexExprNode *>(expr)->indexed_base_type().is_pointer()) {
                    return false;
                }

                const VarDeclNode *root = node.inner->get_node_type() == NodeType::n_varref ? place_root_of(node.inner) : nullptr;

                // a receiver stays for as long as its method runs
                if (type == NodeType::n_member_access && value_type_of(inner).is_class()
                    && !(root != nullptr && root->name_full() == "$this")) {
                    is_in_an_object = is_in_an_object || is_behind;
                    is_behind = true;
                }
                break;
            }

            case OperandShape::t_branch: {
                const auto &match = static_cast<const MatchExprNode &>(*expr);

                return std::any_of(match.arms.begin(), match.arms.end(), [&](const MatchExprNode::Arm &arm) {
                    return arm.value != nullptr && !expression_never_returns(*arm.value)
                        && ((is_behind && is_place_expression(*arm.value)) || lies_behind_an_address(*arm.value, marker));
                });
            }

            case OperandShape::t_made:
            case OperandShape::t_bound:
                return is_in_an_object;

            // nothing to move, and a borrow a body answered is that body's to say
            case OperandShape::t_constant:
            case OperandShape::t_handed_out:
                return false;
        }

        expr = node.inner;
    }

    return false;
}

bool AST::may_move_under(ExprNode &lent, const std::function<bool(const ChainBaseNode &)> &marker)
{
    return !(lent.result_type().is_pointer() && is_place_expression(*strip_implicit_casts(&lent))) && lies_behind_an_address(lent, marker);
}

bool AST::is_in_the_frame(ExprNode &expr)
{
    ExprNode *place = strip_implicit_casts(&expr);

    while (place != nullptr && place->get_node_type() == NodeType::n_member_access) {
        place = operand_node(*place).inner;

        if (place == nullptr) {
            return false;
        }

        const ValueType type = place->result_type();
        const ValueType holder = value_result_type(*place);
        const VarDeclNode *root = place->get_node_type() == NodeType::n_varref ? place_root_of(place) : nullptr;

        // a handle, or an address, may be another one by then. a receiver never is
        if ((holder.is_class() || type.is_nullable()) && !(root != nullptr && root->name_full() == "$this")) {
            return false;
        }
    }

    return place != nullptr && place->get_node_type() == NodeType::n_varref;
}

bool AST::runs_in_part(const ExprNode &expr)
{
    if (expr.get_node_type() == NodeType::n_expr_binary) {
        return binary_skips_rhs(static_cast<const BinaryExprNode &>(expr).op_node->op->type);
    }

    // a `match`, a `??`, a `?->` and what is bound around one
    switch (operand_node(const_cast<ExprNode &>(expr)).shape) {
        case OperandShape::t_branch:
        case OperandShape::t_bound:
            return true;

        case OperandShape::t_handed_out:
        case OperandShape::t_made:
            return expr.get_node_type() == NodeType::n_expr_match || expr.get_node_type() == NodeType::n_expr_null_coalesce
                || expr.get_node_type() == NodeType::n_expr_optional_chain;

        case OperandShape::t_constant:
        case OperandShape::t_variable:
        case OperandShape::t_static:
        case OperandShape::t_marker:
        case OperandShape::t_step:
        case OperandShape::t_element:
        case OperandShape::t_written_bracket:
        case OperandShape::t_view:
            return false;
    }

    return true;
}

AST::ExprNode *AST::step_into_place(ExprNode *expr)
{
    const OperandNode node = operand_node(*expr);

    switch (node.shape) {
        case OperandShape::t_step:
        case OperandShape::t_written_bracket:
            return node.inner;

        // a call is no step by itself, what it is lent is asked for as its arguments
        case OperandShape::t_element:
        case OperandShape::t_made:
        case OperandShape::t_bound:
            return expr->get_node_type() == NodeType::n_expr_index ? node.inner : nullptr;

        case OperandShape::t_constant:
        case OperandShape::t_variable:
        case OperandShape::t_static:
        case OperandShape::t_marker:
        case OperandShape::t_view:
        case OperandShape::t_branch:
        case OperandShape::t_handed_out:
            return nullptr;
    }

    return nullptr;
}

AST::BranchPlaces AST::branch_places(MatchExprNode &match, std::vector<ExprNode *> &indices)
{
    BranchPlaces found = BranchPlaces::t_named;

    for (MatchExprNode::Arm &arm : match.arms) {
        if (arm.value == nullptr || (arm.scope != nullptr && arm.scope->children.size() > arm.bindings.size())) {
            return BranchPlaces::t_other;
        }

        if (expression_never_returns(*arm.value)) {
            continue;
        }

        for (ExprNode *place = arm.value; place != nullptr;) {
            const OperandNode node = operand_node(*place);

            switch (node.shape) {
                case OperandShape::t_branch: {
                    auto &inner = static_cast<MatchExprNode &>(*place);

                    if (inner.subject == nullptr || branch_places(inner, indices) != BranchPlaces::t_named) {
                        return BranchPlaces::t_other;
                    }

                    // which of its arms it is has nobody read by then
                    indices.push_back(inner.subject->init_expr);
                    place = nullptr;
                    break;
                }

                case OperandShape::t_step:
                case OperandShape::t_element: {
                    const std::vector<ExprNode *> keys = keys_of(*place);
                    indices.insert(indices.end(), keys.begin(), keys.end());
                    place = node.inner;
                    break;
                }

                case OperandShape::t_variable:
                case OperandShape::t_static:
                case OperandShape::t_marker:
                    place = nullptr;
                    break;

                case OperandShape::t_handed_out:
                    found = BranchPlaces::t_handed_out;
                    place = nullptr;
                    break;

                case OperandShape::t_constant:
                case OperandShape::t_written_bracket:
                case OperandShape::t_view:
                case OperandShape::t_made:
                case OperandShape::t_bound:
                    return BranchPlaces::t_other;
            }
        }
    }

    return found;
}
