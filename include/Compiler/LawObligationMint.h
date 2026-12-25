#ifndef LAWOBLIGATIONMINT_H
#define LAWOBLIGATIONMINT_H

#pragma once

#include "AST/ASTDetach.h"
#include "Token.h"

#include <string>
#include <unordered_map>

namespace AST
{
    class Bundle;
    class FunctionDeclNode;
    class Module;
    struct InvariantObligation;
};

namespace Compiler
{
    // **the laws nobody wrote.** what a producer owes its type's invariant, and an answer the program a value,
    // each a law like any other for as long as a run lasts
    class LawObligationMint
    {
    public:
        // a law nobody wrote, and what it is called
        struct Minted
        {
            AST::FunctionDeclNode *law = nullptr;
            std::string name;

            // false for one asked for before
            bool is_new = true;
        };

        // that `answer`, a requirement's at a type of the program, has a value wherever it is handed one. one law
        // an answer, `like` a law it is owed for
        Minted total(
            const std::string &type,
            AST::FunctionDeclNode &answer,
            const AST::FunctionDeclNode &like,
            AST::Module &module,
            const TokenReference &at
        );

        // that a producer keeps its type's invariant
        Minted invariant(const AST::InvariantObligation &obligation);

        // takes every one back out of the arena: nothing after the run reads them, and codegen declares every
        // function it holds
        void forget(AST::Bundle &bundle) { _minted.flush(bundle); }

    private:
        AST::FunctionDeclNode &mint(AST::Module &module, const std::string &name, const TokenReference &at);

        std::unordered_map<const AST::FunctionDeclNode *, AST::FunctionDeclNode *> _totals;
        AST::DetachBatch _minted;
    };
};

#endif
