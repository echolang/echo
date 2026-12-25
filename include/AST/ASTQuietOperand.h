#ifndef ASTQUIETOPERAND_H
#define ASTQUIETOPERAND_H

#pragma once

namespace AST
{
    class CoreTypes;
    class ExprNode;
    class FunctionDeclNode;

    // **may evaluating this run code the program wrote, or move what a container holds.** yes, unless every part
    // of it is on a list of what is known to do neither: a new node, a new builtin and a new kind of type run
    // something until they are put there.
    //
    // asked before the operands are walked, so it asks the types and never whether a copy or an end stands in the
    // tree already. `is_copied`: the value goes into a slot of its own, which is a copy where it is read from a
    // place. AST::RunningCode asks the same of a finished tree, and answers which code it is
    bool may_run_code(ExprNode &expr, bool is_copied, const CoreTypes &core);

    // `$c[...]`, or a method that answers one element of a container's block, of the library's containers
    bool answers_an_element_alone(const FunctionDeclNode &decl);
};

#endif
