#ifndef ASTINVARIANTESCAPE_H
#define ASTINVARIANTESCAPE_H

#pragma once

#include <optional>
#include <string>
#include <unordered_set>

namespace AST
{
    class Bundle;
    class FunctionDeclNode;
    class Node;

    // where a producer lets go of a `$this` that may not keep its invariant yet
    struct InvariantEscape
    {
        std::string what;
        const Node *at = nullptr;
    };

    // **may a value of a type with an invariant be seen while its producer has it broken.**
    //
    // an obligation says what `$this` holds where its producer returns, and a law assumes it of every
    // value: both are the program's truth only if no other value is made of `$this`, and no function a
    // law speaks for is lent it, in between. `$this` counts as broken from the first write to one of its
    // fields, a constructor's from the start, and is whole again only at the return. a callee lent a
    // broken `$this` is walked in turn, `stated` being every function a law's statement calls
    // (`stated_functions`): a law there says something of every value it is lent. so does the obligation of
    // any other producer, of all but the receiver it is about
    std::optional<InvariantEscape> invariant_escape(
        FunctionDeclNode &producer,
        const std::unordered_set<const FunctionDeclNode *> &stated
    );

    // every function some law's statement calls, by its declaration. an invariant's own are left out: it
    // says what a value holds, and nothing of the functions it reads it with
    std::unordered_set<const FunctionDeclNode *> stated_functions(Bundle &bundle);
};

#endif
