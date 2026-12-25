#ifndef ASTOPERANDSEATS_H
#define ASTOPERANDSEATS_H

#pragma once

#include "AST/ASTBesideMove.h"
#include "AST/ASTOperandKind.h"
#include "AST/ASTOwnership.h"

#include <cstddef>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AST
{
    class AssignNode;
    class ChainBaseNode;
    class MatchExprNode;
    class CoreTypes;
    class NodeCollection;
    class OptionalChainExprNode;
    class ScopeNode;
    class TemporaryBindExprNode;
    class TypeRegistry;

    // may a body go out of the middle of an expression: a `return`, a `break` or a `continue` in an arm
    bool has_leaving_arm(ScopeNode &body);

    // **the operands of an expression are seated in locals, in written order, where a later one may leave or
    // hands over what they read.** what stands behind them is an expression over locals, so a way out finds
    // everything that was made in the frame, and nothing waits anywhere else.
    //
    // asked at every value edge before anything below it is walked, and rewrites only an expression that has
    // such an operand. it stops at the value edges inside, which are asked for themselves and end what they
    // make. what a move takes from the others is AST::BesideMove's to say
    class OperandSeats
    {
    public:
        struct Context
        {
            NodeCollection &nodes;
            const StoredHandovers &stored;
            const CoreTypes &core;
            TypeRegistry &registry;

            // built the first time an expression hands something over
            std::function<const BorrowFlow &()> flow;

            // a local that holds `init`, of this type
            std::function<VarDeclNode &(ExprNode &init, const ValueType &type)> make;
            std::function<void(const Handover &)> refuse;

            // what is written to may be gone once the part behind it ran
            std::function<void(ExprNode &)> refuse_lost;

            // the last reads, which take the value over
            const std::unordered_set<const ExprNode *> &handover_reads;

            // what stands ahead of a question that is asked again, until it is walked
            std::unordered_map<const ExprNode *, std::vector<Seat>> &waiting;
            bool may_leave = false;
        };

        explicit OperandSeats(Context context) : _context(std::move(context)) {};

        // rewrites `expr` where it has to be, and answers what stands ahead of it
        std::vector<Seat> plan(ExprNode *expr);

        // the value runs first, then the place it goes to. `taken` is what the value hands over
        std::vector<Seat> plan(AssignNode &assign, const std::vector<Handover> &taken);

        // the keys made for a bracket or a call on the way to a place whose address is kept. what a call
        // answers may be the key itself, which a variable the program wrote would outlive
        std::vector<Seat> plan_way(ExprNode &place, bool only_brackets);

    private:
        // what one round of seating found of an operand, and what it puts ahead of it
        struct Turn
        {
            bool stays = false;
            bool has_slot = false;
            bool is_done = false;
            bool may_go = false;
            bool goes_later = false;

            // an owner out of its seat is on its way from where its slot is read
            bool is_fetched = false;

            bool is_place = false;
            bool is_run = false;
            bool found_last = false;
            bool runs_ahead = false;

            // a bracket of the program's that is looked up, whose body may move another's block
            bool is_bracket = false;

            // the variable whose own text it is a view of
            const VarDeclNode *viewed = nullptr;
            std::vector<Seat> ahead;
        };

        struct SeatedOperand
        {
            PendingEdge edge;
            OperandUse use = OperandUse::t_value;

            // answered once, before anything of the expression is rewritten
            OperandKind kind = OperandKind::t_kept;
            ValueType wanted = ValueType::make_unknown();

            // what it makes on the way ends with it
            bool is_edge = false;
            bool is_callee = false;
            bool is_coalesced = false;

            // nobody writes through it
            bool is_only_read = false;

            // `$this`, whose fields the call may take, or which it takes whole
            bool is_consumed_receiver = false;

            // an owner is asked for, and a place has to say `mv`
            bool wants_move = false;

            // what a bracket reads or writes in, which is found once its indices are worked out
            bool is_container = false;

            // the value a `[] =` or a `[k] =` writes, which runs ahead of the place it goes to
            bool is_written = false;

            Keeping keeping;
            Turn turn;
        };

        std::vector<SeatedOperand> operands_of(ExprNode &node);

        // a value made to be lent on the way to a place, or the object it starts at, which has no storage yet
        std::vector<SeatedOperand> keys_made_for(ExprNode &place, bool only_brackets = false);
        void seat_keys(std::vector<SeatedOperand> &keys, std::vector<Seat> &into);
        std::vector<SeatedOperand> written_operands_of(ExprNode &node);
        std::vector<SeatedOperand> arguments_of(ExprNode &call);

        // a key that reads what the value of a `[k] =` hands over is worked out ahead of it
        bool place_reads_what_goes(ExprNode &call, const std::vector<SeatedOperand> &operands) const;

        void settle(ExprNode &node, std::vector<SeatedOperand> &operands);
        void settle_call(ExprNode &call, std::vector<SeatedOperand> &operands);
        void refuse(Keeping &keeping);
        void settle_compared(BinaryExprNode &node, SeatedOperand &lhs);

        // what the place of an assignment reads out of a value its new one hands over is read ahead of it
        void seat_indices(AssignNode &assign, const std::vector<Handover> &taken, std::vector<Seat> &into);

        // `is_alone`: nothing around it is owed anything, or asks for something ahead of it
        std::vector<Seat> seats_in(ExprNode &node, bool is_alone);
        std::vector<Seat> seats_in(std::vector<SeatedOperand> &operands, bool is_alone);

        // says the same wherever in the expression it is evaluated
        bool stays(const SeatedOperand &operand) const;

        // a variable handed over is there until its reader runs, where nothing behind it names it
        static bool goes_as_well_later(const std::vector<SeatedOperand> &operands, size_t at);

        // nothing of it is owed an end once it ran, or before it did
        bool is_done_with(const SeatedOperand &operand) const;

        // a constant lent as something that owns: it says the same anywhere, and its slot is owed an end on every way out
        bool has_slot_made(const SeatedOperand &operand) const;

        void keep(SeatedOperand &operand, std::vector<Seat> &into);
        void seat(SeatedOperand &operand, std::vector<Seat> &into);
        void seat_value(const PendingEdge &edge, const SeatedOperand &operand, std::vector<Seat> &into);

        // one that is worked out here, and what it is worked out of ahead of it
        void seat_made(SeatedOperand &operand, std::vector<Seat> &into);

        // the indices on the way to a place, left to right. what is left of it only looks the place up
        void seat_way(ExprNode &place, std::vector<Seat> &into);

        // which arm it is, in its turn. the arms are places, and found with the match
        void seat_subject(MatchExprNode &match, std::vector<Seat> &into);
        void seat_operands(std::vector<SeatedOperand> &operands, std::vector<Seat> &into);

        // one `?->` of a chain, and what is worked out between its base and the next, or the first call
        struct ChainLink
        {
            OptionalChainExprNode *chain = nullptr;
            std::vector<SeatedOperand> operands;
            bool is_called = false;

            // what a literal among them is filled with, statements around what follows the question, outermost first
            std::vector<TemporaryBindExprNode *> binds;

            // one of those runs something, or one of the operands does
            bool is_filled = false;
            bool is_run = false;
        };

        // **a `?->` asks once.** where an argument behind it runs something, a handle it found is held in a local. only a
        // value that lies in storage has to be asked for again, since it is written where it is
        void settle_base(OptionalChainExprNode &chain, std::vector<Seat> &into);
        void hold(ExprNode *&handle, std::vector<Seat> &into);
        void ask_again(OptionalChainExprNode &chain, std::vector<ChainLink> &links, std::vector<Seat> &into);

        std::vector<ChainLink> links_of(OptionalChainExprNode &chain);
        bool collect_way(ExprNode &place, const ChainBaseNode &root, ChainLink &link);

        // a variable, or a field in its bytes, that nothing behind the question can write
        bool is_out_of_reach(ExprNode &base, const std::vector<ChainLink> &links) const;

        // it cannot be found again, and a chain may write to what it is
        bool is_lost(ExprNode &base, const std::vector<ExprNode *> &others);

        bool runs(const SeatedOperand &operand) const;

        // is it looked up once what stands beside it ran
        static bool is_found_last(const SeatedOperand &operand);

        // the same, and every other place the storage audit would not let run beside code
        static bool is_place_to_look_up(const SeatedOperand &operand);

        // **what cannot be found again is kept where something behind it runs**: a function value is held, a place
        // that is only read is copied, and one that is written to is refused. what a bracket in an arm of a `match`
        // says may be another thing by then, so such a match is one of them
        void keep_what_is_not_found(std::vector<SeatedOperand> &operands);

        // **an address into a container is looked up once everything beside it that runs code did**, since
        // that code may move what the address points into. `found_last` and `runs_ahead` say which are which
        void order_by_running(std::vector<SeatedOperand> &operands);

        // what is lent out of a value that a later operand, run ahead of it, hands over is copied first
        void copy_what_goes_ahead(std::vector<SeatedOperand> &operands);

        // is the variable mentioned anywhere in it
        static bool names(ExprNode &expr, const VarDeclNode &root);

        void seat_address(const PendingEdge &edge, bool is_read_through, std::vector<Seat> &into);
        ExprNode *seat_copy(ExprNode *read, std::vector<Seat> &into);

        ExprNode *place_of(VarDeclNode &decl);

        Context _context;
    };
};

#endif
