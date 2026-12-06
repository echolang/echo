#include "Proof/ProofContext.h"

#include <algorithm>
#include <cassert>
#include <map>
#include <optional>

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Sort Sort;
    typedef Proof::Term Term;
    typedef Proof::TermKind TermKind;
    typedef Proof::TermStore TermStore;
    typedef Proof::term_id_t term_id_t;

    constexpr size_t k_max_depth = 2000;
    constexpr size_t k_max_monomials = 256;
    constexpr size_t k_max_settle_rounds = 64;

    // a monomial is its atoms in id order, the empty one is the constant
    typedef std::map<std::vector<term_id_t>, uint64_t> Poly;

    void add_into(Poly &into, const std::vector<term_id_t> &monomial, uint64_t coefficient, uint64_t mask)
    {
        const uint64_t next = (into[monomial] + coefficient) & mask;

        if (next == 0) {
            into.erase(monomial);
        }
        else {
            into[monomial] = next;
        }
    }

    Poly poly_of(const TermStore &store, term_id_t term)
    {
        const Term &node = store.at(term);
        const uint64_t mask = node.sort.mask();
        Poly out;

        if (node.kind == TermKind::t_int) {
            add_into(out, {}, node.value, mask);
            return out;
        }

        if (node.is_op(Op::t_add) || node.is_op(Op::t_sub)) {
            out = poly_of(store, node.args[0]);
            const uint64_t sign = node.is_op(Op::t_add) ? uint64_t(1) : mask;

            for (const auto &[monomial, coefficient] : poly_of(store, node.args[1])) {
                add_into(out, monomial, (coefficient * sign) & mask, mask);
            }

            return out;
        }

        if (node.is_op(Op::t_neg)) {
            for (const auto &[monomial, coefficient] : poly_of(store, node.args[0])) {
                add_into(out, monomial, (coefficient * mask) & mask, mask);
            }

            return out;
        }

        if (node.is_op(Op::t_mul)) {
            const Poly left = poly_of(store, node.args[0]);
            const Poly right = poly_of(store, node.args[1]);

            for (const auto &[left_monomial, left_coefficient] : left) {
                for (const auto &[right_monomial, right_coefficient] : right) {
                    std::vector<term_id_t> monomial = left_monomial;
                    monomial.insert(monomial.end(), right_monomial.begin(), right_monomial.end());
                    std::sort(monomial.begin(), monomial.end());

                    add_into(out, monomial, (left_coefficient * right_coefficient) & mask, mask);
                }
            }

            return out;
        }

        add_into(out, { term }, 1, mask);
        return out;
    }

    // one spelling per polynomial, so equal polynomials are one term
    term_id_t term_of(TermStore &store, const Poly &poly, const Sort &sort)
    {
        std::optional<term_id_t> sum;

        for (const auto &[monomial, coefficient] : poly) {
            std::optional<term_id_t> product;

            for (term_id_t atom : monomial) {
                product = product.has_value() ? store.op(Op::t_mul, sort, { *product, atom }) : atom;
            }

            term_id_t summand = store.integer(coefficient, sort);

            if (product.has_value()) {
                summand = coefficient == 1 ? *product : store.op(Op::t_mul, sort, { summand, *product });
            }

            sum = sum.has_value() ? store.op(Op::t_add, sort, { *sum, summand }) : summand;
        }

        return sum.has_value() ? *sum : store.integer(0, sort);
    }

    size_t nonconst_count(const Poly &poly)
    {
        return poly.size() - (poly.find({}) != poly.end() ? 1 : 0);
    }

    // `P = Q` rewrites `R` to `R - P + Q` in the ring. apply only when that
    // strictly shrinks the polynomial, so `2a = 2` does not become `a = 1`
    void fold_known_sums(Poly &poly, const std::vector<std::pair<Poly, Poly>> &known, uint64_t mask)
    {
        for (bool folded = true; folded;) {
            folded = false;
            const size_t before_n = nonconst_count(poly);
            const size_t before_s = poly.size();

            for (const auto &[left, right] : known) {
                Poly next = poly;

                for (const auto &[monomial, coefficient] : left) {
                    add_into(next, monomial, (coefficient * mask) & mask, mask);
                }

                for (const auto &[monomial, coefficient] : right) {
                    add_into(next, monomial, coefficient, mask);
                }

                if (next.size() > k_max_monomials) {
                    continue;
                }

                const size_t after_n = nonconst_count(next);
                const size_t after_s = next.size();

                if (after_n < before_n || (after_n == before_n && after_s < before_s)) {
                    poly = std::move(next);
                    folded = true;
                    break;
                }
            }
        }
    }

    // `(x / c) * c + x % c` is `x`: a quotient and its remainder are one division
    void fold_division_identity(TermStore &store, Poly &poly, const Sort &sort)
    {
        const uint64_t mask = sort.mask();

        for (bool folded = true; folded;) {
            folded = false;

            for (const auto &[monomial, coefficient] : poly) {
                if (monomial.size() != 1) {
                    continue;
                }

                const Term remainder = store.at(monomial[0]);

                if (!remainder.is_op(Op::t_rem) || !store.is_constant(remainder.args[1])) {
                    continue;
                }

                const uint64_t divisor = store.at(remainder.args[1]).value;
                const term_id_t quotient = store.op(Op::t_div, sort, { remainder.args[0], remainder.args[1] });
                const auto paired = poly.find(std::vector<term_id_t> { quotient });

                if (paired == poly.end() || paired->second != ((coefficient * divisor) & mask)) {
                    continue;
                }

                const uint64_t times = coefficient;
                const std::vector<term_id_t> rest = monomial;

                poly.erase(paired);
                poly.erase(rest);

                for (const auto &[part, weight] : poly_of(store, remainder.args[0])) {
                    add_into(poly, part, (weight * times) & mask, mask);
                }

                folded = true;
                break;
            }
        }
    }

    // which side stands for both. a value before a variable before anything computed
    int representative_rank(const Term &term)
    {
        switch (term.kind) {
            case TermKind::t_int:
            case TermKind::t_bool:
                return 0;
            case TermKind::t_ctor:
                return 1;
            case TermKind::t_var:
                return 2;
            case TermKind::t_proj:
                return 3;
            default:
                return 4;
        }
    }
};

void Proof::Context::assume(Proof::term_id_t fact, bool holds)
{
    _facts.emplace_back(fact, _store->boolean(holds));
    _assumed.push_back(_facts.back());
    settle();
}

void Proof::Context::assume_equal(Proof::term_id_t a, Proof::term_id_t b)
{
    _facts.emplace_back(a, b);
    _assumed.emplace_back(a, b);
    settle();
}

Proof::term_id_t Proof::Context::find(Proof::term_id_t term)
{
    auto found = _parent.find(term);

    while (found != _parent.end()) {
        term = found->second;
        found = _parent.find(term);
    }

    return term;
}

Proof::term_id_t Proof::Context::normalize(Proof::term_id_t term)
{
    if (const auto known = _normal.find(term); known != _normal.end()) {
        return known->second;
    }

    if (_depth >= k_max_depth) {
        _too_deep = true;
        return term;
    }

    _depth++;

    term_id_t result = reduce(term);
    const term_id_t root = find(result);

    if (root != result) {
        result = normalize(root);
    }

    _depth--;

    // an answer computed while the order facts were being read is not the full one
    if (_in_order == 0) {
        _normal[term] = result;
        _normal[result] = result;
    }

    return result;
}

std::vector<Proof::term_id_t> Proof::Context::open_facts()
{
    std::vector<term_id_t> open;

    for (size_t i = 0; i < _shapes.size(); i++) {
        const auto [fact, holds] = _shapes[i];

        // reduced without its own fact applied, which would answer the constant it was assumed to be
        const term_id_t shape = reduce(fact);

        if (!_store->is_constant(shape)) {
            open.push_back(holds ? shape : _store->negate(shape));
        }
    }

    return open;
}

Proof::term_id_t Proof::Context::reduce(Proof::term_id_t term)
{
    // copied, because building terms below may move the table
    const Term node = _store->at(term);

    switch (node.kind) {
        case TermKind::t_var:
        case TermKind::t_int:
        case TermKind::t_bool:
            return term;

        case TermKind::t_ctor: {
            std::vector<term_id_t> args;

            for (term_id_t arg : node.args) {
                args.push_back(normalize(arg));
            }

            // a struct rebuilt from its own fields is that struct
            const Datatype &datatype = _store->datatype(node.sort.datatype);

            if (datatype.constructors.size() == 1 && !args.empty()) {
                const Term first = _store->at(args[0]);

                if (first.kind == TermKind::t_proj && first.aux == 0 && first.value == 0
                    && _store->at(first.args[0]).sort == node.sort) {
                    bool same = true;

                    for (size_t i = 0; i < args.size() && same; i++) {
                        same = args[i] == _store->proj(first.args[0], 0, static_cast<uint32_t>(i));
                    }

                    if (same) {
                        return normalize(first.args[0]);
                    }
                }
            }

            return _store->ctor(node.sort.datatype, static_cast<uint32_t>(node.value), std::move(args));
        }

        case TermKind::t_proj: {
            const term_id_t subject = normalize(node.args[0]);
            const Term &built = _store->at(subject);

            if (built.kind == TermKind::t_ctor && built.value == node.aux) {
                return built.args[node.value];
            }

            return _store->proj(subject, node.aux, static_cast<uint32_t>(node.value));
        }

        case TermKind::t_app: {
            std::vector<term_id_t> args;

            for (term_id_t arg : node.args) {
                args.push_back(normalize(arg));
            }

            const function_id_t id = static_cast<function_id_t>(node.value);
            const Function function = _store->function(id);
            const term_id_t call = _store->app(id, args);

            if (function.body == k_no_term || _fuel == 0) {
                return call;
            }

            if (function.recursive) {
                if (function.structural == k_no_structural) {
                    if (!std::all_of(args.begin(), args.end(), [&](term_id_t arg) { return _store->is_value(arg); })) {
                        return call;
                    }
                }
                else if (function.structural >= args.size() || _store->at(args[function.structural]).kind != TermKind::t_ctor) {
                    return call;
                }
            }

            Substitution replace;

            for (size_t i = 0; i < function.params.size() && i < args.size(); i++) {
                replace.emplace(function.params[i], args[i]);
            }

            _fuel--;

            return normalize(_store->substitute(function.body, replace));
        }

        case TermKind::t_match: {
            const term_id_t subject = normalize(node.args[0]);
            const Term built = _store->at(subject);

            if (built.kind == TermKind::t_ctor) {
                return normalize(node.args[1 + built.value]);
            }

            std::vector<term_id_t> arms;
            bool all_same = true;

            for (size_t i = 1; i < node.args.size(); i++) {
                arms.push_back(normalize(node.args[i]));
                all_same = all_same && arms.back() == arms.front();
            }

            if (all_same && !arms.empty()) {
                return arms.front();
            }

            return _store->match(subject, std::move(arms), node.sort);
        }

        case TermKind::t_ite: {
            const term_id_t condition = normalize(node.args[0]);

            if (condition == _store->true_term()) {
                return normalize(node.args[1]);
            }

            if (condition == _store->false_term()) {
                return normalize(node.args[2]);
            }

            const term_id_t then_term = normalize(node.args[1]);
            const term_id_t else_term = normalize(node.args[2]);

            if (then_term == else_term) {
                return then_term;
            }

            if (then_term == _store->true_term() && else_term == _store->false_term()) {
                return condition;
            }

            if (then_term == _store->false_term() && else_term == _store->true_term()) {
                return simplify(Op::t_not, Sort::boolean(), { condition });
            }

            return _store->ite(condition, then_term, else_term);
        }

        case TermKind::t_op: {
            const auto op = static_cast<Op>(node.value);
            std::vector<term_id_t> args;

            // `&&` and `||` read the right side only where the left one did not answer, as a program does:
            // at values, the right side of a path not taken may be a call that never ends
            if ((op == Op::t_and || op == Op::t_or) && node.args.size() == 2) {
                const term_id_t left = normalize(node.args[0]);

                if (left == _store->boolean(op == Op::t_or)) {
                    return left;
                }

                args.push_back(left);
                args.push_back(normalize(node.args[1]));
                return simplify(op, node.sort, std::move(args));
            }

            for (term_id_t arg : node.args) {
                args.push_back(normalize(arg));
            }

            return simplify(op, node.sort, std::move(args));
        }
    }

    return term;
}

Proof::term_id_t Proof::Context::simplify_arithmetic(
    Proof::Op op,
    Proof::Sort sort,
    const std::vector<Proof::term_id_t> &args
)
{
    const term_id_t plain = _store->op(op, sort, args);
    Poly poly = poly_of(*_store, plain);

    if (poly.size() > k_max_monomials) {
        return plain;
    }

    fold_division_identity(*_store, poly, sort);

    if (!_parent.empty()) {
        std::vector<std::pair<Poly, Poly>> known;

        for (const auto &[drop, _] : _parent) {
            if (!_store->at(drop).sort.is_int() || _store->at(drop).sort != sort) {
                continue;
            }

            const term_id_t keep = find(drop);

            if (keep == drop || !_store->at(keep).sort.is_int()) {
                continue;
            }

            Poly left = poly_of(*_store, drop);
            Poly right = poly_of(*_store, keep);

            if (left == right || left.size() > k_max_monomials || right.size() > k_max_monomials) {
                continue;
            }

            known.emplace_back(std::move(left), std::move(right));
        }

        fold_known_sums(poly, known, sort.mask());
    }

    return term_of(*_store, poly, sort);
}

Proof::term_id_t Proof::Context::simplify_equal(Proof::term_id_t a, Proof::term_id_t b)
{
    if (a == b) {
        return _store->true_term();
    }

    const Term left = _store->at(a);
    const Term right = _store->at(b);

    if (_store->is_constant(a) && _store->is_constant(b)) {
        return _store->false_term();
    }

    if (left.sort.is_bool()) {
        if (_store->is_constant(a) || _store->is_constant(b)) {
            const term_id_t value = _store->is_constant(a) ? a : b;
            const term_id_t other = _store->is_constant(a) ? b : a;

            return value == _store->true_term() ? other : simplify(Op::t_not, Sort::boolean(), { other });
        }
    }

    if (left.sort.is_data() && left.kind == TermKind::t_ctor && right.kind == TermKind::t_ctor) {
        if (left.value != right.value) {
            return _store->false_term();
        }

        // constructors are injective
        term_id_t all = _store->true_term();

        for (size_t i = 0; i < left.args.size(); i++) {
            all = simplify(Op::t_and, Sort::boolean(), { all, simplify_equal(left.args[i], right.args[i]) });
        }

        return all;
    }

    if (left.sort.is_int()) {
        // a difference that is a nonzero constant is nonzero for every value
        const term_id_t difference = simplify_arithmetic(Op::t_sub, left.sort, { a, b });
        const Term &reduced = _store->at(difference);

        if (reduced.kind == TermKind::t_int) {
            return _store->boolean(reduced.value == 0);
        }

        if (_in_order == 0 && !_order_facts.empty()) {
            const OrderGraph graph = order_graph(left.sort, { a, b });
            const int from = graph.index_of(a);
            const int to = graph.index_of(b);

            if (from >= 0 && to >= 0
                && (graph.at(from, to) == Reach::t_strict || graph.at(to, from) == Reach::t_strict)) {
                return _store->false_term();
            }
        }
    }

    return _store->eq(std::min(a, b), std::max(a, b));
}

Proof::term_id_t Proof::Context::simplify_order(Proof::Op op, Proof::term_id_t a, Proof::term_id_t b)
{
    const Sort sort = _store->at(a).sort;
    const bool strict = op == Op::t_lt;

    if (a == b) {
        return _store->boolean(!strict);
    }

    if (_store->is_constant(a) && _store->is_constant(b)) {
        const uint64_t left = _store->at(a).value;
        const uint64_t right = _store->at(b).value;

        return _store->boolean(sort.less(left, right) || (!strict && left == right));
    }

    if (_in_order == 0) {
        const OrderGraph graph = order_graph(sort, { a, b });
        const int from = graph.index_of(a);
        const int to = graph.index_of(b);

        if (from >= 0 && to >= 0) {
            const Reach forward = graph.at(from, to);
            const Reach backward = graph.at(to, from);

            if (strict && forward == Reach::t_strict) {
                return _store->true_term();
            }

            if (strict && backward != Reach::t_none) {
                return _store->false_term();
            }

            if (!strict && forward != Reach::t_none) {
                return _store->true_term();
            }

            if (!strict && backward == Reach::t_strict) {
                return _store->false_term();
            }
        }
    }

    return _store->op(op, Sort::boolean(), { a, b });
}

Proof::term_id_t Proof::Context::simplify_partial(Proof::Op op, Proof::Sort sort, std::vector<Proof::term_id_t> args)
{
    const term_id_t zero = _store->integer(0, sort);
    const bool left_known = _store->is_constant(args[0]);
    const bool right_known = _store->is_constant(args[1]);
    const uint64_t left = _store->at(args[0]).value;
    const uint64_t right = _store->at(args[1]).value;
    const uint64_t lowest = uint64_t(1) << (sort.bits - 1);

    if (op == Op::t_shl || op == Op::t_shr) {
        if (right_known) {
            // a count at or past the width is undefined, and so is a negative one
            if ((sort.is_signed && sort.as_signed(right) < 0) || right >= sort.bits) {
                return _store->op(op, sort, std::move(args));
            }

            if (right == 0) {
                return args[0];
            }

            if (left_known) {
                if (op == Op::t_shl) {
                    return _store->integer(left << right, sort);
                }

                return _store->integer(
                    sort.is_signed ? static_cast<uint64_t>(sort.as_signed(left) >> right) : left >> right, sort);
            }
        }

        return args[0] == zero ? zero : _store->op(op, sort, std::move(args));
    }

    if (right_known) {
        const bool overflows = sort.is_signed && sort.as_signed(right) == -1 && left_known && left == lowest;

        if (right == 0 || overflows) {
            return _store->op(op, sort, std::move(args));
        }

        if (left_known) {
            if (!sort.is_signed) {
                return _store->integer(op == Op::t_div ? left / right : left % right, sort);
            }

            const int64_t a = sort.as_signed(left);
            const int64_t b = sort.as_signed(right);

            return _store->integer(static_cast<uint64_t>(op == Op::t_div ? a / b : a % b), sort);
        }

        if (right == 1) {
            return op == Op::t_div ? args[0] : zero;
        }

        if (sort.is_signed && sort.as_signed(right) == -1) {
            return op == Op::t_div ? simplify(Op::t_neg, sort, { args[0] }) : zero;
        }

        // a value already below the divisor is its own remainder
        if (sort.less(0, right)
            && simplify_order(Op::t_le, zero, args[0]) == _store->true_term()
            && simplify_order(Op::t_lt, args[0], args[1]) == _store->true_term()) {
            return op == Op::t_div ? zero : args[0];
        }
    }

    return args[0] == zero ? zero : _store->op(op, sort, std::move(args));
}

Proof::term_id_t Proof::Context::simplify(Proof::Op op, Proof::Sort sort, std::vector<Proof::term_id_t> args)
{
    const auto constant = [&](size_t index) { return _store->is_constant(args[index]); };
    const auto value = [&](size_t index) { return _store->at(args[index]).value; };

    switch (op) {
        case Op::t_add:
        case Op::t_sub:
        case Op::t_mul:
        case Op::t_neg:
            return simplify_arithmetic(op, sort, args);

        case Op::t_bit_and:
        case Op::t_bit_or:
        case Op::t_bit_xor: {
            if (constant(0) && constant(1)) {
                const uint64_t folded = op == Op::t_bit_and ? (value(0) & value(1))
                    : op == Op::t_bit_or ? (value(0) | value(1))
                    : (value(0) ^ value(1));

                return _store->integer(folded, sort);
            }

            if (args[0] == args[1]) {
                return op == Op::t_bit_xor ? _store->integer(0, sort) : args[0];
            }

            const term_id_t zero = _store->integer(0, sort);
            const term_id_t ones = _store->integer(sort.mask(), sort);

            for (size_t i = 0; i < 2; i++) {
                if (!constant(i)) {
                    continue;
                }

                const term_id_t other = args[1 - i];

                if (args[i] == zero) {
                    return op == Op::t_bit_and ? zero : other;
                }

                if (args[i] == ones) {
                    return op == Op::t_bit_and ? other
                        : op == Op::t_bit_or ? ones
                        : simplify(Op::t_bit_not, sort, { other });
                }
            }

            std::sort(args.begin(), args.end());
            return _store->op(op, sort, std::move(args));
        }

        case Op::t_div:
        case Op::t_rem:
        case Op::t_shl:
        case Op::t_shr:
            return simplify_partial(op, sort, std::move(args));

        case Op::t_bit_not: {
            if (constant(0)) {
                return _store->integer(~value(0), sort);
            }

            const Term inner = _store->at(args[0]);

            if (inner.is_op(Op::t_bit_not)) {
                return inner.args[0];
            }

            if (inner.is_op(Op::t_bit_and) || inner.is_op(Op::t_bit_or)) {
                const Op flipped = inner.is_op(Op::t_bit_and) ? Op::t_bit_or : Op::t_bit_and;

                return simplify(flipped, sort, {
                    simplify(Op::t_bit_not, sort, { inner.args[0] }),
                    simplify(Op::t_bit_not, sort, { inner.args[1] }),
                });
            }

            return _store->op(op, sort, std::move(args));
        }

        case Op::t_cast: {
            const Sort from = _store->at(args[0]).sort;

            if (from == sort) {
                return args[0];
            }

            const Term inner = _store->at(args[0]);

            // a cast no wider than the one under it reads the same low bits of what that one read
            if (inner.is_op(Op::t_cast) && from.is_int() && sort.bits <= from.bits) {
                return simplify(Op::t_cast, sort, { inner.args[0] });
            }

            // keeping the low bits commutes with `+ - *`, the ring being the integers mod a power of two
            if (from.is_int() && sort.bits <= from.bits && inner.kind == TermKind::t_op) {
                const Op under = static_cast<Op>(inner.value);

                if (under == Op::t_add || under == Op::t_sub || under == Op::t_mul || under == Op::t_neg) {
                    std::vector<term_id_t> narrowed;

                    for (term_id_t part : inner.args) {
                        narrowed.push_back(simplify(Op::t_cast, sort, { part }));
                    }

                    return simplify(under, sort, std::move(narrowed));
                }
            }

            if (constant(0)) {
                // widening reads the source's sign, the mask of the target does the narrowing
                const uint64_t widened = from.is_int() && from.is_signed
                    ? static_cast<uint64_t>(from.as_signed(value(0)))
                    : value(0);

                return _store->integer(widened, sort);
            }

            return _store->op(op, sort, std::move(args));
        }

        case Op::t_eq:
            return simplify_equal(args[0], args[1]);

        case Op::t_lt:
        case Op::t_le:
            return simplify_order(op, args[0], args[1]);

        case Op::t_not: {
            if (constant(0)) {
                return _store->boolean(value(0) == 0);
            }

            const Term inner = _store->at(args[0]);

            if (inner.is_op(Op::t_not)) {
                return inner.args[0];
            }

            // integers are totally ordered
            if (inner.is_op(Op::t_lt)) {
                return simplify_order(Op::t_le, inner.args[1], inner.args[0]);
            }

            if (inner.is_op(Op::t_le)) {
                return simplify_order(Op::t_lt, inner.args[1], inner.args[0]);
            }

            if (inner.is_op(Op::t_and) || inner.is_op(Op::t_or)) {
                const Op flipped = inner.is_op(Op::t_and) ? Op::t_or : Op::t_and;

                return simplify(flipped, sort, {
                    simplify(Op::t_not, sort, { inner.args[0] }),
                    simplify(Op::t_not, sort, { inner.args[1] }),
                });
            }

            return _store->op(op, sort, std::move(args));
        }

        case Op::t_and:
        case Op::t_or: {
            const term_id_t absorbing = _store->boolean(op == Op::t_or);
            const term_id_t neutral = _store->boolean(op == Op::t_and);

            if (args[0] == absorbing || args[1] == absorbing) {
                return absorbing;
            }

            if (args[0] == neutral) {
                return args[1];
            }

            if (args[1] == neutral || args[0] == args[1]) {
                return args[0];
            }

            std::sort(args.begin(), args.end());
            return _store->op(op, sort, std::move(args));
        }
    }

    return _store->op(op, sort, std::move(args));
}

bool Proof::Context::merge(Proof::term_id_t a, Proof::term_id_t b)
{
    const Term left = _store->at(a);
    const Term right = _store->at(b);

    if (_store->is_constant(a) && _store->is_constant(b)) {
        _inconsistent = true;
        return true;
    }

    if (left.kind == TermKind::t_ctor && right.kind == TermKind::t_ctor) {
        if (left.value != right.value) {
            _inconsistent = true;
            return true;
        }

        for (size_t i = 0; i < left.args.size(); i++) {
            _facts.emplace_back(left.args[i], right.args[i]);
        }

        return true;
    }

    // a bool fact says more than "this term is that constant"
    if (left.sort.is_bool() && (_store->is_constant(a) || _store->is_constant(b))) {
        const term_id_t truth = _store->is_constant(a) ? a : b;
        const term_id_t fact = _store->is_constant(a) ? b : a;
        const Term shape = _store->at(fact);
        const bool holds = truth == _store->true_term();

        if (shape.is_op(Op::t_eq) && holds) {
            _facts.emplace_back(shape.args[0], shape.args[1]);
        }
        else if (shape.is_op(Op::t_not)) {
            _facts.emplace_back(shape.args[0], _store->boolean(!holds));
        }
        else if ((shape.is_op(Op::t_and) && holds) || (shape.is_op(Op::t_or) && !holds)) {
            _facts.emplace_back(shape.args[0], truth);
            _facts.emplace_back(shape.args[1], truth);
        }
        else if (shape.is_op(Op::t_lt) || shape.is_op(Op::t_le)) {
            _order_facts.emplace_back(fact, holds);
        }
        else if (shape.is_op(Op::t_eq) && _store->at(shape.args[0]).sort.is_int()) {
            _distinct.emplace_back(shape.args[0], shape.args[1]);
        }
        else {
            _shapes.emplace_back(fact, holds);
        }

        _parent[fact] = truth;
        _normal.clear();

        return true;
    }

    term_id_t keep = a;
    term_id_t drop = b;

    const int left_rank = representative_rank(left);
    const int right_rank = representative_rank(right);

    if (right_rank < left_rank || (right_rank == left_rank && b < a)) {
        std::swap(keep, drop);
    }

    // a representative that holds what it stands for would never stop rewriting
    if (_store->contains(keep, drop)) {
        std::swap(keep, drop);
    }

    _parent[drop] = keep;
    _normal.clear();

    return true;
}

void Proof::Context::settle()
{
    bool changed = true;

    for (size_t round = 0; changed && !_inconsistent && round < k_max_settle_rounds; round++) {
        changed = false;

        // by index: a merge appends the facts it derives
        for (size_t i = 0; i < _facts.size() && !_inconsistent; i++) {
            const term_id_t left = normalize(_facts[i].first);
            const term_id_t right = normalize(_facts[i].second);

            if (left != right) {
                changed = merge(left, right) || changed;
            }
        }

        if (!_inconsistent) {
            changed = saturate_order() || changed;
        }
    }
}
