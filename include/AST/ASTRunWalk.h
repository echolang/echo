#ifndef ASTRUNWALK_H
#define ASTRUNWALK_H

#pragma once

#include "AST/ASTRecursiveVisitor.h"

#include <vector>

namespace AST
{
    class FunctionDeclNode;
    class Node;

    // how a body comes to run a function
    enum class RunBy
    {
        // a call, whoever wrote it: a copy, an end, an `init`, a conversion and a default are calls by now
        t_call,

        // the read of a static, whose initializer runs at the first
        t_first_read,

        // an address taken or a closure made, which whoever is handed it may call
        t_address,
    };

    // **a walk over a body that meets every function the body runs.** whoever follows the program from one
    // body into the next is one of these, so none has a list of its own of the ways code comes to run.
    // both answers are pure virtual: a walk says what each means to it
    //
    // a node that runs whatever its types say is `RunningCode::at`'s to answer
    class RunWalk : public RecursiveVisitor
    {
    public:
        void visitFunctionCallExpr(FunctionCallExprNode &node) override;
        void visit_static_property(StaticPropertyExprNode &node) override;
        void visit_function_ref_expr(FunctionRefExprNode &node) override;
        void visit_closure_expr(ClosureExprNode &node) override;
        void visit_indirect_call_expr(IndirectCallExprNode &node) override;
        void visit_release(ReleaseNode &node) override;
        void visit_assign(AssignNode &node) override;

        // a nested declaration runs where it is named
        void visitFunctionDecl(FunctionDeclNode &) override {}
        void visit_type_decl(TypeDeclNode &) override {}

    protected:
        // null where a call was never resolved
        virtual void runs(const FunctionDeclNode *decl, const Node &at, RunBy by) = 0;

        // a function value called, or a handle let go of
        virtual void runs_by_type(const Node &at) = 0;
    };

    // every function these run, or one body does, each once
    std::vector<const FunctionDeclNode *> functions_run_by(const std::vector<Node *> &nodes);
    std::vector<const FunctionDeclNode *> functions_run_by(const FunctionDeclNode &decl);
};

#endif
