#include "AST/ASTInvariantBorrow.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTHeldAddress.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRunWalk.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MemberAccessNode.h"

#include <fmt/core.h>

#include <unordered_set>

namespace
{
    // a field read whole that leaves its borrows to be read somewhere no field names them. a struct of
    // the program's own is not one: what it holds is a field again, wherever the value goes
    bool borrows(const AST::ValueType &type, const AST::ContainerModels &models)
    {
        const bool plain = type.is_struct() && type.get_complex_type() != nullptr
            && !type.is_wrapped_optional()
            && models.model_of(type.get_complex_type()) == AST::ContainerModel::t_none;

        if (plain) {
            return false;
        }

        return AST::holds_any_address(type, AST::k_reads_invariant_borrow, &models);
    }

    // the field an expression reads, under what leaves the value alone. null past a `T&` field, whose
    // pointee is the owner's
    AST::MemberAccessNode *field_under(AST::ExprNode *expr)
    {
        bool read_through = false;

        while (expr != nullptr) {
            expr = AST::strip_implicit_casts(expr);

            switch (expr->get_node_type()) {
                case AST::NodeType::n_expr_deref:
                    read_through = true;
                    expr = static_cast<AST::DerefExprNode *>(expr)->operand;
                    continue;

                case AST::NodeType::n_expr_addrof:
                    expr = static_cast<AST::AddrOfExprNode *>(expr)->operand;
                    continue;

                case AST::NodeType::n_member_access:
                    return read_through && expr->result_type().is_pointer() ? nullptr : static_cast<AST::MemberAccessNode *>(expr);

                default:
                    return nullptr;
            }
        }

        return nullptr;
    }

    class BorrowWalk : public AST::RunWalk
    {
    public:
        explicit BorrowWalk(const AST::ContainerModels &models) : _models(models) {};

        std::optional<AST::InvariantBorrow> found;

        void walk(AST::FunctionDeclNode &decl)
        {
            if (decl.body != nullptr && _walked.insert(&decl).second) {
                decl.body->accept(*this);
            }
        }

        void visitMemberAccess(AST::MemberAccessNode &node) override
        {
            const AST::ValueType owner = node.base_target_type();

            if (owner.is_struct() && _models.is_length_field(owner.get_complex_type(), node.get_member_name().value())) {
                spare(node.base_expr(), false);
            }

            if (!_spared.contains(&node) && borrows(node.result_type(), _models)) {
                report(fmt::format("'{}'", node.get_member_name().value()), node.result_type(), node);
            }

            AST::RecursiveVisitor::visitMemberAccess(node);
        }

        void visitBinaryExpr(AST::BinaryExprNode &node) override
        {
            // present or absent is the field's own word
            if (is_null(node.lhs)) {
                spare(node.rhs, true);
            }

            if (is_null(node.rhs)) {
                spare(node.lhs, true);
            }

            AST::RecursiveVisitor::visitBinaryExpr(node);
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            const AST::ModelOperation operation = _models.operation_of(node.decl);

            if (operation == AST::ModelOperation::t_count || operation == AST::ModelOperation::t_empty) {
                spare(node.arguments.empty() ? nullptr : node.arguments[0], false);
            }

            // two whole values compared are compared through what they borrow
            if (AST::builtin_kind_of(node.decl) == AST::BuiltinKind::t_law_same) {
                for (AST::ExprNode *argument : node.arguments) {
                    const AST::ValueType type = AST::value_type_of(argument->result_type());

                    if (AST::holds_any_address(type, AST::k_reads_invariant_borrow, &_models)) {
                        report("a side of '==='", type, node);
                    }
                }
            }

            AST::RunWalk::visitFunctionCallExpr(node);
        }

    protected:
        // `_walked` ends a cycle, and a static's initializer reads what the static is made of
        void runs(const AST::FunctionDeclNode *decl, const AST::Node &, AST::RunBy) override
        {
            if (decl != nullptr && _models.operation_of(decl) == AST::ModelOperation::t_none && !is_a_containers_own(*decl)) {
                walk(const_cast<AST::FunctionDeclNode &>(*decl));
            }
        }

        // a translated body has neither
        void runs_by_type(const AST::Node &) override {}

    private:
        // a standard library container's method reads the storage of the value it is called on, which the
        // field that value came from has answered for
        bool is_a_containers_own(const AST::FunctionDeclNode &decl) const
        {
            return decl.declared_in.module != nullptr && decl.declared_in.module->compiler_supplied && _models.modelled_owner(decl) != nullptr;
        }

        static bool is_null(AST::ExprNode *expr)
        {
            return expr != nullptr && AST::strip_implicit_casts(expr)->get_node_type() == AST::NodeType::n_null;
        }

        // read for its length, or for whether it is there. an address is only ever the second
        void spare(AST::ExprNode *expr, bool presence)
        {
            AST::MemberAccessNode *field = field_under(expr);

            if (field != nullptr && (presence || !field->result_type().is_pointer())) {
                _spared.insert(field);
            }
        }

        void report(const std::string &field, const AST::ValueType &type, const AST::Node &at)
        {
            if (!found.has_value()) {
                found = AST::InvariantBorrow { field, AST::ValueType::make_mutable(type).get_type_desciption(), &at };
            }
        }

        const AST::ContainerModels &_models;
        std::unordered_set<const AST::MemberAccessNode *> _spared;
        std::unordered_set<const AST::FunctionDeclNode *> _walked;
    };
}

std::optional<AST::InvariantBorrow> AST::invariant_borrow(AST::FunctionDeclNode &invariant, const AST::ContainerModels &models)
{
    BorrowWalk walk(models);
    walk.walk(invariant);

    return walk.found;
}
