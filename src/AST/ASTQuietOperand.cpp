#include "AST/ASTQuietOperand.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTConformance.h"
#include "AST/ASTConstruction.h"
#include "AST/ASTCopy.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTReturnedPlace.h"
#include "AST/ASTRunningCode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ReleaseNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/VarDeclNode.h"

#include <algorithm>

namespace
{
    using namespace AST;

    // a type of the library whose copy, hash and comparison are the library's as well
    bool is_plain(const ValueType &type)
    {
        const ValueType value = value_type_of(type);

        if (value.is_primitive() || value.is_simd()) {
            return true;
        }

        if (value.is_pointer() || value.is_inline_array()) {
            return is_plain(value.is_pointer() ? value.pointee() : value.array_element());
        }

        if (!value.has_complex_type() || value.is_interface()) {
            return false;
        }

        const ComplexType &complex = *value.get_complex_type();
        return RunningCode::is_supplied_type(complex)
            && std::all_of(complex.instantiation_args.begin(), complex.instantiation_args.end(), is_plain);
    }

    // asks, stores or stops. what gives memory back, ends something or calls back is not here
    bool is_quiet_builtin(BuiltinKind kind)
    {
        switch (kind) {
            case BuiltinKind::t_size_of:
            case BuiltinKind::t_align_of:
            case BuiltinKind::t_is_trivially_copyable:
            case BuiltinKind::t_needs_destruction:
            case BuiltinKind::t_is_integer:
            case BuiltinKind::t_integer_min:
            case BuiltinKind::t_integer_max:
            case BuiltinKind::t_type_id:
            case BuiltinKind::t_erased_from:
            case BuiltinKind::t_erased_retain:
            case BuiltinKind::t_assume:
            case BuiltinKind::t_take:
            case BuiltinKind::t_init:
            case BuiltinKind::t_die:
            case BuiltinKind::t_assert:
            case BuiltinKind::t_source_here:
            case BuiltinKind::t_source_caller:
            case BuiltinKind::t_framework_available:
            case BuiltinKind::t_unwrap_abort:
            case BuiltinKind::t_ref_count:
            case BuiltinKind::t_weak_count:
            case BuiltinKind::t_dprint:
            case BuiltinKind::t_alloc_bytes:
            case BuiltinKind::t_enum_indirect_alloc:
            case BuiltinKind::t_live_allocations:
            case BuiltinKind::t_process_argc:
            case BuiltinKind::t_process_argv:
            case BuiltinKind::t_process_envp:
            case BuiltinKind::t_exit:
            case BuiltinKind::t_stdio_write_failed:
            case BuiltinKind::t_cold_die:
            case BuiltinKind::t_hash_seed:
            case BuiltinKind::t_atomic_load:
            case BuiltinKind::t_atomic_store:
            case BuiltinKind::t_atomic_add:
            case BuiltinKind::t_atomic_sub:
            case BuiltinKind::t_atomic_exchange:
            case BuiltinKind::t_atomic_compare_exchange:
            case BuiltinKind::t_atomic_fence:
            case BuiltinKind::t_simd_splat:
            case BuiltinKind::t_simd_load:
            case BuiltinKind::t_simd_store:
            case BuiltinKind::t_simd_select:
            case BuiltinKind::t_simd_bitmask:
            case BuiltinKind::t_simd_from_array:
            case BuiltinKind::t_simd_to_array:
            case BuiltinKind::t_abi_version:
            case BuiltinKind::t_abi_fingerprint:
            case BuiltinKind::t_abi_slot_count:
            case BuiltinKind::t_abi_symbol:
            case BuiltinKind::t_abi_slot_symbol:
            case BuiltinKind::t_embed_text:
            case BuiltinKind::t_embed_bytes:
            case BuiltinKind::t_attr_of:
            case BuiltinKind::t_law_same:
            case BuiltinKind::t_law_defined:
            case BuiltinKind::t_law_fits:
            case BuiltinKind::t_law_decreases:
            case BuiltinKind::t_law_invariant:
            case BuiltinKind::t_law_shows:
                return true;

            case BuiltinKind::t_erased_release:
            case BuiltinKind::t_realloc_bytes:
            case BuiltinKind::t_free_bytes:
            case BuiltinKind::t_enum_indirect_free:
            case BuiltinKind::t_crash_set_hook:
            case BuiltinKind::t_crash_take_hook:
            case BuiltinKind::t_crash_default_hook:
            case BuiltinKind::t_abi_bind_unchecked:
                return false;
        }

        return false;
    }

    // what a generated constructor and a case of an enum do beside putting their arguments away
    bool puts_away_alone(const FunctionCallExprNode &call)
    {
        if (call.decl->member_kind == MemberKind::t_static_method) {
            return true;
        }

        const ValueType made = call.result_type();

        if (!made.has_complex_type() || find_init(made.get_complex_type()) != nullptr) {
            return false;
        }

        // a field that is no parameter has a default, worked out in the body
        return RunningCode::is_supplied(*call.decl) || call.decl->args.size() >= made.get_complex_type()->property_count();
    }

    bool is_quiet_call(const FunctionCallExprNode &call)
    {
        const FunctionDeclNode *decl = call.decl;

        if (decl == nullptr) {
            return false;
        }

        if (const std::optional<BuiltinKind> builtin = builtin_kind_of(decl)) {
            return is_quiet_builtin(*builtin);
        }

        if (decl->intrinsic.has_value()) {
            return true;
        }

        if (decl->is_implicitly_generated
            && (decl->member_kind == MemberKind::t_static_method || decl->member_kind == MemberKind::t_constructor)) {
            return puts_away_alone(call);
        }

        if (!RunningCode::is_supplied(*decl)) {
            return false;
        }

        // the container it answers an element of may hold anything
        const bool is_element = answers_an_element_alone(*decl);

        for (size_t i = is_element ? 1 : 0; i < decl->args.size(); i++) {
            if (decl->args[i] == nullptr || !decl->args[i]->has_type()) {
                return false;
            }

            const ValueType type = decl->args[i]->type();

            if (!is_plain(type) || (type.is_pointer() && !type.pointee().is_const())) {
                return false;
            }
        }

        return is_element || std::all_of(decl->instantiation_args.begin(), decl->instantiation_args.end(), is_plain);
    }

    struct RunFinder : public RecursiveVisitor
    {
        explicit RunFinder(const CoreTypes &core) : core(core) {};

        const CoreTypes &core;
        bool found = false;
        bool is_in_a_static = false;

        void look(Node *node)
        {
            if (node == nullptr || found) {
                return;
            }

            found = !is_quiet(*node);

            if (!found) {
                node->accept(*this);
            }
        }

        // of the node alone, the edges below it are asked for themselves
        bool is_quiet(Node &node)
        {
            switch (node.get_node_type()) {
                case NodeType::n_void:
                case NodeType::n_null:
                case NodeType::n_scope:
                case NodeType::n_operator:
                case NodeType::n_literal:
                case NodeType::n_literal_float:
                case NodeType::n_literal_int:
                case NodeType::n_literal_bool:
                case NodeType::n_literal_string:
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
                case NodeType::n_expr_void:
                case NodeType::n_expr_class_alloc:
                case NodeType::n_expr_retain:
                case NodeType::n_expr_strong:
                case NodeType::n_expr_null_coalesce:
                case NodeType::n_expr_optional_chain:
                case NodeType::n_expr_chain_base:
                case NodeType::n_expr_closure:
                case NodeType::n_expr_function_ref:
                case NodeType::n_expr_instanceof:
                case NodeType::n_expr_temp_bind:
                case NodeType::n_expr_match:
                case NodeType::n_expr_generic_value:
                case NodeType::n_expr_const:
                case NodeType::n_expr_constant_data:
                case NodeType::n_if_statement:
                case NodeType::n_member_access:
                    return true;

                case NodeType::n_expr_call:
                    return is_quiet_call(static_cast<const FunctionCallExprNode &>(node));

                // one in an arm, or a temporary, which ends before the whole is there
                case NodeType::n_vardecl: {
                    const auto &decl = static_cast<const VarDeclNode &>(node);
                    return decl.has_type() && !end_may_run_written_code(decl.type(), core);
                }

                // the first read of one runs its initializer
                case NodeType::n_expr_static_property:
                    return starts_quiet(static_cast<const StaticPropertyExprNode &>(node));

                case NodeType::n_release:
                case NodeType::n_assign:
                case NodeType::n_const_decl:
                case NodeType::n_string_interpolation:
                case NodeType::n_expr_array_literal:
                case NodeType::n_expr_map_literal:
                case NodeType::n_expr_indirect_call:
                case NodeType::n_expr_const_ref:
                case NodeType::n_func_decl:
                case NodeType::n_func_return:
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
                    return false;
            }

            return false;
        }

        bool starts_quiet(const StaticPropertyExprNode &read)
        {
            ExprNode *init = read.decl != nullptr ? read.decl->init_expr : nullptr;

            // one whose initializer reads a static may come back here
            if (init == nullptr || is_in_a_static) {
                return false;
            }

            RunFinder finder(core);
            finder.is_in_a_static = true;
            finder.rewrite_value_edge(init);
            return !finder.found;
        }

        // any place may be copied where a value is wanted
        ExprNode *rewrite_value_edge(ExprNode *expr) override
        {
            if (expr != nullptr && read_reaches_storage(*expr)) {
                found = found || copy_may_run_written_code(value_result_type(*expr));
            }

            return rewrite_place_edge(expr);
        }

        // and what is made below the top may end before the whole is there
        ExprNode *rewrite_place_edge(ExprNode *expr) override
        {
            if (expr != nullptr && !read_reaches_storage(*expr)) {
                found = found || end_may_run_written_code(expr->result_type(), core);
            }

            look(expr);
            return expr;
        }

        void statement_edge(Node *node) override { look(node); }

        // a variable is named here and declared elsewhere
        void visitVarRef(VarRefNode &) override {}
    };
}

bool AST::answers_an_element_alone(const AST::FunctionDeclNode &decl)
{
    return RunningCode::is_supplied(decl) && (hands_out_element(decl) || decl.func_name() == index_operator_name());
}

bool AST::may_run_code(AST::ExprNode &expr, bool is_copied, const AST::CoreTypes &core)
{
    RunFinder finder(core);
    finder.look(&expr);

    return finder.found
        || (is_copied && read_reaches_storage(expr) && copy_may_run_written_code(value_result_type(expr)));
}
