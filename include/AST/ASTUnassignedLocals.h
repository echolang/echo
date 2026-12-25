#ifndef ASTUNASSIGNEDLOCALS_H
#define ASTUNASSIGNEDLOCALS_H

#pragma once

namespace AST
{
    class Collector;
    class ExprNode;
    class Module;
    class VarDeclNode;
    class VarNode;

    // **was this local assigned before it was read, where its zeroes are no value?** a class handle's
    // zero is null, so `$n->tag` through an uninitialised local would go through it, and an enum with
    // no case at 0 has none either (`zero_value_refusal`), nor what holds one. whole-variable assignment
    // seats it, or the last element of the literal a `T[N]` was declared with. joining uses
    // ConstructionWalk's falls_through (`scope_always_exits`): a `break` does not poison the successor. a
    // `ReleaseNode` is a null-handle no-op, not a use.
    //
    // asked of a module after TypeChecker has walked it, so every declaration already has a type.
    // a sibling of `check_construction`, not a second control-flow interpreter inside TypeChecker
    void check_unassigned_locals(Module &module, Collector &collector);

    // where an initializer names the variable it is the initializer of, a closure's capture included, or null
    VarNode *own_name_in(ExprNode &initializer, const VarDeclNode &decl);
};

#endif
