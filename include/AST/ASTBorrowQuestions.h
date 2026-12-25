#ifndef ASTBORROWQUESTIONS_H
#define ASTBORROWQUESTIONS_H

#pragma once

#include "AST/ASTLiveBorrows.h"
#include "AST/ASTValueType.h"

#include <cstddef>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

namespace AST
{
    class ComplexType;
    class ContainerModels;
    class FunctionDeclNode;
    class VarDeclNode;

    // who asks which storage a value names
    enum class BorrowReader
    {
        t_law,

        // the standard library's words own what they reach, and a weak handle asks before it reads
        t_program,
    };

    // what a function may write through one parameter: the whole value, or some of its fields
    struct ParamWrites
    {
        bool whole = false;
        std::set<size_t> fields;

        bool any() const { return whole || !fields.empty(); }
        bool covers(const ParamWrites &other) const;
        void add(const ParamWrites &other);
    };

    // **what a call writes, and which types borrow: the questions `AST::LiveBorrows` asks, answered for a
    // whole program.** it reads bodies and types, never a term, so a law and a check with no prover ask alike
    class BorrowQuestions
    {
    public:
        // `models` outlives this
        explicit BorrowQuestions(const ContainerModels &models) : _models(&models) {};

        BorrowQuestions(const BorrowQuestions &) = delete;
        BorrowQuestions &operator=(const BorrowQuestions &) = delete;

        // a borrow its callee may write through: one that may not be absent, of something not `const`
        static bool writes_through(const ValueType &type);

        // does this call write through its argument at `index`
        bool callee_writes(const FunctionDeclNode &callee, size_t index);

        // the parameters of `decl` it writes through, in order: each an extra result to a law
        const std::vector<const VarDeclNode *> &written_params(const FunctionDeclNode &decl);

        // **does this call change what it is lent, and which fields.** one per argument of `decl`, over its
        // body and every function it lends a parameter to, a cycle read at its least fixpoint
        const std::vector<ParamWrites> &param_writes(const FunctionDeclNode &decl);

        // does a value of this type name storage it does not own: a borrow, a view, a window, a cursor,
        // or a struct holding one
        bool borrows_storage(const ValueType &type, BorrowReader reader);

        // which storage a body's values name, and what is written while they are read
        LiveBorrows &live_borrows(BorrowReader reader);

    private:
        // `param_writes` as far as it got: a summary is settled once the pass that reached it changed nothing
        struct WriteSummary
        {
            std::vector<ParamWrites> params;
            bool settled = false;
            bool scanning = false;
            size_t pass = 0;
        };

        // what one reader was answered
        struct Read
        {
            std::unordered_map<const ComplexType *, bool> borrowing_types;
            std::optional<LiveBorrows> borrows;
        };

        Read &read_by(BorrowReader reader) { return reader == BorrowReader::t_program ? _program : _law; }

        ParamWrites writes_of_callee(const FunctionDeclNode &callee, size_t index);
        LentWrite lent_write(const FunctionDeclNode &callee, size_t index);
        LiveBorrows::Questions questions_of(BorrowReader reader);
        void scan_param_writes(const FunctionDeclNode &decl);

        const ContainerModels *_models;

        Read _law;
        Read _program;

        std::unordered_map<const FunctionDeclNode *, std::vector<const VarDeclNode *>> _written;
        std::unordered_map<const FunctionDeclNode *, WriteSummary> _write_summaries;
        std::vector<const FunctionDeclNode *> _write_round;
        size_t _write_pass = 0;
        size_t _write_depth = 0;
        bool _write_grew = false;
    };
};

#endif
