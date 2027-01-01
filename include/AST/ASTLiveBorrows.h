#ifndef ASTLIVEBORROWS_H
#define ASTLIVEBORROWS_H

#pragma once

#include "AST/ASTAccess.h"
#include "AST/ASTLiveLocals.h"
#include "AST/ASTNodeReference.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AST
{
    class ContainerModels;
    class ExprNode;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class Node;
    class ValueType;
    class VarDeclNode;

    // what a call may write through one argument: nothing, the whole value lent, or some of its fields
    struct LentWrite
    {
        bool any = false;
        bool whole = false;
        std::vector<std::string> fields;

        // a teardown: the storage ends rather than changes
        bool ends = false;

        // it may give storage back, which a buffer growing or emptying does
        bool reallocates = false;
    };

    // what a container is to a borrow held beside it: no container, one owning a buffer a borrow may
    // name, or one that names a buffer somewhere else
    enum class ContainerKind
    {
        t_none,
        t_owns,
        t_views,
    };

    // a write that something naming the same storage outlives: the sentence, and the node it is at
    struct BorrowConflict
    {
        std::string what;
        const Node *at = nullptr;

        // the storage that ends is a value nobody named
        bool of_temporary = false;
    };

    // **which storage may this value name, and is it still read after a write to it.**
    //
    // a law reads a borrow, a view, a window, a cursor, and a struct or sequence holding one, as the
    // value it named where it was made. that reading is right only while nothing writes the storage it
    // names before it is read for the last time, so this is the one answer to whether a body keeps to it.
    //
    // one walk per body, over the resolved tree. backwards first, for which locals are read again after
    // each statement (a fixpoint around a loop); then forwards, for which storage paths each local may
    // name, joined where branches meet and iterated to a fixpoint around a loop. a write to a path that
    // overlaps (`AST::path_overlap`, `t_unknown` counted as overlapping) what a local still read after it
    // names, what an argument already evaluated for a call still running names, what another argument
    // of the call doing the write names, or what the written storage itself holds, is a conflict. so is
    // an end of storage: a planted teardown, in a block, an unwind or a temporary, and a move
    // (`ExprNode::hands_over`). every borrow parameter is read again where the body is left, and what
    // the body returns, or leaves in one, names nothing that ends with the call.
    //
    // what names storage: `&place`, a pointer local, a call whose answer borrows (the buffers its
    // arguments own and what they hold, the receiver's path `borrow_result_of` reads off a body, or the
    // paths a callee's own walk hands back), a field or element of a value that names some, a binding of
    // a `guard` or a `match`, and a container or struct a call writes through, which then names what the
    // call was handed beside it. a parameter's value may name the buffers its own type owns. distinct
    // parameters are distinct storage, which the call site checks, except in an invariant producer,
    // whose obligation covers calls no law reads: it is walked again with them allowed to be one
    class LiveBorrows
    {
    public:
        struct Questions
        {
            // which types are containers, for the walks over what a value holds
            const ContainerModels *models = nullptr;

            // what the callee may write through its argument at an index
            std::function<LentWrite(const FunctionDeclNode &, size_t)> writes;

            // does a value of this type name storage it does not own
            std::function<bool(const ValueType &)> borrows;

            // a container operation, which keeps copies of the values it is handed, never their addresses
            std::function<bool(const FunctionDeclNode &)> stores_values;

            // a container operation at all, one that only reads or lends included
            std::function<bool(const FunctionDeclNode &)> is_operation;

            // whether a modelled container owns its buffer or names one
            std::function<ContainerKind(const ValueType &)> container;

            // every type a value of this one can write through what it holds
            std::function<std::vector<ValueType>(const ValueType &)> written_through;

            // may two borrow parameters of this function name one storage: a producer of a type's
            // invariant, whose obligation covers call sites no law reads
            std::function<bool(const FunctionDeclNode &)> params_may_alias;

            // may what a call answers be read off this callee's body
            std::function<bool(const FunctionDeclNode &)> summarizes;
        };

        explicit LiveBorrows(Questions questions) : _ask(std::move(questions)), _summaries(std::make_shared<Summaries>()) {};

        // the first conflict in a body, or none
        std::optional<BorrowConflict> conflict_in(const FunctionDeclNode &decl);

        // the same within one expression, read with nothing named before it
        std::optional<BorrowConflict> conflict_in(ExprNode &expr);

        // **the first place in a body a value outlives the storage it names**: a write is one only where
        // that storage ends, moves or may be given back, and a value handed back or left in what the body
        // was lent names only what outlives the call. what a program, not a law, may not do
        std::optional<BorrowConflict> lifetime_conflict_in(const FunctionDeclNode &decl);

        // **the same, only where nothing about it is in doubt**: the storage is a local's or a temporary's own, it
        // ends where a teardown is planted, and what names it was seen to. a move, a buffer that may grow and an
        // answer no body explains say nothing. what a compile is refused for (`Issue::DanglingView`)
        std::optional<BorrowConflict> dangling_view_in(const FunctionDeclNode &decl);
        std::optional<BorrowConflict> dangling_view_in(const NodeReferenceList &statements);

        // may two arguments of this function be one storage, as their types go, and a law of it tell: it
        // writes through one while the other, or the caller afterwards, reads what was there
        bool tells_arguments_apart(const FunctionDeclNode &decl);

        // a law's sentence for a write through `held`, an address inside a value (`AST::held_address_in`)
        static std::string held_write(ExprNode &held);

        const Questions &questions() const { return _ask; }

        typedef std::vector<AccessPath> Names;
        typedef LiveLocals::Live Live;

    private:
        // what a walk reads its parameters as
        struct Reading
        {
            // each may be the storage another addresses
            bool aliased = false;

            // the caller reads every one again, not the receiver alone
            bool all_read_after = true;
        };

        // the storage an address may point at, and everything a value may name, its address included
        struct Value
        {
            Names addr;
            Names names;
        };

        // where the walk stands: whether it is reachable, what each pointer local addresses, and what the
        // value held at each storage root names
        struct State
        {
            bool reachable = true;
            std::unordered_map<const VarDeclNode *, Names> points;
            std::unordered_map<const VarDeclNode *, Names> holds;
        };

        struct Exits
        {
            State broke;
            State continued;
        };

        // what a callee's answer names, as paths into its borrow parameters, or none where it cannot say
        typedef std::unordered_map<const FunctionDeclNode *, std::optional<Names>> Summaries;

        LiveBorrows(Questions questions, std::shared_ptr<Summaries> summaries, bool clear) :
            _ask(std::move(questions)), _lifetimes(clear), _clear(clear)
        {
            (clear ? _clear_summaries : _summaries) = std::move(summaries);
        };

        // an operand evaluated for a call or an operator that has not finished, and where it waits
        struct Pending
        {
            Names names;
            std::string where;

            // the expression whose value waits, where that is what a report is about
            const Node *at = nullptr;
        };

        std::optional<BorrowConflict> walk(
            const NodeReferenceList &body,
            const std::vector<VarDeclNode *> &params,
            const VarDeclNode *receiver,
            const Node *at,
            Reading reading
        );

        // `into` joined with `from`, as where two paths meet
        static void join(State &into, const State &from);
        static bool same_state(const State &a, const State &b);
        static State unreachable();

        void block(const NodeReferenceList &list, State &state, Exits *loop);
        void statement(Node &node, State &state, Exits *loop);
        void declare(const VarDeclNode &decl, const Value &value, State &state);

        Value eval(ExprNode *expr, State &state, const Live &after);
        Value eval_call(FunctionCallExprNode &call, State &state, const Live &after);

        // what a call's answer is seen to name, or nothing
        Value clear_answer(const FunctionDeclNode *decl, const std::vector<Value> &args, const ValueType &returned, State &state);

        // does a place reach storage its root does not own: behind a handle, an address or a view
        bool leaves_its_root(ExprNode *place) const;

        // does more than one field of it name something
        bool holds_several_names(const ValueType &type) const;

        // a local's or a temporary's own storage, whose end nobody else's handle puts off
        bool ends_with_its_local(const AccessPath &path) const;

        void check_clear_end(const Names &written, State &state, const Live &live, size_t pending, const Node *at);

        // nothing names what was moved out of `gone` any more: it lives on somewhere else
        static void forget(const Names &gone, State &state);

        // the storage a place names, through what a pointer local addresses
        Names place_paths(ExprNode *place, State &state);
        Names contents(const Names &paths, State &state);
        Names names_of(const VarDeclNode &decl, State &state);

        // a write to `written` against every local in `live` and every argument pending below `pending`
        void check_write(const Names &written, State &state, const Live &live, size_t pending, const Node *at, bool ends = false, bool gives_back = true);

        // may a write to a value of this type give back storage it owns
        bool may_give_back(const ValueType &type);
        bool lent_gives_back(const VarDeclNode &param, const LentWrite &lent);

        // a read that moves its place's value out ends that place's storage
        void check_handed_over(ExprNode *expr, State &state, const Live &after);

        // where the body is left: what it returns, and what each borrow parameter holds, name only
        // storage that outlives the call
        void check_leaving(const Value *returned, State &state, const Node *at);
        bool outlives_call(const AccessPath &path) const;

        // the storage inside a value of `type` at `path` a borrow it holds may name
        Names self_named(const AccessPath &path, const ValueType &type);
        void named_leaves(const AccessPath &path, const ValueType &type, Names &into);
        void named_leaves(const AccessPath &path, const ValueType &type, Names &into, std::vector<const ComplexType *> &inside);

        // the types one question has been asked of: a type may hold itself, behind a handle or an indirect case
        typedef std::unordered_set<const ComplexType *> Entered;

        bool owns_a_buffer(const ValueType &type, Entered &entered);
        bool holds_raw_address(const ValueType &type, Entered &entered);
        bool holds_raw_address(const ValueType &type);

        // where inside a value of `outer` at `at` storage of type `inner` may be
        void paths_of_type(const AccessPath &at, const ValueType &outer, const ValueType &inner, Names &into);
        void paths_of_type(const AccessPath &at, const ValueType &outer, const ValueType &inner, Names &into, std::vector<const ComplexType *> &inside);
        bool contains_type(const ValueType &outer, const ValueType &inner, Entered &entered);
        bool contains_type(const ValueType &outer, const ValueType &inner);

        // what a call answers, through its callee's summary, or none
        std::optional<Names> summary_of(const FunctionDeclNode &callee);

        [[noreturn]] void conflict(std::string what, const Node *at, bool of_temporary = false);

        // a body it cannot read: a conflict, unless only clear ones are asked for
        [[noreturn]] void unread(std::string what, const Node *at);

        Questions _ask;

        // the borrow parameters of the body: each is the storage it addresses, which its own reads see
        // written, so only what is held there can be stale
        std::vector<const VarDeclNode *> _parameters;

        // what is live where the body is left: its borrow parameters, which the caller reads again
        Live _exit;

        // the other borrow parameters each one may be, in a body whose parameters may alias
        std::unordered_map<const VarDeclNode *, Names> _aliases;

        LiveLocals _locals;
        std::vector<Pending> _pending;

        std::shared_ptr<Summaries> _summaries;
        std::shared_ptr<Summaries> _clear_summaries = std::make_shared<Summaries>();

        // while a summary is read: what each return hands back, and whether every one could be followed
        Names *_returned = nullptr;

        // reading for a program's lifetimes rather than for a law
        bool _lifetimes = false;

        // and only for what is certain, which `_lifetimes` is set beside
        bool _clear = false;

        // the statement being read, whose value nobody takes
        const Node *_discarded = nullptr;

        // where each parameter was last given something to hold
        std::unordered_map<const VarDeclNode *, const Node *> _stored;

        // temporaries holding a string literal, whose bytes are the program's
        std::unordered_set<const VarDeclNode *> _literals;
    };
};

#endif
