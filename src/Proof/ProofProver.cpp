#include "Proof/ProofProver.h"

#include <fmt/core.h>

#include <algorithm>
#include <functional>
#include <utility>

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Term Term;
    typedef Proof::TermKind TermKind;

};

std::optional<uint64_t> Proof::Prover::cardinality(
    const Proof::Sort &sort,
    std::vector<Proof::datatype_id_t> &visiting
) const
{
    if (sort.is_bool()) {
        return 2;
    }

    if (sort.is_int()) {
        return sort.bits <= 8 ? std::optional<uint64_t>(uint64_t(1) << sort.bits) : std::nullopt;
    }

    // a datatype that reaches itself has no last value
    if (std::find(visiting.begin(), visiting.end(), sort.datatype) != visiting.end()) {
        return std::nullopt;
    }

    visiting.push_back(sort.datatype);

    uint64_t total = 0;
    bool finite = true;

    for (const Constructor &constructor : _store->datatype(sort.datatype).constructors) {
        uint64_t product = 1;

        for (const Sort &field : constructor.fields) {
            const std::optional<uint64_t> count = cardinality(field, visiting);

            if (!count.has_value() || product * *count > _limits.enumeration) {
                finite = false;
                break;
            }

            product *= *count;
        }

        if (!finite) {
            break;
        }

        total += product;
    }

    visiting.pop_back();

    return finite && total <= _limits.enumeration ? std::optional<uint64_t>(total) : std::nullopt;
}

std::vector<Proof::term_id_t> Proof::Prover::values_of(Proof::Sort sort)
{
    std::vector<term_id_t> values;

    if (sort.is_bool()) {
        return { _store->false_term(), _store->true_term() };
    }

    if (sort.is_int()) {
        for (uint64_t value = 0; value < (uint64_t(1) << sort.bits); value++) {
            values.push_back(_store->integer(value, sort));
        }

        return values;
    }

    const size_t constructors = _store->datatype(sort.datatype).constructors.size();

    for (size_t index = 0; index < constructors; index++) {
        const std::vector<Sort> fields = _store->datatype(sort.datatype).constructors[index].fields;
        std::vector<std::vector<term_id_t>> rows { {} };

        for (const Sort &field : fields) {
            std::vector<std::vector<term_id_t>> next;

            for (const auto &row : rows) {
                for (term_id_t value : values_of(field)) {
                    next.push_back(row);
                    next.back().push_back(value);
                }
            }

            rows = std::move(next);
        }

        for (auto &row : rows) {
            values.push_back(_store->ctor(sort.datatype, static_cast<uint32_t>(index), std::move(row)));
        }
    }

    return values;
}

std::vector<Proof::term_id_t> Proof::Prover::samples_of(Proof::Sort sort, size_t depth)
{
    if (sort.is_bool()) {
        return { _store->false_term(), _store->true_term() };
    }

    if (sort.is_int()) {
        // the edges of the range, where a wrap or a sign shows
        const uint64_t mask = sort.mask();
        const uint64_t top_bit = uint64_t(1) << (sort.bits - 1);
        std::vector<term_id_t> values;

        for (uint64_t value : { uint64_t(0), uint64_t(1), uint64_t(2), mask, mask - 1, top_bit, top_bit - 1 }) {
            const term_id_t term = _store->integer(value, sort);

            if (std::find(values.begin(), values.end(), term) == values.end()) {
                values.push_back(term);
            }
        }

        return values;
    }

    std::vector<term_id_t> values;
    const size_t constructors = _store->datatype(sort.datatype).constructors.size();

    for (size_t index = 0; index < constructors; index++) {
        const std::vector<Sort> fields = _store->datatype(sort.datatype).constructors[index].fields;

        if (!fields.empty() && depth == 0) {
            continue;
        }

        std::vector<std::vector<term_id_t>> rows { {} };

        for (const Sort &field : fields) {
            std::vector<std::vector<term_id_t>> next;

            for (const auto &row : rows) {
                for (term_id_t value : samples_of(field, depth - 1)) {
                    if (next.size() >= 8) {
                        break;
                    }

                    next.push_back(row);
                    next.back().push_back(value);
                }
            }

            rows = std::move(next);
        }

        for (auto &row : rows) {
            values.push_back(_store->ctor(sort.datatype, static_cast<uint32_t>(index), std::move(row)));
        }
    }

    return values;
}

std::string Proof::Prover::render(const Proof::Assignment &assignment) const
{
    std::string out;

    for (const auto &[variable, value] : assignment) {
        out += fmt::format("{}{} = {}", out.empty() ? "" : ", ", _store->render(variable), _store->render(value));
    }

    return out;
}

std::optional<bool> Proof::Prover::evaluate(
    const std::vector<Proof::term_id_t> &hypotheses,
    Proof::term_id_t goal,
    const Proof::Assignment &assignment,
    bool &premises_hold
)
{
    Substitution replace;

    for (const auto &[variable, value] : assignment) {
        replace.emplace(variable, value);
    }

    Context context(*_store, Context::Reads::t_definedness);
    size_t counted = 0;
    premises_hold = true;

    for (term_id_t hypothesis : hypotheses) {
        const Context::Reading reading = context.read(_store->substitute(hypothesis, replace));
        _spent += context.steps() - std::exchange(counted, context.steps());

        if (!reading.defined.has_value()) {
            return std::nullopt;
        }

        // a point where an operation is undefined is outside the claim, so it decides nothing
        if (!*reading.defined || reading.value == _store->false_term()) {
            premises_hold = false;
            return true;
        }

        if (reading.value != _store->true_term()) {
            return std::nullopt;
        }
    }

    const Context::Reading reading = context.read(_store->substitute(goal, replace));
    _spent += context.steps() - counted;

    if (!reading.defined.has_value()) {
        return std::nullopt;
    }

    if (!*reading.defined) {
        premises_hold = false;
        return true;
    }

    if (!_store->is_constant(reading.value)) {
        return std::nullopt;
    }

    return reading.value == _store->true_term();
}

Proof::Outcome Proof::Prover::refute(const std::vector<Proof::term_id_t> &hypotheses, Proof::term_id_t goal)
{
    std::vector<term_id_t> variables;

    for (term_id_t hypothesis : hypotheses) {
        _store->collect_variables(hypothesis, variables);
    }

    _store->collect_variables(goal, variables);

    // few enough values to try them all: a counterexample, if there is one, is among them
    uint64_t space = 1;
    bool enumerable = true;

    for (term_id_t variable : variables) {
        std::vector<datatype_id_t> visiting;
        const std::optional<uint64_t> count = cardinality(_store->at(variable).sort, visiting);

        if (!count.has_value() || *count == 0 || space * *count > _limits.enumeration) {
            enumerable = false;
            break;
        }

        space *= *count;
    }

    if (enumerable) {
        std::vector<std::vector<term_id_t>> choices;

        for (term_id_t variable : variables) {
            choices.push_back(values_of(_store->at(variable).sort));
        }

        Outcome outcome;
        outcome.vacuous = true;
        bool decided = true;

        each_assignment(variables, choices, [&](const Assignment &assignment) {
            bool premises_hold = true;
            const std::optional<bool> holds = evaluate(hypotheses, goal, assignment, premises_hold);

            if (!holds.has_value()) {
                decided = false;
                return false;
            }

            outcome.vacuous = outcome.vacuous && !premises_hold;

            if (!*holds) {
                outcome.refuted = true;
                outcome.detail = render(assignment);
                outcome.counterexample = assignment;
                return false;
            }

            return true;
        });

        if (decided) {
            outcome.vacuous = outcome.vacuous && !outcome.refuted && !hypotheses.empty();
            return outcome;
        }
    }

    Context context(*_store);

    for (term_id_t hypothesis : hypotheses) {
        context.assume(hypothesis);
    }

    Outcome outcome;
    outcome.vacuous = context.inconsistent();
    _spent = 0;

    // too many values to try them all: a sample of them
    const std::vector<std::vector<term_id_t>> choices = sample_choices(variables);

    if (choices.size() != variables.size()) {
        return outcome;
    }

    each_assignment(variables, choices, [&](const Assignment &assignment) {
        bool premises_hold = true;
        const std::optional<bool> holds = evaluate(hypotheses, goal, assignment, premises_hold);

        if (holds.has_value() && !*holds) {
            outcome = Outcome {};
            outcome.refuted = true;
            outcome.detail = render(assignment);
            outcome.counterexample = assignment;
            return false;
        }

        return _spent < _limits.steps;
    });

    return outcome;
}

void Proof::Prover::each_assignment(
    const std::vector<Proof::term_id_t> &variables,
    const std::vector<std::vector<Proof::term_id_t>> &choices,
    const std::function<bool(const Proof::Assignment &)> &visit
)
{
    std::vector<size_t> at(variables.size(), 0);

    while (true) {
        Assignment assignment;

        for (size_t i = 0; i < variables.size(); i++) {
            assignment.emplace_back(variables[i], choices[i][at[i]]);
        }

        if (!visit(assignment)) {
            return;
        }

        size_t digit = 0;

        while (digit < variables.size() && ++at[digit] == choices[digit].size()) {
            at[digit++] = 0;
        }

        if (digit == variables.size()) {
            return;
        }
    }
}

std::vector<std::vector<Proof::term_id_t>> Proof::Prover::sample_choices(const std::vector<Proof::term_id_t> &variables)
{
    std::vector<std::vector<term_id_t>> choices;
    uint64_t samples = 1;

    for (term_id_t variable : variables) {
        choices.push_back(samples_of(_store->at(variable).sort, 2));

        if (choices.back().empty()) {
            return {};
        }

        while (samples * choices.back().size() > _limits.samples && choices.back().size() > 1) {
            choices.back().pop_back();
        }

        samples *= choices.back().size();
    }

    return choices;
}

std::optional<Proof::Assignment> Proof::Prover::witness(const std::vector<Proof::term_id_t> &hypotheses)
{
    std::vector<term_id_t> variables;

    for (term_id_t hypothesis : hypotheses) {
        _store->collect_variables(hypothesis, variables);
    }

    const std::vector<std::vector<term_id_t>> choices = sample_choices(variables);

    if (choices.size() != variables.size()) {
        return std::nullopt;
    }

    std::optional<Assignment> found;
    _spent = 0;

    each_assignment(variables, choices, [&](const Assignment &assignment) {
        bool premises_hold = true;
        const std::optional<bool> holds = evaluate(hypotheses, _store->true_term(), assignment, premises_hold);

        if (holds.has_value() && premises_hold) {
            found = assignment;
            return false;
        }

        return _spent < _limits.steps;
    });

    return found;
}

std::optional<Proof::term_id_t> Proof::Prover::some_value(Proof::Sort sort)
{
    const std::vector<term_id_t> values = samples_of(sort, 1);
    return values.empty() ? std::nullopt : std::optional<term_id_t>(values.front());
}
