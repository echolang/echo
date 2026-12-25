#ifndef ASTOPERATOROWNERSHIP_H
#define ASTOPERATOROWNERSHIP_H

#pragma once

namespace AST
{
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class FunctionRegistry;
    class TypeRegistry;

    // is this an operator over a type of the module that declares it. `T > T` belongs to no type
    bool is_a_types_own_operator(const FunctionDeclNode &decl);

    // the operator `decl` would take over: one its operand type's own module declares, which already takes
    // every operand of `decl`. null where there is none, and for a type's own module, which may specialize.
    //
    // const and borrows are left out, since a closer one of either is chosen, and any integer meets any
    // integer, since `$a[0]` is an int32 until something says otherwise. a type parameter of `decl` stands
    // for itself, so a broader template is not refused: it ties or loses
    const FunctionDeclNode *operator_taken_over_by(
        const FunctionDeclNode &decl,
        const FunctionRegistry &functions,
        TypeRegistry &types
    );

    // can no other module take this operator call over: a type's own operator, handed what it asks for.
    // whoever would be closer is refused by operator_taken_over_by. an argument converted on the way is one
    // a declaration over the written type may still take
    bool calls_a_types_own_operator(const FunctionCallExprNode &call);
};

#endif
