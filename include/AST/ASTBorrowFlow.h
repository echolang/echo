#ifndef ASTBORROWFLOW_H
#define ASTBORROWFLOW_H

#pragma once

#include "AST/ASTAccess.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTValueType.h"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AST
{
    class ExprNode;
    class FunctionCallExprNode;
    class Node;
    class VarDeclNode;

    // **the types an address inside a value of this type names**, at any depth. a counted handle is no such
    // address, and neither are the words a type with a teardown owns its storage through. an unknown among
    // them names anything
    std::vector<ValueType> named_types(const ValueType &type);

    // **may a value of this type name storage it does not own?** answered from the type alone, and yes
    // where it cannot tell. a standard library type that tears itself down owns what its raw pointers reach
    bool may_hold_an_address(const ValueType &type);

    // a constructor that does nothing but put its arguments into the value: it ends none of them, and
    // reads through none, so what an argument names is as good inside the value as it was outside
    bool only_stores_arguments(const FunctionCallExprNode &node);

    // **which locals may name another's storage**, read off the types and the declarations of a body and
    // never off a callee's. blind to order, so a local that named one once counts to the end
    class BorrowFlow : public RecursiveVisitor
    {
    public:
        typedef std::unordered_set<const VarDeclNode *> DeclSet;
        typedef std::unordered_set<const Node *> NodeSet;

        BorrowFlow() : RecursiveVisitor(WrittenTypes::t_passed_over) {};

        // may `holder` name storage of `owner`, itself or through what it was made from. `around` is what the
        // question is asked inside of, which has not run yet
        bool reaches(const VarDeclNode *holder, const VarDeclNode *owner, const NodeSet &around) const;

        // the same for an address `holder` is, and not for one a callee may have put away in an owner on the
        // way: what an object was given to keep is no place of its own. a local this never saw names anything
        bool names(const VarDeclNode *holder, const AccessPath &place, const NodeSet &around) const;

        // was an address into `owner` stored where any callee could find it
        bool escaped(const VarDeclNode *owner, const NodeSet &around) const;

        // a parameter, which the caller made
        void seed(const VarDeclNode *parameter) { _known.insert(parameter); };

        void visitVarDecl(VarDeclNode &node) override;
        void visit_assign(AssignNode &node) override;
        void visitFunctionCallExpr(FunctionCallExprNode &node) override;
        void visit_indirect_call_expr(IndirectCallExprNode &node) override;
        void visitFunctionDecl(FunctionDeclNode &) override {};
        void visit_type_decl(TypeDeclNode &) override {};

    private:
        // a local, and the statement or call that let another one name it
        struct Named
        {
            const VarDeclNode *decl = nullptr;
            const Node *by = nullptr;

            // put there by a callee, and not by a declaration or an assignment
            bool stored = false;

            // a copy of a value in it: names what that one names, and not the storage it was read from
            bool copied = false;

            // the place a borrow was declared of, unknown for every other way to name
            AccessPath place = {};
        };

        // a callee may store one argument inside another it can write
        void note_stored(ExprNode &node);
        void note_place(VarDeclNode &node);
        void note(const VarDeclNode *holder, const DeclSet &named, const Node &by, bool stored = false, bool copied = false);

        std::unordered_map<const VarDeclNode *, std::vector<Named>> _made_from;
        std::vector<Named> _escaped;
        DeclSet _known;
    };
};

#endif
