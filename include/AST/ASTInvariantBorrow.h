#ifndef ASTINVARIANTBORROW_H
#define ASTINVARIANTBORROW_H

#pragma once

#include <optional>
#include <string>

namespace AST
{
    class ContainerModels;
    class FunctionDeclNode;
    class Node;

    // where an invariant reads storage the struct does not own
    struct InvariantBorrow
    {
        // the field it reads through, and what it is
        std::string field;
        std::string type;
        const Node *at = nullptr;
    };

    // **may what this invariant says change with no producer of the struct running.**
    //
    // an invariant is owed by what builds or changes a value of the struct and assumed of every other
    // one, so it may speak of nothing the value does not hold itself: the elements of a slice, the bytes
    // of a view, the pointee of a `T&` and an object behind a handle belong to somebody who writes them
    // without asking. a field that borrows, or holds something that does, is read for its length or
    // compared with `null` and no other way, here and in every function the invariant calls. a view of
    // text the struct owns is made by a call and never read out of a field, so it stays readable
    std::optional<InvariantBorrow> invariant_borrow(FunctionDeclNode &invariant, const ContainerModels &models);
};

#endif
