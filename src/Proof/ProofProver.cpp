#include "Proof/ProofProver.h"

#include <fmt/core.h>

#include <algorithm>
#include <functional>

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Term Term;
    typedef Proof::TermKind TermKind;

    constexpr size_t k_max_definedness_depth = 4096;

    bool is_connective(const Term &term)
    {
        return term.is_op(Op::t_and) || term.is_op(Op::t_or) || term.is_op(Op::t_not);
    }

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

bool Proof::Prover::is_recursive(Proof::datatype_id_t datatype, std::vector<Proof::datatype_id_t> &visiting) const
{
    if (std::find(visiting.begin(), visiting.end(), datatype) != visiting.end()) {
        return true;
    }

    visiting.push_back(datatype);

    for (const Constructor &constructor : _store->datatype(datatype).constructors) {
        for (const Sort &field : constructor.fields) {
            if (field.is_data() && is_recursive(field.datatype, visiting)) {
                return true;
            }
        }
    }

    visiting.pop_back();

    return false;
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

    Context context(*_store);
    std::unordered_map<term_id_t, std::optional<bool>> known;
    premises_hold = true;

    // a point where an operation is undefined is outside the claim, so it decides nothing
    const auto outside = [&](term_id_t ground) -> std::optional<bool> {
        const std::optional<bool> defined = defined_at(context, ground, known, 0);
        return defined.has_value() ? std::optional<bool>(!*defined) : std::nullopt;
    };

    for (term_id_t hypothesis : hypotheses) {
        const term_id_t ground = _store->substitute(hypothesis, replace);
        const std::optional<bool> skipped = outside(ground);

        if (!skipped.has_value()) {
            return std::nullopt;
        }

        if (*skipped) {
            premises_hold = false;
            return true;
        }

        const term_id_t value = context.normalize(ground);

        if (value == _store->false_term()) {
            premises_hold = false;
            return true;
        }

        if (value != _store->true_term()) {
            return std::nullopt;
        }
    }

    const term_id_t ground = _store->substitute(goal, replace);
    const std::optional<bool> skipped = outside(ground);

    if (!skipped.has_value()) {
        return std::nullopt;
    }

    if (*skipped) {
        premises_hold = false;
        return true;
    }

    const term_id_t value = context.normalize(ground);

    if (!_store->is_constant(value)) {
        return std::nullopt;
    }

    return value == _store->true_term();
}

std::optional<bool> Proof::Prover::defined_at(
    Proof::Context &context,
    Proof::term_id_t term,
    std::unordered_map<Proof::term_id_t, std::optional<bool>> &known,
    size_t depth
)
{
    if (const auto found = known.find(term); found != known.end()) {
        return found->second;
    }

    if (depth > k_max_definedness_depth) {
        return std::nullopt;
    }

    // copied, because unfolding below may move the table
    const Term node = _store->at(term);

    // false once any part is undefined, nullopt while any is unknown
    const auto all_of = [&](const std::vector<term_id_t> &parts) -> std::optional<bool> {
        bool decided = true;

        for (term_id_t part : parts) {
            const std::optional<bool> defined = defined_at(context, part, known, depth + 1);

            if (defined.has_value() && !*defined) {
                return false;
            }

            decided = decided && defined.has_value();
        }

        return decided ? std::optional<bool>(true) : std::nullopt;
    };

    // the branch taken, or both when the condition is not a value
    const auto chosen = [&](term_id_t decider, std::optional<size_t> taken, const std::vector<term_id_t> &branches) {
        const std::optional<bool> decider_defined = defined_at(context, decider, known, depth + 1);

        if (decider_defined.has_value() && !*decider_defined) {
            return std::optional<bool>(false);
        }

        if (taken.has_value()) {
            const std::optional<bool> branch = defined_at(context, branches[*taken], known, depth + 1);
            return decider_defined.has_value() ? branch : (branch == false ? branch : std::nullopt);
        }

        const std::optional<bool> every = all_of(branches);
        return every == true && decider_defined.has_value() ? every : std::optional<bool>(std::nullopt);
    };

    std::optional<bool> result = true;

    switch (node.kind) {
        case TermKind::t_var:
        case TermKind::t_int:
        case TermKind::t_bool:
            break;

        case TermKind::t_ctor:
        case TermKind::t_proj:
            result = all_of(node.args);
            break;

        case TermKind::t_app: {
            result = all_of(node.args);
            const Function function = _store->function(static_cast<function_id_t>(node.value));

            if (result == false || function.body == k_no_term) {
                break;
            }

            std::vector<term_id_t> args;

            for (term_id_t arg : node.args) {
                args.push_back(context.normalize(arg));
            }

            // a recursive body is read only where it descends on a value, or is called on values alone
            const bool unfolds = !function.recursive
                || (function.structural == k_no_structural
                    ? std::all_of(args.begin(), args.end(), [&](term_id_t arg) { return _store->is_value(arg); })
                    : function.structural < args.size() && _store->at(args[function.structural]).kind == TermKind::t_ctor);

            if (!unfolds) {
                result = std::nullopt;
                break;
            }

            Substitution replace;

            for (size_t i = 0; i < function.params.size() && i < args.size(); i++) {
                replace.emplace(function.params[i], args[i]);
            }

            const std::optional<bool> body = defined_at(context, _store->substitute(function.body, replace), known, depth + 1);
            result = body == false ? body : (result.has_value() && body.has_value() ? body : std::nullopt);
            break;
        }

        case TermKind::t_ite: {
            const term_id_t condition = context.normalize(node.args[0]);
            const std::optional<size_t> taken = condition == _store->true_term() ? std::optional<size_t>(0)
                : condition == _store->false_term() ? std::optional<size_t>(1) : std::nullopt;

            result = chosen(node.args[0], taken, { node.args[1], node.args[2] });
            break;
        }

        case TermKind::t_match: {
            const term_id_t subject = context.normalize(node.args[0]);
            const Term &built = _store->at(subject);
            const std::optional<size_t> taken = built.kind == TermKind::t_ctor
                ? std::optional<size_t>(static_cast<size_t>(built.value)) : std::nullopt;

            result = chosen(node.args[0], taken, std::vector<term_id_t>(node.args.begin() + 1, node.args.end()));
            break;
        }

        case TermKind::t_op: {
            const Op op = static_cast<Op>(node.value);

            if (op == Op::t_and || op == Op::t_or) {
                // a side that is defined and decides the result on its own makes the whole defined
                const term_id_t decides = _store->boolean(op == Op::t_or);
                std::optional<bool> sides[2];
                bool any_unknown = false;

                for (size_t i = 0; i < 2; i++) {
                    sides[i] = defined_at(context, node.args[i], known, depth + 1);

                    if (sides[i] == true && context.normalize(node.args[i]) == decides) {
                        known.emplace(term, true);
                        return true;
                    }

                    any_unknown = any_unknown || !sides[i].has_value();
                }

                result = sides[0] == true && sides[1] == true ? std::optional<bool>(true)
                    : any_unknown ? std::nullopt : std::optional<bool>(false);
                break;
            }

            result = all_of(node.args);

            if (result != true || (op != Op::t_div && op != Op::t_rem && op != Op::t_shl && op != Op::t_shr)) {
                break;
            }

            const term_id_t left = context.normalize(node.args[0]);
            const term_id_t right = context.normalize(node.args[1]);

            if (!_store->is_constant(right)) {
                result = std::nullopt;
                break;
            }

            const Sort sort = node.sort;
            const Sort by = _store->at(right).sort;
            const uint64_t count = _store->at(right).value;

            if (op == Op::t_shl || op == Op::t_shr) {
                const bool negative = by.is_signed && (count & (uint64_t(1) << (by.bits - 1))) != 0;
                result = !negative && count < sort.bits;
                break;
            }

            if (count == 0) {
                result = false;
                break;
            }

            // the lowest value over -1 is one past the highest
            if (sort.is_signed && count == sort.mask()) {
                result = _store->is_constant(left)
                    ? std::optional<bool>(_store->at(left).value != (uint64_t(1) << (sort.bits - 1)))
                    : std::nullopt;
            }

            break;
        }
    }

    known.emplace(term, result);
    return result;
}

bool Proof::Prover::find_control_split(
    Proof::term_id_t term,
    std::vector<Proof::term_id_t> &seen,
    Proof::Prover::Split &out
)
{
    if (std::find(seen.begin(), seen.end(), term) != seen.end()) {
        return false;
    }

    seen.push_back(term);

    const Term node = _store->at(term);

    // what a branch is stuck on comes first, the deepest one first
    for (term_id_t arg : node.args) {
        if (find_control_split(arg, seen, out)) {
            return true;
        }
    }

    if (node.kind == TermKind::t_ite) {
        term_id_t condition = node.args[0];

        while (is_connective(_store->at(condition))) {
            condition = _store->at(condition).args[0];
        }

        out = Split { Split::Kind::t_bool, condition };
        return true;
    }

    if (node.kind == TermKind::t_match) {
        std::vector<datatype_id_t> visiting;

        // a recursive type is split by a proof's own `match`, never by search
        if (!is_recursive(_store->at(node.args[0]).sort.datatype, visiting)) {
            out = Split { Split::Kind::t_data, node.args[0] };
            return true;
        }
    }

    return false;
}

bool Proof::Prover::find_atom_split(
    Proof::Context &context,
    Proof::term_id_t term,
    bool is_root,
    Proof::Prover::Split &out
)
{
    const Term node = _store->at(term);

    if (_store->is_constant(term) || !node.sort.is_bool()) {
        return false;
    }

    if (is_connective(node) || (node.is_op(Op::t_eq) && _store->at(node.args[0]).sort.is_bool())) {
        for (term_id_t arg : node.args) {
            if (find_atom_split(context, arg, false, out)) {
                return true;
            }
        }

        return false;
    }

    // splitting on the goal itself proves nothing, and neither does splitting on what is already known
    if (is_root || _store->is_constant(context.normalize(term))) {
        return false;
    }

    out = Split { Split::Kind::t_bool, term };
    return true;
}

Proof::Prover::Split Proof::Prover::find_split(Proof::Context &context, Proof::term_id_t goal)
{
    Split split;
    std::vector<term_id_t> seen;
    const std::vector<term_id_t> facts = context.open_facts();

    if (find_control_split(goal, seen, split)) {
        return split;
    }

    for (term_id_t fact : facts) {
        if (find_control_split(fact, seen, split)) {
            return split;
        }
    }

    if (find_atom_split(context, goal, true, split)) {
        return split;
    }

    for (term_id_t fact : facts) {
        if (find_atom_split(context, fact, true, split)) {
            return split;
        }
    }

    return split;
}

bool Proof::Prover::prove_under(Proof::Context context, Proof::term_id_t goal, size_t depth, Proof::Outcome &stuck)
{
    if (context.inconsistent()) {
        return true;
    }

    const term_id_t reduced = context.normalize(goal);

    if (reduced == _store->true_term()) {
        return true;
    }

    const auto give_up = [&](StuckReason reason) {
        if (stuck.reason == StuckReason::t_none) {
            stuck.reason = reason;
            stuck.detail = _store->render(reduced);

            // a leaf that reduced to false is the splits that led there, none of which are contradicted
            if (reduced == _store->false_term() && !_path.empty()) {
                std::string assumed;

                for (term_id_t step : _path) {
                    assumed += (assumed.empty() ? "" : " and ") + _store->render(step);
                }

                stuck.detail = fmt::format("false where {}", assumed);
            }
        }

        return false;
    };

    if (context.out_of_fuel()) {
        return give_up(StuckReason::t_fuel);
    }

    if (depth >= _limits.split_depth || ++_leaves > _limits.leaves) {
        return give_up(StuckReason::t_split_limit);
    }

    const Split split = find_split(context, reduced);

    if (split.kind == Split::Kind::t_none) {
        return give_up(StuckReason::t_goal);
    }

    if (split.kind == Split::Kind::t_bool) {
        for (bool holds : { true, false }) {
            Context branch = context;
            branch.assume(split.term, holds);

            _path.push_back(holds ? split.term : _store->negate(split.term));
            const bool closed = prove_under(std::move(branch), reduced, depth + 1, stuck);
            _path.pop_back();

            if (!closed) {
                return false;
            }
        }

        return true;
    }

    const datatype_id_t datatype = _store->at(split.term).sort.datatype;
    const size_t constructors = _store->datatype(datatype).constructors.size();

    for (size_t index = 0; index < constructors; index++) {
        const size_t fields = _store->datatype(datatype).constructors[index].fields.size();
        std::vector<term_id_t> parts;

        for (size_t field = 0; field < fields; field++) {
            parts.push_back(_store->field_variable(split.term, static_cast<uint32_t>(index), static_cast<uint32_t>(field)));
        }

        const term_id_t shape = _store->ctor(datatype, static_cast<uint32_t>(index), std::move(parts));

        Context branch = context;
        branch.assume_equal(split.term, shape);

        _path.push_back(_store->eq(split.term, shape));
        const bool closed = prove_under(std::move(branch), reduced, depth + 1, stuck);
        _path.pop_back();

        if (!closed) {
            return false;
        }
    }

    return true;
}

Proof::Outcome Proof::Prover::prove(const Proof::Context &context, Proof::term_id_t goal)
{
    Outcome outcome;
    _leaves = 0;
    _path.clear();

    if (prove_under(context, goal, 0, outcome)) {
        outcome = Outcome {};
        outcome.verdict = Verdict::t_proven;
    }

    return outcome;
}

Proof::Outcome Proof::Prover::discharge(const std::vector<Proof::term_id_t> &hypotheses, Proof::term_id_t goal)
{
    return decide(hypotheses, goal);
}

Proof::Outcome Proof::Prover::decide(const std::vector<Proof::term_id_t> &hypotheses, Proof::term_id_t goal)
{
    std::vector<term_id_t> variables;

    for (term_id_t hypothesis : hypotheses) {
        _store->collect_variables(hypothesis, variables);
    }

    _store->collect_variables(goal, variables);

    // few enough values to try them all, which is an answer either way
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
        outcome.verdict = Verdict::t_proven;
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
                outcome.verdict = Verdict::t_refuted;
                outcome.detail = render(assignment);
                outcome.counterexample = assignment;
                return false;
            }

            return true;
        });

        if (decided) {
            outcome.vacuous = outcome.vacuous && outcome.verdict == Verdict::t_proven && !hypotheses.empty();
            return outcome;
        }
    }

    Context context(*_store);

    for (term_id_t hypothesis : hypotheses) {
        context.assume(hypothesis);
    }

    const bool vacuous = context.inconsistent();
    Outcome outcome = prove(context, goal);
    outcome.vacuous = vacuous;

    if (outcome.verdict == Verdict::t_proven) {
        return outcome;
    }

    // a value that breaks it turns "could not prove" into "is false"
    const std::vector<std::vector<term_id_t>> choices = sample_choices(variables);

    if (choices.size() != variables.size()) {
        return outcome;
    }

    each_assignment(variables, choices, [&](const Assignment &assignment) {
        bool premises_hold = true;
        const std::optional<bool> holds = evaluate(hypotheses, goal, assignment, premises_hold);

        if (holds.has_value() && !*holds) {
            outcome = Outcome {};
            outcome.verdict = Verdict::t_refuted;
            outcome.detail = render(assignment);
            outcome.counterexample = assignment;
            return false;
        }

        return true;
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

    each_assignment(variables, choices, [&](const Assignment &assignment) {
        bool premises_hold = true;
        const std::optional<bool> holds = evaluate(hypotheses, _store->true_term(), assignment, premises_hold);

        if (holds.has_value() && premises_hold) {
            found = assignment;
            return false;
        }

        return true;
    });

    return found;
}

std::optional<Proof::term_id_t> Proof::Prover::some_value(Proof::Sort sort)
{
    const std::vector<term_id_t> values = samples_of(sort, 1);
    return values.empty() ? std::nullopt : std::optional<term_id_t>(values.front());
}
