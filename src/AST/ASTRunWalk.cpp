#include "AST/ASTRunWalk.h"

#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ReleaseNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"

#include <algorithm>

namespace
{
    struct EveryRun : AST::RunWalk
    {
        std::vector<const AST::FunctionDeclNode *> found;

    protected:
        void runs(const AST::FunctionDeclNode *decl, const AST::Node &, AST::RunBy) override
        {
            if (decl != nullptr && std::find(found.begin(), found.end(), decl) == found.end()) {
                found.push_back(decl);
            }
        }

        void runs_by_type(const AST::Node &) override {}
    };
};

void AST::RunWalk::visitFunctionCallExpr(AST::FunctionCallExprNode &node)
{
    RecursiveVisitor::visitFunctionCallExpr(node);
    runs(node.decl, node, RunBy::t_call);
}

void AST::RunWalk::visit_static_property(AST::StaticPropertyExprNode &node)
{
    RecursiveVisitor::visit_static_property(node);

    if (node.init != nullptr && !node.seats) {
        runs(node.init, node, RunBy::t_first_read);
    }
}

void AST::RunWalk::visit_function_ref_expr(AST::FunctionRefExprNode &node)
{
    RecursiveVisitor::visit_function_ref_expr(node);
    runs(node.decl, node, RunBy::t_address);
}

void AST::RunWalk::visit_closure_expr(AST::ClosureExprNode &node)
{
    RecursiveVisitor::visit_closure_expr(node);
    runs(node.decl, node, RunBy::t_address);
}

void AST::RunWalk::visit_indirect_call_expr(AST::IndirectCallExprNode &node)
{
    RecursiveVisitor::visit_indirect_call_expr(node);
    runs_by_type(node);
}

void AST::RunWalk::visit_release(AST::ReleaseNode &node)
{
    RecursiveVisitor::visit_release(node);
    runs_by_type(node);
}

void AST::RunWalk::visit_assign(AST::AssignNode &node)
{
    RecursiveVisitor::visit_assign(node);

    if (node.releases_old) {
        runs_by_type(node);
    }
}

std::vector<const AST::FunctionDeclNode *> AST::functions_run_by(const std::vector<AST::Node *> &nodes)
{
    EveryRun walk;

    for (Node *node : nodes) {
        if (node != nullptr) {
            node->accept(walk);
        }
    }

    return std::move(walk.found);
}

std::vector<const AST::FunctionDeclNode *> AST::functions_run_by(const AST::FunctionDeclNode &decl)
{
    return functions_run_by(std::vector<Node *> { decl.body });
}
