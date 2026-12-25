#ifndef ASTRUNNINGCODE_H
#define ASTRUNNINGCODE_H

#pragma once

#include "AST/ASTLiveBorrows.h"
#include "AST/ASTValueType.h"

#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AST
{
    class ClosureExprNode;
    class ExprNode;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class IndirectCallExprNode;
    class Module;
    class Node;

    // what may run where one node is evaluated, beside the nodes written under it
    struct Running
    {
        static constexpr size_t k_no_argument = SIZE_MAX;

        // a value whose last owner may go here, and the argument it was reached through
        struct End
        {
            ValueType type = ValueType::make_unknown();
            size_t argument = k_no_argument;
        };

        // functions of the program, read by their own bodies and handed the node's arguments
        std::vector<const FunctionDeclNode *> functions;

        std::vector<End> ends;

        // the arguments whose storage a function nobody reads may write whole, empty or end
        std::vector<size_t> takes;

        // functions of the program somebody else calls, handed whatever of the node's arguments
        const std::vector<const FunctionDeclNode *> *called_back = nullptr;

        // another thread may get its turn
        bool waits = false;

        // the first argument ends as a whole, so nothing reads it after
        bool is_end = false;
    };

    // what the end of one value reaches, through everything it owns
    struct Ending
    {
        // classes it may hold the last handle of
        std::vector<const ComplexType *> objects;

        // destructors the program wrote
        std::vector<const FunctionDeclNode *> destructors;

        // environments of closures it may hold the last copy of
        std::vector<const ComplexType *> environments;

        // an object of whichever class
        bool any_object = false;

        // it may stop for another thread
        bool waits = false;
    };

    // **what code of the program may run at a node with no call of it written there, and what may end.**
    //
    // a static's initializer, a copy the compiler wrote, the release of a last handle and every destructor
    // and object behind it, a library function handed something of the program's, a wait for another thread.
    // one answer for everybody who asks what storage a statement may move, end, keep or point elsewhere
    //
    // total three times over, each a switch with no tail: over the node, over a callee, over the kind of a
    // type. whatever it cannot say - an unresolved call, a node no pass should have left, a function with no
    // body - runs anything its types allow. the library's bodies are read for one question alone: may one
    // stop for another thread, or let go of a value whose type it forgot
    class RunningCode
    {
    public:
        // the functions a call of one may run
        typedef std::function<const std::vector<const FunctionDeclNode *> &(const FunctionDeclNode &)> Runs;

        // the program, for what no type says
        struct Program
        {
            std::vector<const FunctionDeclNode *> functions;
            std::vector<const ClosureExprNode *> closures;

            // what the statements of its files call, which no function of its does
            std::vector<const FunctionDeclNode *> started;

            // the ones a function value may run, and every one the library may, those and destructors included
            std::vector<const FunctionDeclNode *> values;
            std::vector<const FunctionDeclNode *> callbacks;

            // the frameworks whose code no law of this run may look into
            std::vector<const Module *> unseen;
        };

        RunningCode(const LiveBorrows::Questions &questions, Runs runs) : _ask(questions), _runs(std::move(runs)) {};

        void set_program(Program program);

        Running at(const Node &node);

        // the end of a value of this type, its last owner gone
        const Ending &ending(const ValueType &type);

        // may this function run on a thread the program started
        bool runs_beside(const FunctionDeclNode &decl) const { return _beside.contains(&decl); };

        // the functions of the program one the library's may call, by the types it is handed, answers and is
        // made for: a closure's, an interface's, and those that name a type of the program's
        const std::vector<const FunctionDeclNode *> &called_back(const FunctionCallExprNode &call);
        const std::vector<const FunctionDeclNode *> &called_back(const IndirectCallExprNode &call);

        const Program &program() const { return _program; };

        // the library's own, one the compiler wrote for its types included
        static bool is_supplied(const FunctionDeclNode &decl);
        static bool is_supplied_type(const ComplexType &type);

        // a teardown the ownership pass planted, which a value has no use for
        static bool is_planted_teardown(const FunctionDeclNode *decl);

        // a value's end, whichever function does it
        static bool is_teardown(const FunctionDeclNode &decl);

    private:
        // what a function with no body of the program's to read does besides what its types say
        struct Reach
        {
            bool waits = false;
            bool lets_go_of_any = false;
        };

        const Reach &reach(const FunctionDeclNode &decl);

        // may it keep a function it is handed, and call it on a thread of its own
        bool may_start_a_thread(const FunctionDeclNode &decl);

        // what another thread may be running
        void settle_beside();

        // these, and everything a call from one of them comes to
        std::unordered_set<const FunctionDeclNode *> reached_from(const std::vector<const FunctionDeclNode *> &decls);

        void called(const FunctionCallExprNode &call, Running &into);

        // may a type no body of this run shows answer the requirement
        bool answered_unseen(const FunctionDeclNode &requirement) const;
        void by_types(const FunctionCallExprNode &call, Running &into);

        // what of the program's a type brings along, at any depth and behind any handle or borrow
        struct Brought
        {
            bool anything = false;
            std::vector<ValueType> callables;
            std::vector<const ComplexType *> interfaces;
            std::vector<const ComplexType *> types;
        };

        void collect_brought(const ValueType &type, Brought &into, std::vector<const ComplexType *> &seen);
        bool may_run(const FunctionDeclNode &decl, const Brought &brought);

        // the program's types its signature and its owner name
        const std::vector<const ComplexType *> &types_named_by(const FunctionDeclNode &decl);
        const std::vector<const FunctionDeclNode *> &those_run_by(const Node &call, const std::vector<ValueType> &types);

        void collect_ending(const ValueType &type, Ending &into, std::vector<const ComplexType *> &seen);

        const LiveBorrows::Questions &_ask;
        Runs _runs;
        Program _program;
        bool _threads = false;
        std::unordered_set<const FunctionDeclNode *> _beside;

        std::unordered_map<const ComplexType *, const FunctionDeclNode *> _destructors;
        std::unordered_map<const FunctionDeclNode *, Reach> _reach;
        std::unordered_set<const FunctionDeclNode *> _values;
        std::unordered_map<const FunctionDeclNode *, std::vector<const FunctionDeclNode *>> _run_by;
        std::unordered_map<const FunctionDeclNode *, std::vector<const ComplexType *>> _named_by;
        std::unordered_map<ValueType, Ending> _endings;
        std::unordered_map<const Node *, std::vector<const FunctionDeclNode *>> _called_back;
    };

    // can a call of this, and all it calls, reach a value of the program only through its arguments: no
    // static but a constant one, no function value, no interface, no C, no body nobody can read
    bool reads_only_its_arguments(const FunctionDeclNode &decl);
};

#endif
