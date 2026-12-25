#include "AST/ASTOperatorOwnership.h"

#include "AST/ASTFunctionRegistry.h"
#include "AST/ASTInstantiation.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTReach.h"
#include "AST/ASTTypeUnify.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/VarDeclNode.h"

#include <algorithm>
#include <vector>

namespace AST
{
    namespace
    {
        // an operand without how it is lent
        ValueType bare(const ValueType &type)
        {
            return ValueType::make_mutable(borrow_target_of(type));
        }

        const Module *home_of(const ValueType &operand)
        {
            const ValueType type = bare(operand);

            return type.has_complex_type() ? module_of(type.get_complex_type()) : nullptr;
        }

        bool has_typed_operands(const FunctionDeclNode &decl)
        {
            return std::ranges::all_of(decl.args, [](const VarDeclNode *arg) {
                return arg != nullptr && arg->has_type();
            });
        }

        bool takes_every_operand(const FunctionDeclNode &own, const FunctionDeclNode &decl, TypeRegistry &types)
        {
            TypeSubstitution bindings;

            // a declared type first: it says what a bare `K` beside it is. whether each fits is asked below
            for (const bool declared : { true, false }) {
                for (size_t i = 0; i < own.args.size(); i++) {
                    const ValueType wanted = bare(own.args[i]->type());

                    if (wanted.has_complex_type() == declared) {
                        unify_type(wanted, bare(decl.args[i]->type()), bindings, false);
                    }
                }
            }

            for (size_t i = 0; i < own.args.size(); i++) {
                const ValueType wanted = bare(substitute_type(bare(own.args[i]->type()), bindings, types));
                const ValueType given = bare(decl.args[i]->type());

                if (!(wanted == given) && !same_numeric_family(wanted, given)) {
                    return false;
                }
            }

            std::vector<ValueType> arguments;

            for (const TypeParamDecl *param : own.type_parameters) {
                const ValueType *bound = bindings.lookup(param);
                arguments.push_back(bound != nullptr ? *bound : ValueType::make_unknown());
            }

            return !first_constraint_violation(own.type_parameters, arguments, types, own.where_clauses).violation.has_value();
        }
    }

    bool is_a_types_own_operator(const FunctionDeclNode &decl)
    {
        const Module *module = decl.declared_in.module;

        return decl.is_operator() && module != nullptr && std::ranges::any_of(decl.args, [&](const VarDeclNode *arg) {
            return arg != nullptr && arg->has_type() && home_of(arg->type()) == module;
        });
    }

    const FunctionDeclNode *operator_taken_over_by(
        const FunctionDeclNode &decl,
        const FunctionRegistry &functions,
        TypeRegistry &types
    )
    {
        const Module *module = decl.declared_in.module;

        // an instance is its template's question, and a requirement is answered rather than chosen
        if (!decl.is_operator() || decl.template_ref != nullptr || decl.is_interface_requirement() || module == nullptr
            || decl.ast_namespace == nullptr || !has_typed_operands(decl)) {
            return nullptr;
        }

        for (const VarDeclNode *operand : decl.args) {
            const Module *home = home_of(operand->type());

            if (home == nullptr || home == module) {
                continue;
            }

            for (const FunctionDeclNode *own : functions.overloads(decl.func_name(), *decl.ast_namespace, Reach::everything())) {
                if (own == nullptr || own->declared_in.module != home || own->args.size() != decl.args.size()
                    || !has_typed_operands(*own) || !is_a_types_own_operator(*own)) {
                    continue;
                }

                if (takes_every_operand(*own, decl, types)) {
                    return own;
                }
            }
        }

        return nullptr;
    }

    bool calls_a_types_own_operator(const FunctionCallExprNode &call)
    {
        if (call.decl == nullptr || !is_a_types_own_operator(*call.decl->template_or_self())
            || call.arguments.size() != call.decl->args.size()) {
            return false;
        }

        for (size_t i = 0; i < call.arguments.size(); i++) {
            const ExprNode *given = strip_implicit_casts(call.arguments[i]);

            if (given == nullptr) {
                return false;
            }

            if (given->get_node_type() == NodeType::n_expr_call
                && static_cast<const FunctionCallExprNode *>(given)->is_conversion) {
                return false;
            }

            const ValueType type = bare(given->result_type());
            const ValueType wanted = bare(call.decl->parameter_type(i));

            if (!(type == wanted) && !same_numeric_family(type, wanted)) {
                return false;
            }
        }

        return true;
    }
};
