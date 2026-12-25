#ifndef ASTOPERANDKIND_H
#define ASTOPERANDKIND_H

#pragma once

#include <functional>
#include <vector>

namespace AST
{
    class ChainBaseNode;
    class ExprNode;
    class FunctionDeclNode;
    class MatchExprNode;
    enum class OperandUse;

    // what one node says about the operand it stands in, and the step from it towards where its place starts
    enum class OperandShape
    {
        // says the same wherever it is worked out
        t_constant,

        // the start of a place: a variable, a static, and the marker a `?->` leaves
        t_variable,
        t_static,
        t_marker,

        // one step of a place, found by looking: a field, a bracket over bytes, an address, a cast
        t_step,

        // the same through a call of the library's, which answers a part of what it is lent
        t_element,

        // and through a bracket the program declared
        t_written_bracket,

        // a value the compiler made of a place, which still names it: a view of a text
        t_view,

        // a `match` whose arms are places
        t_branch,

        // a borrow a written function answered, taken where it was written
        t_handed_out,

        // a value of its own once it was worked out
        t_made,

        // statements of the compiler's around a value
        t_bound,
    };

    struct OperandNode
    {
        OperandShape shape = OperandShape::t_bound;
        ExprNode *inner = nullptr;
    };

    // a total switch over NodeType with no tail: a new kind of node does not compile until it is on the list
    OperandNode operand_node(ExprNode &expr);

    // **what an operand is beside another one that runs code**, the closed list every question is asked of
    enum class OperandKind
    {
        // nothing anybody does changes what it says
        t_quiet,

        // worked out in its turn, and nobody's but its reader's from then on
        t_value,

        // a place in the bytes of a variable
        t_frame,

        // a place behind an address, found by looking: its indices in their turn, the place itself last
        t_found_again,

        // the same, and a bracket of the program's runs on the way
        t_written_bracket,

        // a `match` over places: its subject in its turn, the arm's place last
        t_branch,

        // a borrow a written function answered. it stays where it was written, docs/memory/ownership.md says so
        t_handed_out,

        // every other place: its value is copied, its owner is held, or the statement is refused
        t_kept,
    };

    OperandKind operand_kind(ExprNode &expr, OperandUse use);

    // is it a place that is looked up once what stands beside it ran
    bool is_found_last(OperandKind kind);

    // **may code that ran since have moved, or ended, what this place names?** the seats and the storage audit both ask it
    // here: one seats what the other would stop at. `marker` is that answer for the base of the `?->` a marker stands for
    bool lies_behind_an_address(ExprNode &place, const std::function<bool(const ChainBaseNode &)> &marker);

    // the same of what is handed over as an address. one somebody stored is a value, read where it stands
    bool may_move_under(ExprNode &lent, const std::function<bool(const ChainBaseNode &)> &marker);

    // a variable's own bytes, or those of a field in them, which nothing an operand does can turn into others
    bool is_in_the_frame(ExprNode &expr);

    // a piece that runs on some ways only cannot be put ahead by itself
    bool runs_in_part(const ExprNode &expr);

    // one step further into the place, or null at its start
    ExprNode *step_into_place(ExprNode *expr);

    // what the arms of a `match` over places answer
    enum class BranchPlaces
    {
        // places found by looking, whose brackets hold `indices`
        t_named,

        // a borrow a written function answered, on one way at least
        t_handed_out,

        // one of them does more than name a place
        t_other,
    };

    BranchPlaces branch_places(MatchExprNode &match, std::vector<ExprNode *> &indices);

    // `$c[...]`, or a method that answers a part of what it is called on, of the library's
    bool answers_a_part(const FunctionDeclNode &decl);
};

#endif
