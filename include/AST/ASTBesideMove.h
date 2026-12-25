#ifndef ASTBESIDEMOVE_H
#define ASTBESIDEMOVE_H

#pragma once

#include "AST/ASTAccess.h"
#include "AST/ASTValueType.h"
#include "Token.h"

#include <cstddef>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AST
{
    class BorrowFlow;
    class ExprNode;
    class Node;
    class VarDeclNode;

    // a place an expression gives away, and is it the whole of what the expression answers
    struct Handover
    {
        AccessPath place;
        ValueType type;
        TokenReference at;

        // the value itself arrives, so what it owned is there until whoever takes it ends it. otherwise it
        // was handed on inside, and may be gone the moment that ran
        bool whole = false;
    };

    // what an expression hands over while it is evaluated, at any depth: a written `mv`, a method that takes
    // its receiver, and one that moves a field out of it
    //
    // `stored` is what a literal's hidden local was filled with, and goes where that local goes
    typedef std::unordered_map<const VarDeclNode *, std::vector<std::shared_ptr<const Handover>>> StoredHandovers;
    std::vector<Handover> handovers_in(ExprNode *expr, const StoredHandovers *stored = nullptr);

    // **one written statement is several once its literals and its interpolations are expanded.** a value one
    // of them ended is gone for the ones after it, and one that was put into a literal is given away with it
    class StatementPieces
    {
    public:
        // what a piece gives away, before it is walked
        void note(const Node &piece);

        // the first value that is gone and that `piece` still names, or null
        const Handover *gone_beside(Node &piece, const BorrowFlow &flow) const;

        bool has_gone() const { return !_gone.empty(); };
        void next_statement() { _gone.clear(); };

        const StoredHandovers &stored() const { return _stored; };

    private:
        std::vector<std::shared_ptr<const Handover>> _gone;
        StoredHandovers _stored;
    };

    // the local a literal is built in, where the statement declares a hidden one or writes an element of any
    const VarDeclNode *literal_built_by(const Node &statement);

    // the fields a call itself moves out of its receiver, while it runs
    std::vector<Handover> handovers_by(const ExprNode &call);

    // **does an argument destination forward** (open no scope)? a borrow is an address; a
    // known trivial aggregate may window a temp (`string::view`). unknown / primitive /
    // owning bind, so `echo make()->doubled()` still drops the buffer after `doubled()`
    bool argument_forwards(const ValueType &wanted);

    // a value that owns nothing and names nothing
    bool is_finished(const ValueType &type);

    enum class OperandUse
    {
        // an address its reader goes through
        t_lent,

        // a value of its own once it was evaluated
        t_value,

        // a place read where it is, with nothing copied: a function value, an owner that is compared
        t_looked_at,
    };

    // one operand of a call, a comparison or an index, before anything of it was walked
    struct Operand
    {
        ExprNode *expr = nullptr;
        OperandUse use = OperandUse::t_value;

        // the type it is read at
        ValueType wanted;

        // nobody writes through it
        bool only_read = false;

        // `$this`, lent as the slot its handle is in
        bool is_receiver = false;

        // may it run after a later operand that was given a slot in front of all of them
        bool may_run_late = false;

        // a slot asked for inside it lives until its reader is done
        bool slots_last = false;

        // its reader stores what it is handed over and ends it no sooner than it is done reading
        bool reader_only_stores = false;
    };

    // what becomes of an operand. nothing said is "leave it", and is said only of one shown to be apart
    struct Keeping
    {
        const Handover *refused = nullptr;

        // a copy of the place it names takes that place's stead
        bool copied = false;

        // its value, or its address, is worked out in front of everything after it
        bool slotted = false;

        // the handles inside it that keep alive what it names, and the places a copy is lent for
        std::vector<ExprNode *> held;
    };

    // **what is read beside a move is apart from what is moved, is kept, or is refused.** one decision, made
    // before any operand is walked, and asked for every operand of a call beside every handover in it.
    //
    // apart is what has to be shown, for every place an operand names or reads, found by a walk that is total
    // over the tree: another local's own storage, another field, a type that cannot lie in what is moved. a
    // node nobody knows and an address nobody followed may name anything
    //
    // what an object, a container or a closure was given to keep earlier is no operand: a borrow stored in
    // one is as wrong after the statement as inside it, and is notes/view_lifetimes.md's
    class BesideMove
    {
    public:
        // `around` is the call or the assignment the question is about: what it puts away was not there before it
        BesideMove(const BorrowFlow &flow, const Node &around) : _flow(flow), _around{&around} {};

        // adds what `taken`, evaluated before or after the operand, asks for
        void settle(const Operand &operand, const Handover &taken, bool taken_after, Keeping &into) const;

        // may this place still be written, or read in, once `taken` was handed over
        bool outlives(ExprNode &place, const Handover &taken, bool is_seated) const;

        // is something `taken` took along read on the way to this value
        bool reads(ExprNode &expr, const Handover &taken) const;

        // does a statement name what is gone, through anything but the variable it was in
        bool names_gone(Node &statement, const Handover &taken) const;

    private:
        struct Mention;
        class Mentions;

        bool is_apart(const Mention &mention, const Handover &taken) const;

        // a copy in its stead names nothing of what is taken
        static bool can_be_copied(const Mention &mention, const Handover &taken);

        // the mentions under `expr` that are not apart. `reads` counts every one that is read on the way,
        // otherwise only what the value or the address may be into. `written` is the place of an assignment
        std::vector<Mention> named(ExprNode &expr, const Handover &taken, bool reads, const ExprNode *written = nullptr) const;

        const BorrowFlow &_flow;
        std::unordered_set<const Node *> _around;
    };
};

#endif
