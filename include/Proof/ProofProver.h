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
    // a value for each variable, as (variable, value) pairs
    typedef std::vector<std::pair<term_id_t, term_id_t>> Assignment;

    struct Outcome
    {
        // values at which every hypothesis holds and the goal is false, named in `detail`
        bool refuted = false;
        std::string detail;
        Assignment counterexample;

        // no value made every hypothesis hold and every value was tried, or they contradict each other
        // outright. only ever a suspicion: the kernel decides it
        bool vacuous = false;
    };

    struct Limits
    {
        size_t enumeration = 1 << 16;
        size_t samples = 20000;

        // what a sample may cost in all, in steps of the evaluator: a loop run at a large value is most of it
        size_t steps = 2000000;
    };

    class Prover
    {
    public:
        explicit Prover(TermStore &store, Limits limits = {}) :
            _store(&store), _limits(limits)
        {};

        // values that break an obligation: every value where the variables are few enough, a sample
        // otherwise. the search for a counterexample only: that something holds is the kernel's to say
        Outcome refute(const std::vector<term_id_t> &hypotheses, term_id_t goal);

        // values that make every hypothesis true, when a few tried find some
        std::optional<Assignment> witness(const std::vector<term_id_t> &hypotheses);

        // a value of the sort, for a variable nothing constrains
        std::optional<term_id_t> some_value(Sort sort);

    private:
        // walks every assignment of `choices` to `variables`, stopping when `visit` answers false
        void each_assignment(
            const std::vector<term_id_t> &variables,
            const std::vector<std::vector<term_id_t>> &choices,
            const std::function<bool(const Assignment &)> &visit
        );

        // a few values of each variable's sort, no more than the sample limit in all. empty when a sort has none
        std::vector<std::vector<term_id_t>> sample_choices(const std::vector<term_id_t> &variables);

        // true, false, or unknown for one assignment of every variable
        std::optional<bool> evaluate(
            const std::vector<term_id_t> &hypotheses,
            term_id_t goal,
            const Assignment &assignment,
            bool &premises_hold
        );

        std::optional<uint64_t> cardinality(const Sort &sort, std::vector<datatype_id_t> &visiting) const;

        // by value: interning a value may move the table a sort read from a term lives in
        std::vector<term_id_t> values_of(Sort sort);
        std::vector<term_id_t> samples_of(Sort sort, size_t depth);
        std::string render(const Assignment &assignment) const;

        TermStore *_store;
        Limits _limits;

        // the steps the sample being walked has cost so far
        size_t _spent = 0;
    };
};

#endif
