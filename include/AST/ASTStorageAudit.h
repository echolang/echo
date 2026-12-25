#ifndef ASTSTORAGEAUDIT_H
#define ASTSTORAGEAUDIT_H

#pragma once

#include "Token.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace AST
{
    class Bundle;
    class ExprNode;
    class File;
    class FunctionDeclNode;

    // storage a body reads, hands on or ends while it is empty, or leaves while it still owns something
    struct StorageFault
    {
        std::string what;
        std::string function;
        std::string location;
        const File *file = nullptr;
    };

    // **a second account of who owns what, of the tree codegen is about to emit.** it shares nothing with
    // `AST::OwnershipPass` and knows no rule of the language: storage is filled, read, handed on and ended,
    // in the order codegen does it, and an owner has exactly one end on every way out
    //
    // blind to what a borrow names: a `T&` starts out naming something whole and is asked to leave it whole
    //
    // what is empty, filled twice or never ended is a fault wherever it is found. that an address was worked out ahead of
    // code which *may* have moved what it names is an estimate from above, and a wrong yes may not stop a program
    enum class StorageDoubt
    {
        t_unasked,

        // answered beside the faults, and no law reads such a body
        t_answered,

        // a fault like any other, for the tests and the generators
        t_fault,
    };

    // a place in a body whose address was worked out ahead of code that may have moved what it names, by the
    // instance it was found in and by its template alike
    typedef std::unordered_map<const FunctionDeclNode *, const ExprNode *> StorageDoubts;

    struct StorageAccount
    {
        std::vector<StorageFault> faults;
        StorageDoubts doubts;
    };

    StorageAccount audit_storage(Bundle &bundle, StorageDoubt doubt);

    // throws an internal compiler error naming the first fault, and answers what is left in doubt
    StorageDoubts expect_sound_storage(Bundle &bundle, StorageDoubt doubt);
};

#endif
