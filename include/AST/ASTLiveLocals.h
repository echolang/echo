#ifndef ASTLIVELOCALS_H
#define ASTLIVELOCALS_H

#pragma once

#include "AST/ASTNodeReference.h"

#include <cstddef>
#include <unordered_map>
#include <vector>

namespace AST
{
    class ExprNode;
    class Node;
    class VarDeclNode;

    // **which locals are read again after each statement of a body**: one walk backwards over the resolved
    // tree, to a fixpoint around a loop. a statement it has no arm for reads every local named inside it
    class LiveLocals
    {
    public:
        typedef std::vector<const VarDeclNode *> Live;

        // `exit` is what is read again where the body is left
        void read(const NodeReferenceList &body, const Live &exit);
        void clear();

        // what is read after a statement, a branch's condition or a guard's test, or nothing
        const Live &after(const Node *node) const;

        // a loop whose reads did not settle, or null
        const Node *unsettled() const { return _unsettled; }

        // every local named in a subtree, a nested declaration's own aside
        static Live reads(Node *node);
        static Live reads_of(const std::vector<ExprNode *> &exprs, size_t from);

        static bool contains(const Live &live, const VarDeclNode *decl);
        static void unite(Live &into, const Live &from);
        static Live without(Live live, const VarDeclNode *decl);

        // the local a plain assignment replaces whole, or none where it writes into something
        static const VarDeclNode *replaced_local(ExprNode *target);

    private:
        struct Exits
        {
            Live broke;
            Live continued;
        };

        Live block(const NodeReferenceList &list, Live out, const Exits *loop);
        Live statement(Node &node, const Live &out, const Exits *loop);

        std::unordered_map<const Node *, Live> _after;
        Live _exit;
        const Node *_unsettled = nullptr;
    };
};

#endif
