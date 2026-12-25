#include "AST/ASTLawTerm.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTLaw.h"
#include "AST/ASTCoreTypes.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRunningCode.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/TemporaryBindExprNode.h"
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

    // words nothing is owed for at the end of a scope. any other kind is asked for its type
    bool ends_without_code(const AST::ValueType &type)
    {
        switch (type.get_kind()) {
            case AST::ValueTypeKind::t_primitive:
            case AST::ValueTypeKind::t_pointer:
            case AST::ValueTypeKind::t_c_function:
            case AST::ValueTypeKind::t_simd:
                return true;

            default:
                return false;
        }
    }

    // a value made where it stands, a call's answer, and not one read from storage
    bool makes_its_value(AST::ExprNode *expr)
    {
        expr = AST::strip_implicit_casts(expr);

        while (expr != nullptr && expr->get_node_type() == AST::NodeType::n_expr_temp_bind) {
            expr = AST::strip_implicit_casts(static_cast<AST::TemporaryBindExprNode *>(expr)->body);
        }

        return expr != nullptr && expr->get_node_type() == AST::NodeType::n_expr_call && !expr->result_type().is_pointer();
    }
};

Proof::term_id_t AST::LawTranslator::resume(
    const AST::LawTranslator::Continuation *rest,
    const AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    if (rest == nullptr) {
        // a function that answers nothing ends where its statements do, and hands back what it wrote
        if (!_frames.empty() && _frames.back().loop == nullptr && _frames.back().decl->get_return_type().is_void()
            && _frames.back().seats == nullptr) {
            return give_back(_frames.back().out.has_value() ? Proof::k_no_term : _store->boolean(true), env, at);
        }

        refuse("a path that ends without returning a value", at);
    }

    if (rest->finish != nullptr) {
        Bindings state = env;
        return (*rest->finish)(state);
    }

    return sequence(*rest->list, rest->index, rest->next, env);
}

void AST::LawTranslator::refuse_stale_borrows(const AST::FunctionDeclNode &decl)
{
    if (const std::optional<BorrowConflict> conflict = _borrows.live_borrows(BorrowReader::t_law).conflict_in(decl)) {
        refuse(conflict->what, conflict->at);
    }

    // the program is as it was written, and which of two readings it has is what nobody knows
    if (const auto doubt = _doubts->find(&decl); doubt != _doubts->end()) {
        refuse(fmt::format("'{}', which works out an address ahead of code that may move what it names", decl.namespaced_func_name()), doubt->second);
    }
}

Proof::term_id_t AST::LawTranslator::sequence(
    const AST::NodeReferenceList &list,
    size_t index,
    const AST::LawTranslator::Continuation *rest,
    AST::LawTranslator::Bindings env
)
{
    const Node *last = nullptr;

    // the bindings before a statement that binds: a value it bound runs whether or not the rest reads it
    std::optional<Bindings> before;

    // what the statement before worked out for its effect alone
    term_id_t ran = Proof::k_no_term;

    const auto evaluated = [&]() {
        std::vector<term_id_t> values = changed_bindings(*before, env);

        if (ran != Proof::k_no_term) {
            values.push_back(ran);
        }

        return values;
    };

    for (; index < list.size(); index++) {
        if (before.has_value()) {
            const std::vector<term_id_t> changed = evaluated();
            before.reset();
            return owing_values(changed, [&]() { return sequence(list, index, rest, env); });
        }

        if (!list[index].has()) {
            continue;
        }

        Node *node = list[index].node();
        last = node;

        if (const NodeType kind = node->get_node_type(); kind == NodeType::n_vardecl || kind == NodeType::n_assign
            || kind == NodeType::n_expr_call) {
            before = env;
        }

        // only the calls the statement arm reads keep a loop's leading invariants open
        if (!_frames.empty() && _frames.back().loop != nullptr && node->get_node_type() != NodeType::n_expr_call
            && node->get_node_type() != NodeType::n_release) {
            _frames.back().loop->leading = false;
        }

        switch (node->get_node_type()) {
            case NodeType::n_func_return: {
                auto &returned = static_cast<ReturnNode &>(*node);

                if (returned.expr == nullptr) {
                    if (!_frames.empty() && _frames.back().decl->get_return_type().is_void() && _frames.back().seats == nullptr) {
                        return give_back(_frames.back().out.has_value() ? Proof::k_no_term : _store->boolean(true), env, node);
                    }

                    refuse("a return with no value", node);
                }

                // a law's claim, where every premise holds
                if (_frames.empty() && _law_premises != nullptr) {
                    _premises_in_force = _law_premises->size();
                }

                FunctionCallExprNode *changes = effect_call(returned.expr);
                const term_id_t result = changes != nullptr ? effect(*changes, env) : value(returned.expr, env);

                // `return f(..)` of one that answers nothing hands on what was written, as a bare `return` does
                if (!_frames.empty() && _frames.back().decl->get_return_type().is_void() && _frames.back().out.has_value()) {
                    return give_back(Proof::k_no_term, env, node);
                }

                return _frames.empty() ? result : give_back(arrive(result, _frames.back().decl->get_return_type(), node), env, node);
            }

            case NodeType::n_vardecl: {
                auto &local = static_cast<VarDeclNode &>(*node);

                // a law's premise, read where the ones before it hold
                if (local.law_premise && _frames.empty() && _law_premises != nullptr) {
                    _premises_in_force = _law_premises->size();
                    const term_id_t premise = value(local.init_expr, env);
                    _law_premises->push_back(premise);
                    env[&local] = premise;
                    before.reset();
                    continue;
                }

                // a struct is zero-filled, and what nobody assigned ends like any value: a type a law
                // cannot read may run code there
                if (local.init_expr == nullptr) {
                    if (local.type().is_struct()) {
                        env[&local] = zero_of(sort_of(local.type(), node), node);
                    }
                    else if (!ends_without_code(local.type())) {
                        static_cast<void>(sort_of(local.type(), node));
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

                if (branch.ends_if_made) {
                    continue;
                }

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

            // over a `T?`: the else arm where it is absent, and the rest with the payload bound where not.
            // over a type answering the protocol (a `result`, a `status`): the calls the lowering planted,
            // `has_value()` as the test, the binding's own `unwrap()` and the else arm's reason as written
            case NodeType::n_guard: {
                auto &guard = static_cast<GuardNode &>(*node);
                ExprNode *tested = guard.tested();
                const bool protocol = guard.presence_test != nullptr;

                if (guard.else_scope == nullptr || (!protocol && (tested == nullptr || guard.failure != nullptr
                    || !AST::value_type_of(tested->result_type()).is_wrapped_optional()))) {
                    refuse("a guard over something other than a value that may be absent", node);
                }

                const Continuation after { &list, index + 1, rest };
                const term_id_t subject = protocol ? Proof::k_no_term : value(tested, env);
                const term_id_t present = protocol
                    ? value(guard.presence_test, env)
                    : _store->match(subject, { _store->false_term(), _store->true_term() }, Sort::boolean());

                _path.push_back(_store->negate(present));
                const term_id_t absent = sequence(guard.else_scope->children, 0, &after, env);
                _path.back() = present;

                Bindings bound = env;

                if (guard.decl != nullptr) {
                    bound[guard.decl] = protocol
                        ? value(guard.decl->init_expr, bound)
                        : arrive(_store->proj(subject, 1, 0), guard.decl->type(), node);
                }

                // the binding's unwrap() runs whether or not the rest reads it
                const term_id_t held = owing_values(changed_bindings(env, bound), [&]() { return resume(&after, bound, node); });
                _path.pop_back();

                return _store->ite(present, held, absent);
            }

            case NodeType::n_expr_call: {
                auto &call = static_cast<FunctionCallExprNode &>(*node);
                const FunctionDeclNode *callee = call.decl;

                if (RunningCode::is_planted_teardown(callee)) {
                    continue;
                }

                const std::optional<BuiltinKind> builtin = builtin_kind_of(callee);

                if (builtin == BuiltinKind::t_assert || builtin == BuiltinKind::t_law_invariant || builtin == BuiltinKind::t_law_assert) {
                    return assertion(call, list, index, rest, env);
                }

                // what a loop's induction is on, where it is the first thing the loop does
                if (builtin == BuiltinKind::t_law_decreases) {
                    Loop *loop = _frames.empty() ? nullptr : _frames.back().loop;

                    if (loop == nullptr || !loop->leading || call.arguments.empty()) {
                        refuse("a measure that is not at the top of a loop", node);
                    }

                    const size_t made = _frames.back().made.size();

                    loop->measures = { left_out(call, env) };

                    // no program works a measure out, so it owes no answer
                    _frames.back().made.resize(made);
                    continue;
                }

                if (!_frames.empty() && _frames.back().loop != nullptr) {
                    _frames.back().loop->leading = false;
                }

                if (constant_fill(call, env)) {
                    continue;
                }

                // an `init`, whatever it does to the value it is run on: with nothing written it may still stop
                if (callee != nullptr && callee->is_init()) {
                    ran = value(&call, env);
                    continue;
                }

                // a call that writes through an argument, for that alone
                if (callee != nullptr && _models.operation_of(callee) == ModelOperation::t_none && !_borrows.written_params(*callee).empty()) {
                    ran = value(&call, env);
                    continue;
                }

                if (callee != nullptr && _models.operation_of(callee) == ModelOperation::t_reserve) {
                    return reserve(call, list, index, rest, env);
                }

                // a container changed in place is the local holding it, holding the changed value
                if (FunctionCallExprNode *changes = effect_call(static_cast<ExprNode *>(node))) {
                    ran = effect(*changes, env);
                    continue;
                }

                if (callee != nullptr) {
                    refuse_unread(*callee, node);
                }

                // a path that stops the program is one the law has to show is never taken
                if (builtin.has_value() && builtin_never_returns(builtin.value()) && !_frames.empty()) {
                    return stop(call, env, _frames.back().result);
                }

                refuse("a call whose result is not used, which can only be there for an effect", node);
            }

            // a statement over temporaries: each bound, then the statement it was made for, read as one
            case NodeType::n_expr_temp_bind: {
                auto &bind = static_cast<TemporaryBindExprNode &>(*node);

                if (bind.body == nullptr || !bind.statements.empty()) {
                    refuse("a statement over temporaries that is not one call", node);
                }

                // the temporaries end with the statement, which the rest is read after
                const Continuation after { &list, index + 1, rest };
                const std::function<term_id_t(Bindings &)> ended = [&](Bindings &now) {
                    for (const VarDeclNode *temporary : bind.temporaries) {
                        now.erase(temporary);
                    }

                    return resume(&after, now, node);
                };

                const NodeReferenceList body { AST::make_ref(bind.body) };
                const Continuation end { nullptr, 0, nullptr, &ended };
                return with_temporaries(bind, env, [&]() { return sequence(body, 0, &end, env); });
            }

            case NodeType::n_release:
                continue;

            case NodeType::n_assign: {
                auto &assignment = static_cast<AssignNode &>(*node);
                FunctionCallExprNode *changes = effect_call(assignment.value_expr);
                const term_id_t arriving = changes != nullptr ? effect(*changes, env) : value(assignment.value_expr, env);

                // a static's initializer answers the value it seats
                if (const StaticPropertyExprNode *seats = _frames.empty() ? nullptr : _frames.back().seats;
                    seats != nullptr && _frames.back().loop == nullptr
                    && assignment.target->get_node_type() == NodeType::n_expr_static_property) {
                    const auto &target = static_cast<const StaticPropertyExprNode &>(*assignment.target);

                    if (target.decl == seats->decl && target.owner == seats->owner) {
                        return arrive(arriving, seats->result_type(), node);
                    }
                }

                // a borrow pointed somewhere else names other storage from here on
                if (const ExprNode *target = AST::strip_implicit_casts(assignment.target);
                    target->get_node_type() == NodeType::n_varref && target->result_type().is_pointer()) {
                    refuse("a borrow pointed at other storage", node);
                }

                const Bindings before_target = env;
                Place target = resolve(assignment.target, env, node);

                // a large value read from a place is copied only once the target is worked out
                if (_store->at(arriving).sort.is_data() && !makes_its_value(assignment.value_expr)
                    && !changed_bindings(before_target, env).empty()) {
                    refuse("a value assigned where working out the target changes something", node);
                }

                write(target, arriving, env, node);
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

    if (before.has_value()) {
        return owing_values(evaluated(), [&]() { return resume(rest, env, last); });
    }

    return resume(rest, env, last);
}
