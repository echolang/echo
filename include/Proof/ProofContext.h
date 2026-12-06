#ifndef PROOFCONTEXT_H
#define PROOFCONTEXT_H

#pragma once

#include "Proof/ProofTerm.h"

#include <cstddef>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Proof
{
    // a set of facts, and the normal form of a term under them
    //
    // copied to open a branch: a case split assumes into the copy and the original is untouched
    class Context
    {
    public:
        // what an evaluation keeps besides the normal form
        enum class Reads : uint8_t
        {
            t_value,

            // whether every partial operation a ground term reaches on its path is defined. a point
            // where one is not is outside a claim, so it decides nothing
            t_definedness,
        };

        // a ground term's normal form, and whether it is defined: nullopt when a condition or an operand
        // does not reduce to a value, the term reaches itself, or it is past the depth bound
        struct Reading
        {
            term_id_t value = k_no_term;
            std::optional<bool> defined;
        };

        explicit Context(TermStore &store, Reads reads = Reads::t_value) :
            _store(&store), _reads(reads)
        {};

        // `fact` is a bool term, taken to hold or not to
        void assume(term_id_t fact, bool holds = true);

        void assume_equal(term_id_t a, term_id_t b);

        // equal ids afterwards mean equal values under every assumption made so far
        term_id_t normalize(term_id_t term);

        // a context that reads definedness only
        Reading read(term_id_t ground);

        // the assumed facts that still branch on something undecided, as they read now
        std::vector<term_id_t> open_facts();

        // the assumptions cannot all hold, so anything follows
        bool inconsistent() const { return _inconsistent; }

        bool out_of_fuel() const { return _fuel == 0 || _too_deep; }

        // what a caller assumed, as `assume` and `assume_equal` received it. nothing derived
        const std::vector<std::pair<term_id_t, term_id_t>> &assumed() const { return _assumed; }

    private:
        enum class Reach : uint8_t
        {
            t_none,
            t_weak,
            t_strict
        };

        struct OrderGraph
        {
            std::vector<term_id_t> nodes;
            std::vector<Reach> reach;

            int index_of(term_id_t term) const;
            Reach at(size_t from, size_t to) const { return reach[from * nodes.size() + to]; }
        };

        // a term the evaluator is reducing, waiting on a part. a step it hands on, a call's body or a
        // decided branch, is taken in the same frame
        struct Frame
        {
            // copied, because building terms may move the table
            Term node;

            // where this frame's entries start
            size_t entries = 0;

            // the parts read so far: each one's normal form, and whether it is defined
            std::vector<term_id_t> values;
            std::vector<std::optional<bool>> read;
        };

        // a term the evaluator entered, remembered with the result when its frame ends
        struct Entry
        {
            term_id_t term = k_no_term;

            // what its step read, before the steps after it
            std::optional<bool> defined = true;

            // reduce's root: neither looked up nor remembered, nor sent through find
            bool bare = false;
        };

        // what a frame does next: wait on a part, step to another term, or end with a value
        struct Step
        {
            enum class Kind : uint8_t
            {
                t_wait,
                t_tail,
                t_done,
            };

            Kind kind = Kind::t_done;
            term_id_t term = k_no_term;
            std::optional<bool> defined = true;
        };

        // one evaluator, its frames on the heap: the depth follows a loop's rounds at a sample value,
        // never the stack. `bare` is reduce's root
        Reading evaluate(term_id_t term, bool bare);
        std::optional<Reading> enter(term_id_t term, bool bare);
        Step advance(const std::optional<Reading> &arrived);

        // nullopt while the frame goes on, a reading once it has ended
        std::optional<Reading> step_to(term_id_t term, std::optional<bool> defined);
        std::optional<Reading> finish(term_id_t value, std::optional<bool> defined);

        term_id_t reduce(term_id_t term);

        term_id_t find(term_id_t term);

        term_id_t simplify(Op op, Sort sort, std::vector<term_id_t> args);
        term_id_t simplify_arithmetic(Op op, Sort sort, const std::vector<term_id_t> &args);
        term_id_t simplify_equal(term_id_t a, term_id_t b);
        term_id_t simplify_order(Op op, term_id_t a, term_id_t b);
        term_id_t simplify_partial(Op op, Sort sort, std::vector<term_id_t> args);

        void settle();
        bool merge(term_id_t a, term_id_t b);
        bool saturate_order();
        OrderGraph order_graph(Sort sort, const std::vector<term_id_t> &extra);

        TermStore *_store;
        Reads _reads;
        std::unordered_map<term_id_t, term_id_t> _parent;
        std::unordered_map<term_id_t, term_id_t> _normal;
        std::unordered_map<term_id_t, std::optional<bool>> _defined;
        std::vector<std::pair<term_id_t, term_id_t>> _facts;
        std::vector<std::pair<term_id_t, term_id_t>> _assumed;
        std::vector<std::pair<term_id_t, bool>> _order_facts;
        std::vector<std::pair<term_id_t, bool>> _shapes;
        std::vector<std::pair<term_id_t, term_id_t>> _distinct;
        bool _inconsistent = false;
        bool _too_deep = false;
        size_t _fuel = 200000;
        size_t _depth = 0;
        size_t _in_order = 0;

        // shared by a nested evaluation, which the order facts start, above the frames of the one it is inside
        std::vector<Frame> _frames;
        std::vector<Entry> _entries;

        // a ground term entered again while it is still open never ends: undefined-or-not is unknown at once
        std::unordered_set<term_id_t> _open;
    };
};

#endif
