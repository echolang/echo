#include "proof_smt.h"

#include "subprocess.h"

#include <fmt/core.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>

using Proof::Op;
using Proof::Sort;
using Proof::Term;
using Proof::TermKind;
using Proof::function_id_t;
using Proof::term_id_t;

namespace
{
    // `ECO_PROOF_SMT_TIMEOUT_MS` gives z3 longer on each query, for a deep run
    std::string prelude()
    {
        const char *timeout = std::getenv("ECO_PROOF_SMT_TIMEOUT_MS");

        return fmt::format(
            "(set-option :produce-models true)\n(set-option :timeout {})\n(set-option :smt.random_seed 0)\n(set-logic ALL)\n",
            timeout == nullptr ? "20000" : timeout
        );
    }

    std::string literal(uint64_t value, uint8_t bits)
    {
        return fmt::format("(_ bv{} {})", value, bits);
    }

    std::string all_of(const std::vector<std::string> &parts)
    {
        std::vector<std::string> kept;

        for (const std::string &part : parts) {
            if (part != "true") {
                kept.push_back(part);
            }
        }

        if (kept.empty()) {
            return "true";
        }

        if (kept.size() == 1) {
            return kept.front();
        }

        std::string out = "(and";

        for (const std::string &part : kept) {
            out += " " + part;
        }

        return out + ")";
    }

    std::string constructor_name(Proof::datatype_id_t datatype, uint64_t index)
    {
        return fmt::format("D{}_c{}", datatype, index);
    }

    // one s-expression from `at`, which is left after it
    std::string read_sexpr(const std::string &text, size_t &at)
    {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) {
            at++;
        }

        const size_t start = at;

        if (at < text.size() && text[at] == '(') {
            int depth = 0;

            for (; at < text.size(); at++) {
                depth += text[at] == '(' ? 1 : text[at] == ')' ? -1 : 0;

                if (depth == 0) {
                    at++;
                    break;
                }
            }

            return text.substr(start, at - start);
        }

        while (at < text.size() && !std::isspace(static_cast<unsigned char>(text[at])) && text[at] != ')') {
            at++;
        }

        return text.substr(start, at - start);
    }

    uint64_t bits_value(const std::string &token)
    {
        if (token.rfind("#x", 0) == 0) {
            return std::stoull(token.substr(2), nullptr, 16);
        }

        if (token.rfind("#b", 0) == 0) {
            return std::stoull(token.substr(2), nullptr, 2);
        }

        return 0;
    }

    std::filesystem::path scratch_file()
    {
        static std::atomic<unsigned> counter { 0 };

        static const auto started = std::chrono::steady_clock::now().time_since_epoch().count();

        return std::filesystem::temp_directory_path()
            / fmt::format("eco_proof_smt_{}_{}.smt2", started, counter++);
    }
};

void EchoTests::SmtEncoder::begin()
{
    _vars.clear();
    _named.clear();
    _named_def.clear();
    _functions.clear();
    _emitted.clear();
    _param_sorts.clear();
    _defs.clear();
    _recursive = false;
}

std::string EchoTests::SmtEncoder::sort(const Proof::Sort &of) const
{
    switch (of.kind) {
        case Proof::SortKind::t_bool:
            return "Bool";
        case Proof::SortKind::t_int:
            return fmt::format("(_ BitVec {})", of.bits);
        case Proof::SortKind::t_data:
            return fmt::format("D{}", of.datatype);
    }

    throw std::runtime_error("a sort of no kind");
}

std::string EchoTests::SmtEncoder::value(Proof::term_id_t term)
{
    return expr(term, nullptr);
}

std::string EchoTests::SmtEncoder::defined(Proof::term_id_t term)
{
    return def(term, nullptr);
}

std::string EchoTests::SmtEncoder::expr(Proof::term_id_t term, const Bound *bound)
{
    if (bound != nullptr && bound->count(term) != 0) {
        return bound->at(term);
    }

    const Term &node = _store->at(term);

    switch (node.kind) {
        case TermKind::t_int:
            return literal(node.value, node.sort.bits);

        case TermKind::t_bool:
            return node.value != 0 ? "true" : "false";

        case TermKind::t_var: {
            _vars.insert(term);
            return fmt::format("v{}", term);
        }

        default:
            break;
    }

    if (bound != nullptr) {
        return build_expr(term, bound);
    }

    // named children first, by an explicit stack: a term can be thousands of levels deep
    for (std::vector<std::pair<term_id_t, bool>> pending { { term, false } }; !pending.empty();) {
        const auto [current, ready] = pending.back();
        pending.pop_back();
        const Term &at = _store->at(current);

        if (_named.count(current) != 0 || at.kind == TermKind::t_var || at.kind == TermKind::t_int || at.kind == TermKind::t_bool) {
            continue;
        }

        if (!ready) {
            pending.push_back({ current, true });

            for (term_id_t arg : std::vector<term_id_t>(at.args)) {
                pending.push_back({ arg, false });
            }

            continue;
        }

        const std::string body = build_expr(current, nullptr);
        _named.insert(current);
        _defs += fmt::format("(define-fun t{} () {} {})\n", current, sort(_store->at(current).sort), body);
    }

    return fmt::format("t{}", term);
}

std::string EchoTests::SmtEncoder::build_expr(Proof::term_id_t term, const Bound *bound)
{
    const Term node = _store->at(term);
    std::vector<std::string> args;

    for (term_id_t arg : node.args) {
        args.push_back(expr(arg, bound));
    }

    const auto applied = [&](const std::string &head) {
        std::string out = "(" + head;

        for (const std::string &arg : args) {
            out += " " + arg;
        }

        return out + ")";
    };

    switch (node.kind) {
        case TermKind::t_ctor: {
            const std::string name = constructor_name(node.sort.datatype, node.value);
            return args.empty() ? name : applied(name);
        }

        case TermKind::t_proj: {
            const Proof::datatype_id_t datatype = _store->at(node.args[0]).sort.datatype;
            return fmt::format("({}_f{} {})", constructor_name(datatype, node.aux), node.value, args[0]);
        }

        case TermKind::t_app: {
            const function_id_t function = static_cast<function_id_t>(node.value);

            if (std::find(_functions.begin(), _functions.end(), function) == _functions.end()) {
                _functions.push_back(function);
            }

            if (_store->function(function).body == Proof::k_no_term && _param_sorts.count(function) == 0) {
                std::vector<Sort> sorts;

                for (term_id_t arg : node.args) {
                    sorts.push_back(_store->at(arg).sort);
                }

                _param_sorts.emplace(function, std::move(sorts));
            }

            return args.empty() ? fmt::format("f{}", function) : applied(fmt::format("f{}", function));
        }

        case TermKind::t_match: {
            const Proof::datatype_id_t datatype = _store->at(node.args[0]).sort.datatype;
            std::string out = args.back();

            for (size_t arm = args.size() - 2; arm >= 1; arm--) {
                out = fmt::format(
                    "(ite ((_ is {}) {}) {} {})",
                    constructor_name(datatype, arm - 1), args[0], args[arm], out
                );
            }

            return out;
        }

        case TermKind::t_ite:
            return fmt::format("(ite {} {} {})", args[0], args[1], args[2]);

        case TermKind::t_op:
            break;

        default:
            throw std::runtime_error(fmt::format("no encoding for '{}'", _store->render(term)));
    }

    const Op op = static_cast<Op>(node.value);
    const Sort operand = node.args.empty() ? node.sort : _store->at(node.args[0]).sort;

    // a count is brought to the shifted width. the definedness below keeps it below that width
    const auto count = [&]() {
        const Sort by = _store->at(node.args[1]).sort;

        if (by.bits == node.sort.bits) {
            return args[1];
        }

        return by.bits > node.sort.bits
            ? fmt::format("((_ extract {} 0) {})", node.sort.bits - 1, args[1])
            : fmt::format("((_ zero_extend {}) {})", node.sort.bits - by.bits, args[1]);
    };

    switch (op) {
        case Op::t_add: return applied("bvadd");
        case Op::t_sub: return applied("bvsub");
        case Op::t_mul: return applied("bvmul");
        case Op::t_neg: return applied("bvneg");
        case Op::t_bit_and: return applied("bvand");
        case Op::t_bit_or: return applied("bvor");
        case Op::t_bit_xor: return applied("bvxor");
        case Op::t_bit_not: return applied("bvnot");
        case Op::t_div: return applied(node.sort.is_signed ? "bvsdiv" : "bvudiv");
        case Op::t_rem: return applied(node.sort.is_signed ? "bvsrem" : "bvurem");
        case Op::t_shl: return fmt::format("(bvshl {} {})", args[0], count());
        case Op::t_shr: return fmt::format("({} {} {})", node.sort.is_signed ? "bvashr" : "bvlshr", args[0], count());
        case Op::t_eq: return applied("=");
        case Op::t_lt: return applied(operand.is_signed ? "bvslt" : "bvult");
        case Op::t_le: return applied(operand.is_signed ? "bvsle" : "bvule");
        case Op::t_not: return applied("not");
        case Op::t_and: return applied("and");
        case Op::t_or: return applied("or");

        case Op::t_cast: {
            if (!node.sort.is_int()) {
                break;
            }

            if (operand.is_bool()) {
                return fmt::format("(ite {} {} {})", args[0], literal(1, node.sort.bits), literal(0, node.sort.bits));
            }

            if (!operand.is_int()) {
                break;
            }

            // widening reads the source's sign, narrowing keeps the low bits
            if (node.sort.bits > operand.bits) {
                return fmt::format(
                    "((_ {} {}) {})",
                    operand.is_signed ? "sign_extend" : "zero_extend", node.sort.bits - operand.bits, args[0]
                );
            }

            if (node.sort.bits < operand.bits) {
                return fmt::format("((_ extract {} 0) {})", node.sort.bits - 1, args[0]);
            }

            return args[0];
        }
    }

    throw std::runtime_error(fmt::format("no encoding for '{}'", _store->render(term)));
}

std::string EchoTests::SmtEncoder::def(Proof::term_id_t term, const Bound *bound)
{
    const Term &node = _store->at(term);

    if (node.args.empty() && node.kind != TermKind::t_app) {
        return "true";
    }

    if (bound != nullptr && _def_names != nullptr && _def_names->count(term) != 0) {
        return _def_names->at(term);
    }

    if (bound != nullptr) {
        return build_def(term, bound);
    }

    // the values first, then each part's definedness after its children's
    expr(term, nullptr);

    for (std::vector<std::pair<term_id_t, bool>> pending { { term, false } }; !pending.empty();) {
        const auto [current, ready] = pending.back();
        pending.pop_back();
        const Term &at = _store->at(current);

        if (_named_def.count(current) != 0 || (at.args.empty() && at.kind != TermKind::t_app)) {
            continue;
        }

        if (!ready) {
            pending.push_back({ current, true });

            for (term_id_t arg : std::vector<term_id_t>(at.args)) {
                pending.push_back({ arg, false });
            }

            continue;
        }

        const std::string body = build_def(current, nullptr);
        _named_def.insert(current);
        _defs += fmt::format("(define-fun e{} () Bool {})\n", current, body);
    }

    return fmt::format("e{}", term);
}

std::string EchoTests::SmtEncoder::build_def(Proof::term_id_t term, const Bound *bound)
{
    const Term node = _store->at(term);
    std::vector<std::string> parts;

    for (term_id_t arg : node.args) {
        parts.push_back(def(arg, bound));
    }

    const auto value_of = [&](size_t index) { return expr(node.args[index], bound); };

    switch (node.kind) {
        case TermKind::t_app: {
            const Proof::Function &function = _store->function(static_cast<function_id_t>(node.value));

            if (function.body != Proof::k_no_term) {
                std::string call = fmt::format("(d{}", node.value);

                for (size_t i = 0; i < node.args.size(); i++) {
                    call += " " + value_of(i);
                }

                parts.push_back(node.args.empty() ? fmt::format("d{}", node.value) : call + ")");
            }

            return all_of(parts);
        }

        case TermKind::t_match: {
            const Proof::datatype_id_t datatype = _store->at(node.args[0]).sort.datatype;
            std::vector<std::string> guarded { parts[0] };

            for (size_t arm = 1; arm < node.args.size(); arm++) {
                guarded.push_back(fmt::format(
                    "(=> ((_ is {}) {}) {})",
                    constructor_name(datatype, arm - 1), value_of(0), parts[arm])
                );
            }

            return all_of(guarded);
        }

        case TermKind::t_ite:
            return all_of({
                parts[0],
                fmt::format("(=> {} {})", value_of(0), parts[1]),
                fmt::format("(=> (not {}) {})", value_of(0), parts[2]),
            });

        case TermKind::t_op:
            break;

        default:
            return all_of(parts);
    }

    const Op op = static_cast<Op>(node.value);

    switch (op) {
        case Op::t_and:
        case Op::t_or: {
            // a side that is defined and decides the result on its own
            const auto decides = [&](size_t index) {
                return op == Op::t_and ? "(not " + value_of(index) + ")" : value_of(index);
            };

            return fmt::format(
                "(or {} (and {} {}) (and {} {}))",
                all_of({ parts[0], parts[1] }), parts[0], decides(0), parts[1], decides(1)
            );
        }

        case Op::t_div:
        case Op::t_rem: {
            const Sort sort = node.sort;
            parts.push_back(fmt::format("(not (= {} {}))", value_of(1), literal(0, sort.bits)));

            if (sort.is_signed) {
                parts.push_back(fmt::format(
                    "(not (and (= {} {}) (= {} {})))",
                    value_of(0), literal(uint64_t(1) << (sort.bits - 1), sort.bits), value_of(1), literal(sort.mask(), sort.bits))
                );
            }

            return all_of(parts);
        }

        case Op::t_shl:
        case Op::t_shr: {
            const Sort by = _store->at(node.args[1]).sort;

            if (by.is_signed) {
                parts.push_back(fmt::format("(bvsge {} {})", value_of(1), literal(0, by.bits)));
            }

            parts.push_back(fmt::format("(bvult {} {})", value_of(1), literal(node.sort.bits, by.bits)));
            return all_of(parts);
        }

        default:
            return all_of(parts);
    }
}

void EchoTests::SmtEncoder::emit_function(
    Proof::function_id_t function,
    std::set<Proof::function_id_t> &active,
    std::string &out
)
{
    if (_emitted.count(function) != 0 || active.count(function) != 0) {
        return;
    }

    const Proof::Function &declared = _store->function(function);

    if (declared.body == Proof::k_no_term) {
        std::string params;

        for (const Sort &param : _param_sorts[function]) {
            params += (params.empty() ? "" : " ") + sort(param);
        }

        out += fmt::format("(declare-fun f{} ({}) {})\n", function, params, sort(declared.result));
        _emitted.insert(function);
        return;
    }

    active.insert(function);

    // what the body calls is declared before it
    std::vector<term_id_t> pending { declared.body };
    std::set<term_id_t> seen;
    bool calls_itself = false;

    while (!pending.empty()) {
        const term_id_t current = pending.back();
        pending.pop_back();

        if (!seen.insert(current).second) {
            continue;
        }

        const Term &node = _store->at(current);

        if (node.kind == TermKind::t_app) {
            const function_id_t callee = static_cast<function_id_t>(node.value);

            if (callee == function) {
                calls_itself = true;
            }
            else if (active.count(callee) != 0) {
                throw std::runtime_error(fmt::format(
                    "'{}' and '{}' call each other",
                    declared.name, _store->function(callee).name)
                );
            }
            else if (_store->function(callee).body != Proof::k_no_term) {
                emit_function(callee, active, out);
            }
        }

        for (term_id_t arg : node.args) {
            pending.push_back(arg);
        }
    }

    Bound bound;
    std::string params;

    for (term_id_t param : declared.params) {
        bound.emplace(param, fmt::format("p{}", param));
        params += fmt::format("{}(p{} {})", params.empty() ? "" : " ", param, sort(_store->at(param).sort));
    }

    const std::string body = let_body(declared.body, bound, false);
    const std::string body_defined = let_body(declared.body, bound, true);

    // a bodyless callee met only now
    for (size_t i = 0; i < _functions.size(); i++) {
        if (_store->function(_functions[i]).body == Proof::k_no_term) {
            emit_function(_functions[i], active, out);
        }
    }

    if (calls_itself || declared.recursive) {
        _recursive = true;
        out += fmt::format(
            "(define-funs-rec ((f{0} ({1}) {2}) (d{0} ({1}) Bool)) ({3} {4}))\n",
            function, params, sort(declared.result), body, body_defined
        );
    }
    else {
        out += fmt::format("(define-fun f{0} ({1}) {2} {3})\n", function, params, sort(declared.result), body);
        out += fmt::format("(define-fun d{0} ({1}) Bool {2})\n", function, params, body_defined);
    }

    active.erase(function);
    _emitted.insert(function);
}

std::string EchoTests::SmtEncoder::let_body(Proof::term_id_t root, const Bound &params, bool defined)
{
    // every computed subterm, children first
    std::vector<term_id_t> order;
    std::set<term_id_t> seen;

    const auto visit = [&](term_id_t term, const auto &self) -> void {
        const Term &node = _store->at(term);

        if (node.kind == TermKind::t_var || node.kind == TermKind::t_int || node.kind == TermKind::t_bool
            || !seen.insert(term).second) {
            return;
        }

        for (term_id_t arg : std::vector<term_id_t>(node.args)) {
            self(arg, self);
        }

        order.push_back(term);
    };

    visit(root, visit);

    Bound names = params;
    std::string out;
    std::string closers;

    for (term_id_t term : order) {
        const std::string text = build_expr(term, &names);
        out += fmt::format("(let ((b{} {})) ", term, text);
        names.emplace(term, fmt::format("b{}", term));
        closers += ")";
    }

    if (!defined) {
        return out + expr(root, &names) + closers;
    }

    Bound def_names;
    _def_names = &def_names;

    for (term_id_t term : order) {
        const std::string text = build_def(term, &names);
        out += fmt::format("(let ((c{} {})) ", term, text);
        def_names.emplace(term, fmt::format("c{}", term));
        closers += ")";
    }

    const std::string result = def(root, &names);
    _def_names = nullptr;

    return out + result + closers;
}

std::string EchoTests::SmtEncoder::datatypes() const
{
    // every datatype a named sort reaches, declared together so fields may name each other
    std::vector<Proof::datatype_id_t> reached;

    const auto reach = [&](const Sort &of, const auto &self) -> void {
        if (!of.is_data() || std::find(reached.begin(), reached.end(), of.datatype) != reached.end()) {
            return;
        }

        reached.push_back(of.datatype);

        for (const Proof::Constructor &constructor : _store->datatype(of.datatype).constructors) {
            for (const Sort &field : constructor.fields) {
                self(field, self);
            }
        }
    };

    for (term_id_t var : _vars) {
        reach(_store->at(var).sort, reach);
    }

    for (term_id_t term : _named) {
        const Term &node = _store->at(term);
        reach(node.sort, reach);

        for (term_id_t arg : node.args) {
            reach(_store->at(arg).sort, reach);
        }
    }

    for (function_id_t function : _functions) {
        const Proof::Function &declared = _store->function(function);
        reach(declared.result, reach);

        for (term_id_t param : declared.params) {
            reach(_store->at(param).sort, reach);
        }

        if (declared.body != Proof::k_no_term) {
            std::vector<term_id_t> pending { declared.body };
            std::set<term_id_t> seen;

            while (!pending.empty()) {
                const term_id_t current = pending.back();
                pending.pop_back();

                if (seen.insert(current).second) {
                    reach(_store->at(current).sort, reach);
                    pending.insert(pending.end(), _store->at(current).args.begin(), _store->at(current).args.end());
                }
            }
        }
    }

    for (const auto &[function, sorts] : _param_sorts) {
        for (const Sort &param : sorts) {
            reach(param, reach);
        }
    }

    if (reached.empty()) {
        return "";
    }

    std::string names;
    std::string bodies;

    for (Proof::datatype_id_t datatype : reached) {
        names += fmt::format("(D{} 0) ", datatype);
        bodies += "(";

        const auto &constructors = _store->datatype(datatype).constructors;

        for (size_t index = 0; index < constructors.size(); index++) {
            bodies += "(" + constructor_name(datatype, index);

            for (size_t field = 0; field < constructors[index].fields.size(); field++) {
                bodies += fmt::format(
                    " ({}_f{} {})",
                    constructor_name(datatype, index), field, sort(constructors[index].fields[field])
                );
            }

            bodies += ") ";
        }

        bodies += ") ";
    }

    return fmt::format("(declare-datatypes ({}) ({}))\n", names, bodies);
}

std::string EchoTests::SmtEncoder::query(const std::vector<std::string> &assertions)
{
    std::string functions;
    std::set<function_id_t> active;

    for (size_t i = 0; i < _functions.size(); i++) {
        emit_function(_functions[i], active, functions);
    }

    std::string out = "(push)\n" + datatypes();

    for (term_id_t var : _vars) {
        out += fmt::format("(declare-const v{} {})\n", var, sort(_store->at(var).sort));
    }

    out += functions + _defs;

    for (const std::string &assertion : assertions) {
        out += "(assert " + assertion + ")\n";
    }

    return out;
}

std::string EchoTests::SmtEncoder::pretty_data(const std::string &value) const
{
    // `(D3_c1 D3_c0)` reads as `Nat::succ(Nat::zero)`, a field's bits as an unsigned number
    std::string out;
    size_t at = 0;

    while (at < value.size()) {
        const char c = value[at];

        if (c == 'D' && at + 1 < value.size() && std::isdigit(static_cast<unsigned char>(value[at + 1]))) {
            size_t end = at + 1;

            while (end < value.size() && (std::isalnum(static_cast<unsigned char>(value[end])) || value[end] == '_')) {
                end++;
            }

            const std::string token = value.substr(at, end - at);
            const size_t split = token.find("_c");
            const auto datatype = static_cast<Proof::datatype_id_t>(std::stoul(token.substr(1, split - 1)));
            const size_t index = std::stoul(token.substr(split + 2));
            const Proof::Datatype &declared = _store->datatype(datatype);

            out += declared.name + "::" + declared.constructors[index].name;
            at = end;
        }
        else if (c == '#') {
            size_t end = at;

            while (end < value.size() && !std::isspace(static_cast<unsigned char>(value[end])) && value[end] != ')') {
                end++;
            }

            out += fmt::format("{}", bits_value(value.substr(at, end - at)));
            at = end;
        }
        else {
            out += c;
            at++;
        }
    }

    return out;
}

std::string EchoTests::SmtEncoder::read_model(const std::string &model) const
{
    std::string out;

    for (term_id_t var : _vars) {
        const std::string head = fmt::format("(define-fun v{} ()", var);
        size_t at = model.find(head);

        if (at == std::string::npos) {
            continue;
        }

        at += head.size();
        read_sexpr(model, at);
        std::string value = read_sexpr(model, at);
        const Sort of = _store->at(var).sort;

        if (of.is_data()) {
            value = pretty_data(value);
        }
        else if (of.is_int() && (value.rfind("#x", 0) == 0 || value.rfind("#b", 0) == 0)) {
            const uint64_t bits = bits_value(value);

            value = of.is_signed && of.bits < 64 && (bits >> (of.bits - 1)) != 0
                ? fmt::format("{}", static_cast<int64_t>(bits | ~of.mask()))
                : of.is_signed ? fmt::format("{}", static_cast<int64_t>(bits)) : fmt::format("{}", bits);
        }

        out += fmt::format("{}{} = {}", out.empty() ? "" : ", ", _store->render(var), value);
    }

    return out;
}

std::string EchoTests::z3_version()
{
    const ProcessResult result = run_process({ "z3", "--version" }, 10000);

    if (result.exit_code != 0 || result.output.rfind("Z3", 0) != 0) {
        return "";
    }

    return result.output.substr(0, result.output.find('\n'));
}

std::vector<std::string> EchoTests::run_z3(const std::vector<SmtQuery> &queries)
{
    std::vector<std::string> answers(queries.size());
    std::vector<size_t> pending;

    for (size_t i = 0; i < queries.size(); i++) {
        pending.push_back(i);
    }

    // z3 sometimes dies mid-session: the rest of its chunk goes to a fresh process
    while (!pending.empty()) {
        const size_t jobs = std::max<size_t>(1, std::min<size_t>(std::thread::hardware_concurrency(), 12));
        const size_t chunk = std::max<size_t>(64, (pending.size() + jobs - 1) / jobs);
        std::vector<std::filesystem::path> inputs;
        std::vector<std::vector<size_t>> members;
        std::string command;

        for (size_t first = 0; first < pending.size(); first += chunk) {
            const std::filesystem::path path = scratch_file();
            std::ofstream file(path);
            file << prelude();
            members.emplace_back();

            for (size_t at = first; at < std::min(pending.size(), first + chunk); at++) {
                const size_t i = pending[at];
                file << queries[i].text << fmt::format("(echo \"q{}\")\n(check-sat)\n(pop)\n", i);
                members.back().push_back(i);
            }

            inputs.push_back(path);
            command += fmt::format("(z3 -smt2 {0} > {0}.out 2>&1; echo \"exit $?\" >> {0}.out) & ", quoted(path));
        }

        run_capturing(command + "wait", 0);
        std::vector<size_t> unanswered;

        for (size_t index = 0; index < inputs.size(); index++) {
            const std::filesystem::path &path = inputs[index];
            std::ifstream file(path.string() + ".out");
            std::string line;
            std::string pending_error;
            std::string last;
            size_t current = SIZE_MAX;

            while (std::getline(file, line)) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }

                if (line.size() > 1 && line[0] == 'q' && std::isdigit(static_cast<unsigned char>(line[1]))) {
                    current = std::stoull(line.substr(1));

                    if (!pending_error.empty()) {
                        answers[current] = "error: " + pending_error;
                        pending_error.clear();
                    }
                }
                else if (line == "sat" || line == "unsat" || line == "unknown") {
                    if (current != SIZE_MAX && answers[current].empty()) {
                        answers[current] = line;
                    }
                }
                else if (line.rfind("exit ", 0) == 0) {
                    last = line;
                }
                else if (!line.empty()) {
                    pending_error += line + " ";
                }
            }

            file.close();
            std::filesystem::remove(path);
            std::filesystem::remove(path.string() + ".out");

            for (size_t i : members[index]) {
                if (!answers[i].empty()) {
                    continue;
                }

                if (i == members[index].front()) {
                    answers[i] = fmt::format("error: z3 stopped on this query ({}) {}", last, pending_error);
                }
                else {
                    unanswered.push_back(i);
                }
            }
        }

        pending = std::move(unanswered);
    }

    return answers;
}

std::string EchoTests::z3_model(const std::string &text)
{
    const std::filesystem::path path = scratch_file();

    {
        std::ofstream file(path);
        file << prelude() << text << "(check-sat)\n(get-model)\n(pop)\n";
    }

    const ProcessResult result = run_process({ "z3", "-smt2", path.string() }, 0);
    std::filesystem::remove(path);

    return result.output;
}
