#ifndef ASTLASTREAD_H
#define ASTLASTREAD_H

#pragma once

#include <unordered_set>
#include <vector>

namespace AST
{
    class ExprNode;
    class ScopeNode;
    class VarDeclNode;

    // reads of a body's owners that hand the value over rather than copy. `return f($x)` moves `$x`
    // the same way `return $x` does. OwnershipPass asks once per body. a proof: a read is in the
    // set only when all of these hold
    //
    //   - it is part of what a `return` answers, or it is a collection-literal hoist (`statement_temp`)
    //     read by value (a borrow of `$__lit` still needs the temp)
    //   - nothing names the place, a part of it or what it lies in on any way further on
    //   - nothing did ahead of it in an expression that still waits for its reader. a statement that is
    //     done names nothing any more
    //   - every way that meets again hands it over (`return match`), or it would be ended on some only
    //   - no closure captures it
    //   - no other argument may name its storage, and no address into it was stored where a callee could
    //     find it: a borrow, a view, or a value made from one. asked only where a callee takes the
    //     value - a constructor that only stores it ends nothing
    std::unordered_set<const ExprNode *> handover_reads_in(
        ScopeNode &body,
        const std::vector<VarDeclNode *> &parameters
    );
};

#endif
