#ifndef PROOFPROVER_H
#define PROOFPROVER_H

#pragma once

#include "Proof/ProofContext.h"
#include "Proof/ProofTerm.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Proof
{
    enum class Verdict
    {
        // holds at every value where each fact and the goal are defined and each fact holds
        t_proven,

        // false for the values in `detail`
        t_refuted,

        // neither shown nor refuted
        t_stuck
    };

    enum class StuckReason
    {
        t_none,

        // a goal nothing here reduces further, in `detail`
        t_goal,

        // more case splits than the limits allow
        t_split_limit,

        // unfolding ran out of fuel
        t_fuel
    };

    // a value for each variable, as (variable, value) pairs
    typedef std::vector<std::pair<term_id_t, term_id_t>> Assignment;

    struct Outcome
    {
        Verdict verdict = Verdict::t_stuck;
        StuckReason reason = StuckReason::t_none;
        std::string detail;

        // the hypotheses cannot all hold, so the goal was never tested
        bool vacuous = false;

        // the values `detail` names, when refuted
        Assignment counterexample;
    };

    struct Limits
    {
        size_t split_depth = 14;
        size_t leaves = 4096;
        size_t enumeration = 1 << 16;
        size_t samples = 20000;
    };

    class Prover
    {
    public:
        explicit Prover(TermStore &store, Limits limits = {}) :
            _store(&store), _limits(limits)
        {};

        // `goal` under the facts `context` already holds. never answers refuted
        Outcome prove(const Context &context, term_id_t goal);

        // a whole obligation: every value where the variables are few enough, a proof otherwise,
        // and a search for a counterexample when the proof is stuck
        Outcome discharge(const std::vector<term_id_t> &hypotheses, term_id_t goal);

        // values that make every hypothesis true, when a few tried find some
        std::optional<Assignment> witness(const std::vector<term_id_t> &hypotheses);

        // a value of the sort, for a variable nothing constrains
        std::optional<term_id_t> some_value(Sort sort);

    private:
        struct Split
        {
            enum class Kind
            {
                t_none,
                t_bool,
                t_data
            };

            Kind kind = Kind::t_none;
            term_id_t term = k_no_term;
        };

        Outcome decide(const std::vector<term_id_t> &hypotheses, term_id_t goal);

        // walks every assignment of `choices` to `variables`, stopping when `visit` answers false
        void each_assignment(
            const std::vector<term_id_t> &variables,
            const std::vector<std::vector<term_id_t>> &choices,
            const std::function<bool(const Assignment &)> &visit
        );

        // a few values of each variable's sort, no more than the sample limit in all. empty when a sort has none
        std::vector<std::vector<term_id_t>> sample_choices(const std::vector<term_id_t> &variables);

        bool prove_under(Context context, term_id_t goal, size_t depth, Outcome &stuck);
        Split find_split(Context &context, term_id_t goal);
        bool find_control_split(term_id_t term, std::vector<term_id_t> &seen, Split &out);
        bool find_atom_split(Context &context, term_id_t term, bool is_root, Split &out);

        // true, false, or unknown for one assignment of every variable
        std::optional<bool> evaluate(
            const std::vector<term_id_t> &hypotheses,
            term_id_t goal,
            const Assignment &assignment,
            bool &premises_hold
        );

        // every partial operation a ground term reaches on its path is defined, or nullopt when a
        // condition or an operand does not reduce to a value
        std::optional<bool> defined_at(
            Context &context,
            term_id_t term,
            std::unordered_map<term_id_t, std::optional<bool>> &known,
            size_t depth
        );

        std::optional<uint64_t> cardinality(const Sort &sort, std::vector<datatype_id_t> &visiting) const;

        // does a value of this datatype hold another of it, at any depth
        bool is_recursive(datatype_id_t datatype, std::vector<datatype_id_t> &visiting) const;
        // by value: interning a value may move the table a sort read from a term lives in
        std::vector<term_id_t> values_of(Sort sort);
        std::vector<term_id_t> samples_of(Sort sort, size_t depth);
        std::string render(const Assignment &assignment) const;

        TermStore *_store;
        Limits _limits;
        size_t _leaves = 0;

        // the splits taken to reach the current leaf, for a stuck report
        std::vector<term_id_t> _path;
    };
};

#endif
