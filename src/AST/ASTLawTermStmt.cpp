#include "AST/ASTLawTerm.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawModel.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"

#include <fmt/core.h>

#include <algorithm>

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Sort Sort;
    typedef Proof::term_id_t term_id_t;
};

Proof::term_id_t AST::LawTranslator::resume(
    const AST::LawTranslator::Continuation *rest,
    const AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    if (rest == nullptr) {
        // a function that answers nothing ends where its statements do, and hands back what it wrote
        if (!_frames.empty() && _frames.back().loop == nullptr && _frames.back().out.has_value()
            && _frames.back().decl->get_return_type().is_void()) {
            return give_back(Proof::k_no_term, env, at);
        }

        refuse("a path that ends without returning a value", at);
    }

    if (rest->finish != nullptr) {
        Bindings state = env;
        return (*rest->finish)(state);
    }

    return sequence(*rest->list, rest->index, rest->next, env);
}

void AST::LawTranslator::assign(
    AST::ExprNode *target,
    Proof::term_id_t arriving,
    AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    switch (target->get_node_type()) {
        case NodeType::n_varref: {
            auto &read = static_cast<VarRefNode &>(*target);

            if (read.is_var()) {
                const VarDeclNode &decl = read.get_var().decl();
                const Frame *frame = _frames.empty() ? nullptr : &_frames.back();

                // a borrow is written through, which a value can say only of a parameter handed back
                const bool through = frame != nullptr
                    && std::find(frame->written.begin(), frame->written.end(), &decl) != frame->written.end();

                if (env.find(&decl) != env.end() && (!decl.type().is_pointer() || through)) {
                    if (frame != nullptr && frame->loop != nullptr
                        && std::find(frame->loop->reads.begin(), frame->loop->reads.end(), &decl) != frame->loop->reads.end()) {
                        refuse(fmt::format("a write to '{}' that its loop does not hand on", decl.name_full()), at);
                    }

                    env[&decl] = arrive(arriving, decl.type(), at);
                    return;
                }
            }

            break;
        }

        // through a borrow: the value it names, replaced
        case NodeType::n_expr_deref:
            assign(static_cast<DerefExprNode &>(*target).operand, arriving, env, at);
            return;

        // a field of a value is the value rebuilt with that one field replaced
        case NodeType::n_member_access: {
            auto &access = static_cast<MemberAccessNode &>(*target);
            const NodeReference &base = access.get_base_node();

            if (!base.is_expression_node()) {
                break;
            }

            auto *base_expr = static_cast<ExprNode *>(base.node());
            const ValueType base_type = AST::value_type_of(base_expr->result_type());

            if (!base_type.is_struct()) {
                break;
            }

            if (_models.model_of(base_type.get_complex_type()) != ContainerModel::t_none) {
                refuse(fmt::format("a field of '{}', which a law reads only through its operations", base_type.get_type_desciption()), at);
            }

            const auto *property = base_type.get_complex_type()->find_property(access.get_member_name().value());
            const term_id_t whole = value(base_expr, env);
            const Sort sort = _store->at(whole).sort;

            if (property == nullptr || !sort.is_data()) {
                break;
            }

            const size_t fields = _store->datatype(sort.datatype).constructors.front().fields.size();
            std::vector<term_id_t> rebuilt;

            // a value already built from its fields keeps them, rather than one projection deeper per write
            const Proof::Term built = _store->at(whole);
            const bool direct = built.kind == Proof::TermKind::t_ctor && built.args.size() == fields;

            for (size_t i = 0; i < fields; i++) {
                rebuilt.push_back(i == property->index
                    ? arrive(arriving, base_type.get_complex_type()->get_property_type(i), at)
                    : direct ? built.args[i] : _store->proj(whole, 0, static_cast<uint32_t>(i)));
            }

            assign(base_expr, _store->ctor(sort.datatype, 0, std::move(rebuilt)), env, at);
            return;
        }

        case NodeType::n_expr_index: {
            auto &index = static_cast<IndexExprNode &>(*target);

            if (index.element_call != nullptr && _models.operation_of(index.element_call->decl) == ModelOperation::t_get) {
                assign_element(*index.element_call, arriving, env, at);
                return;
            }

            break;
        }

        default:
            break;
    }

    refuse("an assignment to something other than a local value, one of its fields or one of its elements", at);
}

Proof::term_id_t AST::LawTranslator::sequence(
    const AST::NodeReferenceList &list,
    size_t index,
    const AST::LawTranslator::Continuation *rest,
    AST::LawTranslator::Bindings env
)
{
    const Node *last = nullptr;

    for (; index < list.size(); index++) {
        if (!list[index].has()) {
            continue;
        }

        Node *node = list[index].node();
        last = node;

        // only the calls the statement arm reads keep a loop's leading invariants open
        if (!_frames.empty() && _frames.back().loop != nullptr && node->get_node_type() != NodeType::n_expr_call
            && node->get_node_type() != NodeType::n_release) {
            _frames.back().loop->leading = false;
        }

        switch (node->get_node_type()) {
            case NodeType::n_func_return: {
                auto &returned = static_cast<ReturnNode &>(*node);

                if (returned.expr == nullptr) {
                    if (!_frames.empty() && _frames.back().out.has_value() && _frames.back().decl->get_return_type().is_void()) {
                        return give_back(Proof::k_no_term, env, node);
                    }

                    refuse("a return with no value", node);
                }

                FunctionCallExprNode *changes = effect_call(returned.expr);
                const term_id_t result = changes != nullptr ? effect(*changes, env) : value(returned.expr, env);

                return _frames.empty() ? result : give_back(arrive(result, _frames.back().decl->get_return_type(), node), env, node);
            }

            case NodeType::n_vardecl: {
                auto &local = static_cast<VarDeclNode &>(*node);

                // a struct is zero-filled, a scalar holds nothing a read could use
                if (local.init_expr == nullptr) {
                    if (local.type().is_struct()) {
                        env[&local] = zero_of(sort_of(local.type(), node), node);
                    }

                    continue;
                }

                FunctionCallExprNode *changes = effect_call(local.init_expr);
                const term_id_t initial = changes != nullptr ? effect(*changes, env) : value(local.init_expr, env);
                env[&local] = arrive(initial, local.type(), node);
                continue;
            }

            case NodeType::n_if_statement: {
                auto &branch = static_cast<IfStatementNode &>(*node);
                const Continuation after { &list, index + 1, rest };
                const term_id_t condition = value(branch.condition, env);

                _path.push_back(condition);
                const term_id_t then_term = sequence(branch.if_scope->children, 0, &after, env);
                _path.back() = _store->negate(condition);
                const term_id_t else_term = branch.else_scope != nullptr
                    ? sequence(branch.else_scope->children, 0, &after, env)
                    : resume(&after, env, node);
                _path.pop_back();

                return _store->ite(condition, then_term, else_term);
            }

            case NodeType::n_scope: {
                const Continuation after { &list, index + 1, rest };
                return sequence(static_cast<ScopeNode &>(*node).children, 0, &after, env);
            }

            // over a `T?`: the else arm where it is absent, and the rest with the payload bound where not
            case NodeType::n_guard: {
                auto &guard = static_cast<GuardNode &>(*node);
                ExprNode *tested = guard.tested();

                if (guard.presence_test != nullptr || guard.failure != nullptr || tested == nullptr
                    || !AST::value_type_of(tested->result_type()).is_wrapped_optional() || guard.else_scope == nullptr) {
                    refuse("a guard over something other than a value that may be absent", node);
                }

                const Continuation after { &list, index + 1, rest };
                const term_id_t subject = value(tested, env);
                const term_id_t present = _store->match(subject, { _store->false_term(), _store->true_term() }, Sort::boolean());

                _path.push_back(_store->negate(present));
                const term_id_t absent = sequence(guard.else_scope->children, 0, &after, env);
                _path.back() = present;

                Bindings bound = env;

                if (guard.decl != nullptr) {
                    bound[guard.decl] = arrive(_store->proj(subject, 1, 0), guard.decl->type(), node);
                }

                const term_id_t held = resume(&after, bound, node);
                _path.pop_back();

                return _store->ite(present, held, absent);
            }

            case NodeType::n_expr_call: {
                auto &call = static_cast<FunctionCallExprNode &>(*node);
                const FunctionDeclNode *callee = call.decl;

                if (is_planted_teardown(callee)) {
                    continue;
                }

                const std::optional<BuiltinKind> builtin = builtin_kind_of(callee);

                if (builtin == BuiltinKind::t_assert || builtin == BuiltinKind::t_law_invariant) {
                    return assertion(call, list, index, rest, env);
                }

                // what a loop's induction is on, where it is the first thing the loop does
                if (builtin == BuiltinKind::t_law_decreases) {
                    Loop *loop = _frames.empty() ? nullptr : _frames.back().loop;

                    if (loop == nullptr || !loop->leading || call.arguments.empty()) {
                        refuse("a measure that is not at the top of a loop", node);
                    }

                    loop->measures = { value(call.arguments[0], env) };
                    continue;
                }

                if (!_frames.empty() && _frames.back().loop != nullptr) {
                    _frames.back().loop->leading = false;
                }

                // a call that writes through an argument, for that alone
                if (callee != nullptr && _models.operation_of(callee) == ModelOperation::t_none && !written_params(*callee).empty()) {
                    value(&call, env);
                    continue;
                }

                if (callee != nullptr && _models.operation_of(callee) == ModelOperation::t_reserve) {
                    return reserve(call, list, index, rest, env);
                }

                // a container changed in place is the local holding it, holding the changed value
                if (FunctionCallExprNode *changes = effect_call(static_cast<ExprNode *>(node))) {
                    effect(*changes, env);
                    continue;
                }

                if (callee != nullptr) {
                    refuse_unread(*callee, node);
                }

                // a path that stops the program is one the law has to show is never taken
                if (builtin.has_value() && builtin_never_returns(builtin.value()) && !_frames.empty()) {
                    require(_store->false_term(), node, "a call that stops the program");
                    return unreachable(_frames.back().result);
                }

                refuse("a call whose result is not used, which can only be there for an effect", node);
            }

            case NodeType::n_release:
                continue;

            case NodeType::n_assign: {
                auto &assignment = static_cast<AssignNode &>(*node);
                FunctionCallExprNode *changes = effect_call(assignment.value_expr);
                const term_id_t arriving = changes != nullptr ? effect(*changes, env) : value(assignment.value_expr, env);
                assign(assignment.target, arriving, env, node);
                continue;
            }

            case NodeType::n_while_statement:
            case NodeType::n_for_statement:
                return loop(*node, list, index, rest, env);

            case NodeType::n_loop_control:
                return leave(*node, env);

            case NodeType::n_foreach:
                refuse("a loop", node);

            case NodeType::n_void:
            case NodeType::n_null:
            case NodeType::n_operator:
            case NodeType::n_literal:
            case NodeType::n_literal_float:
            case NodeType::n_literal_int:
            case NodeType::n_literal_bool:
            case NodeType::n_literal_string:
            case NodeType::n_string_interpolation:
            case NodeType::n_expr_static_property:
            case NodeType::n_const_decl:
            case NodeType::n_var:
            case NodeType::n_varref:
            case NodeType::n_type:
            case NodeType::n_type_cast:
            case NodeType::n_expr_binary:
            case NodeType::n_expr_unary:
            case NodeType::n_expr_addrof:
            case NodeType::n_expr_deref:
            case NodeType::n_expr_peel:
            case NodeType::n_expr_move:
            case NodeType::n_expr_index:
            case NodeType::n_expr_array_literal:
            case NodeType::n_expr_map_literal:
            case NodeType::n_expr_void:
            case NodeType::n_expr_class_alloc:
            case NodeType::n_expr_retain:
            case NodeType::n_expr_strong:
            case NodeType::n_expr_null_coalesce:
            case NodeType::n_expr_optional_chain:
            case NodeType::n_expr_chain_base:
            case NodeType::n_expr_closure:
            case NodeType::n_expr_indirect_call:
            case NodeType::n_expr_function_ref:
            case NodeType::n_expr_instanceof:
            case NodeType::n_expr_temp_bind:
            case NodeType::n_expr_match:
            case NodeType::n_expr_const_ref:
            case NodeType::n_expr_generic_value:
            case NodeType::n_expr_const:
            case NodeType::n_expr_constant_data:
            case NodeType::n_func_decl:
            case NodeType::n_const_if:
            case NodeType::n_namespace_decl:
            case NodeType::n_use_decl:
            case NodeType::n_type_alias:
            case NodeType::n_namespace:
            case NodeType::n_attribute:
            case NodeType::n_type_decl:
            case NodeType::n_member_access:
                refuse("a statement that is not a declaration, a branch or a return", node);
        }
    }

    return resume(rest, env, last);
}
