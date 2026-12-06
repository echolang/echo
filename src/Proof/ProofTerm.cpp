#include "Proof/ProofTerm.h"

#include <fmt/core.h>

#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace
{
    const char *op_spelling(Proof::Op op)
    {
        switch (op) {
            case Proof::Op::t_add: return "+";
            case Proof::Op::t_sub: return "-";
            case Proof::Op::t_mul: return "*";
            case Proof::Op::t_neg: return "-";
            case Proof::Op::t_bit_and: return "&";
            case Proof::Op::t_bit_or: return "|";
            case Proof::Op::t_bit_xor: return "^";
            case Proof::Op::t_bit_not: return "~";
            case Proof::Op::t_div: return "/";
            case Proof::Op::t_rem: return "%";
            case Proof::Op::t_shl: return "<<";
            case Proof::Op::t_shr: return ">>";
            case Proof::Op::t_cast: return "as";
            case Proof::Op::t_eq: return "==";
            case Proof::Op::t_lt: return "<";
            case Proof::Op::t_le: return "<=";
            case Proof::Op::t_not: return "!";
            case Proof::Op::t_and: return "&&";
            case Proof::Op::t_or: return "||";
        }

        return "?";
    }

    // an operator's operands share the term's sort, except where the result is a different sort
    bool op_sorts_hold(
        const Proof::TermStore &store,
        Proof::Op op,
        const Proof::Sort &sort,
        const std::vector<Proof::term_id_t> &args
    )
    {
        const bool unary = op == Proof::Op::t_neg || op == Proof::Op::t_bit_not || op == Proof::Op::t_cast
            || op == Proof::Op::t_not;

        if (args.size() != (unary ? 1 : 2)) {
            return false;
        }

        const Proof::Sort first = store.at(args[0]).sort;
        const auto all_are = [&](const Proof::Sort &wanted) {
            return std::all_of(args.begin(), args.end(), [&](Proof::term_id_t arg) {
                return store.at(arg).sort == wanted;
            });
        };

        switch (op) {
            case Proof::Op::t_cast:
                return sort.is_int() && (first.is_int() || first.is_bool());

            case Proof::Op::t_eq:
                return sort.is_bool() && all_are(first);

            case Proof::Op::t_lt:
            case Proof::Op::t_le:
                return sort.is_bool() && first.is_int() && all_are(first);

            case Proof::Op::t_not:
            case Proof::Op::t_and:
            case Proof::Op::t_or:
                return sort.is_bool() && all_are(sort);

            default:
                return sort.is_int() && all_are(sort);
        }
    }
};

Proof::TermStore::TermStore()
{
    _false = boolean(false);
    _true = boolean(true);
}

Proof::datatype_id_t Proof::TermStore::add_datatype(Proof::Datatype datatype)
{
    _datatypes.push_back(std::move(datatype));
    return static_cast<datatype_id_t>(_datatypes.size() - 1);
}

Proof::function_id_t Proof::TermStore::declare_function(const std::string &name, Proof::Sort result, bool stops)
{
    Function function;
    function.name = name;
    function.result = result;
    function.stops = stops;

    _functions.push_back(std::move(function));
    return static_cast<function_id_t>(_functions.size() - 1);
}

bool Proof::TermStore::is_value(Proof::term_id_t id) const
{
    const Term &node = _terms[id];

    if (node.kind == TermKind::t_ctor) {
        return std::all_of(node.args.begin(), node.args.end(), [&](term_id_t arg) { return is_value(arg); });
    }

    return is_constant(id);
}

void Proof::TermStore::define_function(
    Proof::function_id_t id,
    std::vector<Proof::term_id_t> params,
    Proof::term_id_t body,
    bool recursive,
    uint32_t structural
)
{
    // a second definition would be a second equation for one symbol
    if (_functions[id].body != k_no_term) {
        throw std::logic_error(fmt::format("function '{}' is defined twice", _functions[id].name));
    }

    // an intrinsic is defined with its parameters alone
    if ((body != k_no_term && _terms[body].sort != _functions[id].result)
        || (recursive && structural != k_no_structural && structural >= params.size())
        || std::any_of(params.begin(), params.end(), [&](term_id_t param) { return _terms[param].kind != TermKind::t_var; })) {
        throw std::logic_error(fmt::format("function '{}' is defined ill-formed", _functions[id].name));
    }

    _functions[id].params = std::move(params);
    _functions[id].body = body;
    _functions[id].recursive = recursive;
    _functions[id].structural = structural;
}

Proof::term_id_t Proof::TermStore::intern(Proof::Term term)
{
    if (const auto found = _index.find(term); found != _index.end()) {
        return found->second;
    }

    const term_id_t id = static_cast<term_id_t>(_terms.size());
    _index.emplace(term, id);
    _terms.push_back(std::move(term));

    return id;
}

Proof::term_id_t Proof::TermStore::var(const std::string &name, Proof::Sort sort)
{
    auto found = _variable_ids.find(name);

    if (found == _variable_ids.end()) {
        _variable_names.push_back(name);
        found = _variable_ids.emplace(name, _variable_names.size() - 1).first;
    }

    return intern(Term { TermKind::t_var, sort, found->second, 0, {} });
}

Proof::term_id_t Proof::TermStore::field_variable(Proof::term_id_t subject, uint32_t constructor, uint32_t field)
{
    const term_id_t part = proj(subject, constructor, field);

    if (const auto found = _field_variables.find(part); found != _field_variables.end()) {
        return found->second;
    }

    // named for a reader, identified by the projection
    _variable_names.push_back(render(part));
    const term_id_t variable = intern(Term { TermKind::t_var, _terms[part].sort, _variable_names.size() - 1, 0, {} });
    _field_variables.emplace(part, variable);

    return variable;
}

Proof::term_id_t Proof::TermStore::integer(uint64_t value, Proof::Sort sort)
{
    assert(sort.is_int());
    return intern(Term { TermKind::t_int, sort, value & sort.mask(), 0, {} });
}

Proof::term_id_t Proof::TermStore::boolean(bool value)
{
    return intern(Term { TermKind::t_bool, Sort::boolean(), value ? uint64_t(1) : uint64_t(0), 0, {} });
}

Proof::term_id_t Proof::TermStore::ctor(
    Proof::datatype_id_t datatype,
    uint32_t index,
    std::vector<Proof::term_id_t> args
)
{
    assert(args.size() == _datatypes[datatype].constructors[index].fields.size());
    return intern(Term { TermKind::t_ctor, Sort::data(datatype), index, 0, std::move(args) });
}

Proof::term_id_t Proof::TermStore::proj(Proof::term_id_t subject, uint32_t constructor, uint32_t field)
{
    const Sort subject_sort = _terms[subject].sort;
    assert(subject_sort.is_data());

    const Sort sort = _datatypes[subject_sort.datatype].constructors[constructor].fields[field];
    return intern(Term { TermKind::t_proj, sort, field, constructor, { subject } });
}

Proof::term_id_t Proof::TermStore::app(Proof::function_id_t function, std::vector<Proof::term_id_t> args)
{
    // a call built before its callee's body, a self-call, is checked against it by the definition
    const Function &callee = _functions[function];

    if (callee.body != k_no_term
        && (args.size() != callee.params.size()
            || !std::equal(args.begin(), args.end(), callee.params.begin(), [&](term_id_t arg, term_id_t param) {
                return _terms[arg].sort == _terms[param].sort;
            }))) {
        throw std::logic_error(fmt::format("ill-sorted call to '{}'", callee.name));
    }

    return intern(Term { TermKind::t_app, _functions[function].result, function, 0, std::move(args) });
}

Proof::term_id_t Proof::TermStore::match(
    Proof::term_id_t subject,
    std::vector<Proof::term_id_t> arms,
    Proof::Sort sort
)
{
    assert(_terms[subject].sort.is_data());
    assert(arms.size() == _datatypes[_terms[subject].sort.datatype].constructors.size());

    std::vector<term_id_t> args;
    args.push_back(subject);
    args.insert(args.end(), arms.begin(), arms.end());

    return intern(Term { TermKind::t_match, sort, 0, 0, std::move(args) });
}

Proof::term_id_t Proof::TermStore::ite(
    Proof::term_id_t condition,
    Proof::term_id_t then_term,
    Proof::term_id_t else_term
)
{
    if (!_terms[condition].sort.is_bool() || _terms[then_term].sort != _terms[else_term].sort) {
        throw std::logic_error(fmt::format("ill-sorted if over '{}'", render(condition)));
    }

    return intern(Term { TermKind::t_ite, _terms[then_term].sort, 0, 0, { condition, then_term, else_term } });
}

Proof::term_id_t Proof::TermStore::op(Proof::Op op, Proof::Sort sort, std::vector<Proof::term_id_t> args)
{
    // a rule like "two different constants are unequal" is sound only over one sort
    if (!op_sorts_hold(*this, op, sort, args)) {
        throw std::logic_error(fmt::format("ill-sorted operator '{}'", op_spelling(op)));
    }

    return intern(Term { TermKind::t_op, sort, static_cast<uint64_t>(op), 0, std::move(args) });
}

Proof::term_id_t Proof::TermStore::unfold(const Proof::Function &function, const std::vector<Proof::term_id_t> &args)
{
    if (function.body == k_no_term) {
        return k_no_term;
    }

    if (function.recursive) {
        const bool unfolds = function.structural == k_no_structural
            ? std::all_of(args.begin(), args.end(), [&](term_id_t arg) { return is_value(arg); })
            : function.structural < args.size() && _terms[args[function.structural]].kind == TermKind::t_ctor;

        if (!unfolds) {
            return k_no_term;
        }
    }

    Substitution replace;

    for (size_t i = 0; i < function.params.size() && i < args.size(); i++) {
        replace.emplace(function.params[i], args[i]);
    }

    return substitute(function.body, replace);
}

Proof::term_id_t Proof::TermStore::substitute(Proof::term_id_t term, const Proof::Substitution &replace)
{
    Substitution done;
    return substitute(term, replace, done);
}

Proof::term_id_t Proof::TermStore::substitute(
    Proof::term_id_t term,
    const Proof::Substitution &replace,
    Proof::Substitution &done
)
{
    if (const auto found = replace.find(term); found != replace.end()) {
        return found->second;
    }

    if (const auto found = done.find(term); found != done.end()) {
        return found->second;
    }

    // copied, because interning below may move the table
    Term rebuilt = _terms[term];
    bool changed = false;

    for (term_id_t &arg : rebuilt.args) {
        const term_id_t next = substitute(arg, replace, done);
        changed = changed || next != arg;
        arg = next;
    }

    const term_id_t result = changed ? intern(std::move(rebuilt)) : term;
    done.emplace(term, result);

    return result;
}

void Proof::TermStore::collect_variables(Proof::term_id_t term, std::vector<Proof::term_id_t> &into) const
{
    std::unordered_set<term_id_t> seen;
    std::vector<term_id_t> pending { term };

    while (!pending.empty()) {
        const term_id_t current = pending.back();
        pending.pop_back();

        if (!seen.insert(current).second) {
            continue;
        }

        const Term &node = _terms[current];

        if (node.kind == TermKind::t_var && std::find(into.begin(), into.end(), current) == into.end()) {
            into.push_back(current);
        }

        for (auto arg = node.args.rbegin(); arg != node.args.rend(); ++arg) {
            pending.push_back(*arg);
        }
    }
}

bool Proof::TermStore::contains(Proof::term_id_t term, Proof::term_id_t part) const
{
    std::unordered_set<term_id_t> seen;
    std::vector<term_id_t> pending { term };

    while (!pending.empty()) {
        const term_id_t current = pending.back();
        pending.pop_back();

        if (current == part) {
            return true;
        }

        if (!seen.insert(current).second) {
            continue;
        }

        for (term_id_t arg : _terms[current].args) {
            pending.push_back(arg);
        }
    }

    return false;
}

bool Proof::TermStore::descends_into(term_id_t argument, term_id_t parameter) const
{
    size_t steps = 0;

    while (_terms[argument].kind == TermKind::t_proj) {
        argument = _terms[argument].args[0];
        steps++;
    }

    return steps > 0 && argument == parameter;
}

std::string Proof::TermStore::render(Proof::term_id_t term) const
{
    const Term &node = _terms[term];

    const auto list = [&](size_t from) {
        std::string out;

        for (size_t i = from; i < node.args.size(); i++) {
            out += (i == from ? "" : ", ") + render(node.args[i]);
        }

        return out;
    };

    switch (node.kind) {
        case TermKind::t_var:
            return variable_name(term);

        case TermKind::t_int: {
            if (!node.sort.is_signed) {
                return fmt::format("{}", node.value);
            }

            const uint64_t sign = uint64_t(1) << (node.sort.bits - 1);
            const bool negative = (node.value & sign) != 0;

            return negative
                ? fmt::format("-{}", ((~node.value) & node.sort.mask()) + 1)
                : fmt::format("{}", node.value);
        }

        case TermKind::t_bool:
            return node.value != 0 ? "true" : "false";

        case TermKind::t_ctor: {
            const Datatype &datatype = _datatypes[node.sort.datatype];
            const std::string name = datatype.constructors.size() == 1
                ? datatype.name
                : fmt::format("{}::{}", datatype.name, datatype.constructors[node.value].name);

            return node.args.empty() && datatype.constructors.size() > 1
                ? name
                : fmt::format("{}({})", name, list(0));
        }

        case TermKind::t_proj: {
            const Datatype &datatype = _datatypes[_terms[node.args[0]].sort.datatype];
            const Constructor &constructor = datatype.constructors[node.aux];
            const std::string field = node.value < constructor.field_names.size()
                ? constructor.field_names[node.value]
                : fmt::format("{}", node.value);

            return fmt::format("{}->{}", render(node.args[0]), field);
        }

        case TermKind::t_app:
            return fmt::format("{}({})", _functions[node.value].name, list(0));

        case TermKind::t_match:
            return fmt::format("match ({}) {{ ... }}", render(node.args[0]));

        case TermKind::t_ite:
            return fmt::format(
                "({} ? {} : {})", render(node.args[0]), render(node.args[1]), render(node.args[2]));

        case TermKind::t_op: {
            const Op op = static_cast<Op>(node.value);

            if (op == Op::t_cast) {
                return fmt::format("({} as {})", render(node.args[0]), spelling(node.sort));
            }

            if (node.args.size() == 1) {
                return fmt::format("{}{}", op_spelling(op), render(node.args[0]));
            }

            return fmt::format("({} {} {})", render(node.args[0]), op_spelling(op), render(node.args[1]));
        }
    }

    return "?";
}

std::string Proof::TermStore::spelling(const Proof::Sort &sort) const
{
    switch (sort.kind) {
        case SortKind::t_bool: return "bool";
        case SortKind::t_int: return fmt::format("{}int{}", sort.is_signed ? "" : "u", sort.bits);
        case SortKind::t_data: return _datatypes[sort.datatype].name;
    }

    return "?";
}
