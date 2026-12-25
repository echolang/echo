#ifndef LAWCALLSITES_H
#define LAWCALLSITES_H

#pragma once

#include "AST/ASTArgumentStorage.h"
#include "AST/ASTKeptBorrows.h"
#include "AST/ASTRunningCode.h"
#include "Token.h"

#include <optional>
#include <unordered_map>
#include <vector>

namespace AST
{
    class BorrowQuestions;
    class Bundle;
    class FunctionDeclNode;
    class LiveBorrows;
    class Module;
};

namespace Compiler
{
    // the program a run of laws speaks for, asked whether its calls are what the laws read. every body is
    // looked at once, the first time something is asked
    class LawCallSites
    {
    public:
        LawCallSites(AST::Bundle &bundle, AST::BorrowQuestions &questions);

        // **a law reads each argument as storage of its own.** so for each function of `called` that can tell
        // two arguments that are one storage from two: the first call in the bundle's bodies that is not shown
        // to hand it separate storage. a body lending two of its own parameters on is followed to its callers
        std::unordered_map<const AST::FunctionDeclNode *, TokenReference> overlapping(const std::vector<const AST::FunctionDeclNode *> &called);

        // the first borrow the program keeps past a move, by which one of these may be called with what
        // another argument owns or names, whichever call that is. `with_made`, what an allocation the function
        // makes is counts as another argument
        std::unordered_map<const AST::FunctionDeclNode *, const AST::KeptBorrow *> joined(
            const std::vector<const AST::FunctionDeclNode *> &called,
            bool with_made
        );

        // where one of these is, for a report
        static TokenReference token_of(const AST::KeptBorrow &kept);

        // the first one that may write what a value of this type owns, or null. a method of the type that
        // leaves its caller a way to write what `$this` stores counts as one
        const AST::KeptBorrow *writes_into(const AST::ValueType &owner);

    private:
        typedef AST::ArgumentStorage::Body Body;

        // the instances the program has of each function asked of, under the one written
        void read_bodies();
        void read_unseen_calls(const std::vector<const AST::Module *> &unseen);
        bool asks(const AST::FunctionDeclNode &decl);
        const std::vector<const AST::FunctionDeclNode *> &runs(const AST::FunctionDeclNode &decl);
        const std::vector<AST::KeptBorrow> &kept();

        // what the allocations a function makes hold, through everything it calls
        std::vector<AST::ValueType> made_by(const AST::FunctionDeclNode &decl);

        AST::Bundle &_bundle;
        AST::LiveBorrows &_borrows;
        AST::RunningCode _code;
        AST::ArgumentStorage _storage;
        AST::KeptBorrows _keeping;

        bool _read = false;
        std::vector<Body *> _bodies;
        std::unordered_map<const AST::FunctionDeclNode *, Body *> _body_of;
        std::vector<const AST::FunctionDeclNode *> _members;

        // what a framework's image may call, with whatever arguments: the answers to an interface it knows,
        // and what it ships for programs to compile in
        std::vector<const AST::FunctionDeclNode *> _called_unseen;

        // every function a call or an address in the program names, and every member
        std::vector<const AST::FunctionDeclNode *> _reached;
        std::unordered_map<const AST::FunctionDeclNode *, std::vector<const AST::FunctionDeclNode *>> _run_by;
        std::optional<std::vector<AST::KeptBorrow>> _kept;
        std::unordered_map<const AST::ComplexType *, std::optional<AST::KeptBorrow>> _left;
    };
};

#endif
