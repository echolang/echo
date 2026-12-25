#ifndef ASTKEPTBORROWS_H
#define ASTKEPTBORROWS_H

#pragma once

#include "AST/ASTArgumentStorage.h"
#include "AST/ASTLiveBorrows.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTValueType.h"

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace AST
{
    class FunctionDeclNode;
    class Node;

    // a borrow a body still uses after the allocation it names went to another owner, or was given back
    struct KeptBorrow
    {
        // where the allocation went, the statement that is in, and the function
        const Node *at = nullptr;
        const Node *statement = nullptr;
        const FunctionDeclNode *in = nullptr;

        // what still names it, as a sentence starts, and every type it can write
        std::string holder;
        std::vector<ValueType> writes;

        // what it can name of that allocation
        std::vector<ValueType> names;

        // a method that lent out what its own `$this` stores, with no move
        bool left_by_method = false;

        // what it names ended with its frame, where another call's locals lie next
        bool of_a_frame = false;
    };

    // **does a program still use a borrow after what it names was moved, taken or given back.**
    //
    // `ArgumentStorage` names an allocation by the local, field or object that owns it, and an invariant
    // speaks of what a value owns: both are right only while nothing reaches an allocation through its last
    // owner. a move does not end the borrows of it, so this is the one answer to whether any outlives one.
    // it is asked of every body of the program, not of the few a law reads, and what it cannot show is kept
    //
    // what each value may name is `ArgumentStorage`'s answer, whatever the order of the statements; only
    // whether it is read again is asked in order (`LiveLocals`). at each place an allocation changes hands -
    // a value read and handed over, a teardown, an argument a callee may take from, write whole or give
    // back, and whatever `RunningCode` says runs with no call written there - whatever is read after it, waits for the same call, is kept in an object, a static or a
    // closure, or lies in the moved value itself, and may name the inside of that allocation, is reported.
    // what a callee takes from what it was lent is said over its parameters, to a fixpoint over the program.
    // the standard library's functions are read by their types and by what they write, never their bodies
    class KeptBorrows
    {
    public:
        typedef ArgumentStorage::Body Body;

        KeptBorrows(ArgumentStorage &storage, const LiveBorrows::Questions &questions, RunningCode &code) :
            _storage(storage), _ask(questions), _code(code) {};

        // the types an object's field, a static or a closure's capture has anywhere in the program
        void set_shared(const std::vector<ValueType> &types);

        // every one in `bodies`, the program's own
        std::vector<KeptBorrow> find(const std::vector<Body *> &bodies);

        // the way to write what its own `$this` stores this method leaves with its caller, or none
        std::optional<KeptBorrow> left_by(Body &method);

        // could `kept` write inside an allocation a value of `owner` owns
        bool reaches_inside(const KeptBorrow &kept, const ValueType &owner);

        // could `kept` have handed this function two arguments that are one storage, where it tells them
        // `apart`, or one that is what the function allocates itself: `made`, what those allocations hold
        bool joins_arguments(const KeptBorrow &kept, const FunctionDeclNode &decl, bool apart, const std::vector<ValueType> &made);

        // what the allocations behind a value of this type hold, an object's own included
        std::vector<ValueType> allocated_for(const ValueType &type);

        // may what one argument of this function names be what another one owns
        bool owns_beside_a_borrow(const FunctionDeclNode &decl);

    private:
        struct Walk;

        // an allocation that changed hands: every one owned by a value of type `what`, somewhere in `region`
        struct Handed
        {
            Region region;
            ValueType what = ValueType::make_unknown();

            // the place it was in is left with the old address
            bool hollow = false;

            // it has another owner now, rather than none
            bool moved = false;

            // the storage itself ended, not only what it owned
            bool gone = false;

            // in storage no body here could name, as a callee said
            bool outside = false;
        };

        typedef std::vector<Handed> HandedOver;

        // what running one function does to storage that is not its own. what ends is kept by type, and only
        // said as allocations once every destructor has been read
        struct Told
        {
            HandedOver handed;
            std::vector<ValueType> ended;
            bool waits = false;
        };

        // how much of its callers' storage one function hands over by name, and one value's end reaches
        static constexpr size_t k_most_handed = 64;
        static constexpr size_t k_most_ended = 1024;

        // past `most` they are any storage at all
        bool add(HandedOver &into, Handed handed, size_t most);
        bool add(Told &into, const Told &from, size_t most);

        // everything a value of this type takes with it, said over no parameter
        const Told &ended_by(const ValueType &type);

        // which of `types` a borrow in `region` may name of the inside of what went
        std::vector<ValueType> named_inside(const Handed &handed, const Region &region, const std::vector<ValueType> &types, bool no_callers);

        ArgumentStorage &_storage;
        const LiveBorrows::Questions &_ask;
        RunningCode &_code;

        // every type a borrow among those can name, and can write
        std::vector<ValueType> _shared_names;
        std::vector<ValueType> _shared_writes;

        std::unordered_map<const FunctionDeclNode *, Told> _told;

        // the statements of every file
        Told _started;

        // what may be done beside a function: by a thread, and beside a thread by anybody
        HandedOver _by_threads;
        HandedOver _by_anybody;

        HandedOver done_by(const Told &told);

        std::unordered_map<ValueType, Told> _ended_by;

        // where in what `find` answers the borrows reported at one node are
        std::unordered_map<const Node *, std::vector<size_t>> _kept_at;
    };
};

#endif
