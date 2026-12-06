#ifndef PROOFCONTEXT_H
#define PROOFCONTEXT_H

#pragma once

#include "Proof/ProofTerm.h"

#include <cstddef>
#include <unordered_map>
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
        explicit Context(TermStore &store) :
            _store(&store)
        {};

        // `fact` is a bool term, taken to hold or not to
        void assume(term_id_t fact, bool holds = true);

        void assume_equal(term_id_t a, term_id_t b);

        // equal ids afterwards mean equal values under every assumption made so far
        term_id_t normalize(term_id_t term);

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
        std::unordered_map<term_id_t, term_id_t> _parent;
        std::unordered_map<term_id_t, term_id_t> _normal;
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
    };
};

#endif
