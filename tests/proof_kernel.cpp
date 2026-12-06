#include <catch2/catch_test_macros.hpp>

#include <Proof/ProofContext.h>
#include <Proof/ProofProver.h>
#include <Proof/ProofTerm.h>

#include <stdexcept>

using Proof::Context;
using Proof::Op;
using Proof::Outcome;
using Proof::Prover;
using Proof::Sort;
using Proof::StuckReason;
using Proof::TermStore;
using Proof::Verdict;
using Proof::term_id_t;

namespace
{
    const Sort k_i32 = Sort::integer(32, true);
    const Sort k_u64 = Sort::integer(64, false);
    const Sort k_i8 = Sort::integer(8, true);

    term_id_t binary(TermStore &store, Op op, term_id_t a, term_id_t b)
    {
        const bool compares = op == Op::t_eq || op == Op::t_lt || op == Op::t_le
            || op == Op::t_and || op == Op::t_or;

        return store.op(op, compares ? Sort::boolean() : store.at(a).sort, { a, b });
    }

    // `enum Nat { case zero; indirect case succ(Nat $pred); }` and a structural `add`
    struct Naturals
    {
        TermStore store;
        Proof::datatype_id_t nat = 0;
        Proof::function_id_t add = 0;

        Naturals()
        {
            nat = store.add_datatype({ "Nat", {} });
            store.datatype(nat).constructors = {
                { "zero", {}, {} },
                { "succ", { Sort::data(nat) }, { "pred" } },
            };

            add = store.declare_function("add", Sort::data(nat));

            const term_id_t a = store.var("$a'", Sort::data(nat));
            const term_id_t b = store.var("$b'", Sort::data(nat));
            const term_id_t rest = store.app(add, { store.proj(a, 1, 0), b });

            store.define_function(
                add,
                { a, b },
                store.match(a, { b, succ(rest) }, Sort::data(nat)),
                true,
                0
            );
        }

        term_id_t zero() { return store.ctor(nat, 0, {}); }
        term_id_t succ(term_id_t pred) { return store.ctor(nat, 1, { pred }); }
        term_id_t sum(term_id_t a, term_id_t b) { return store.app(add, { a, b }); }
        term_id_t variable(const std::string &name) { return store.var(name, Sort::data(nat)); }

        // the context of the `succ` arm of a `match` over `subject`
        Context in_succ_arm(term_id_t subject)
        {
            Context context(store);
            context.assume_equal(subject, succ(store.field_variable(subject, 1, 0)));
            return context;
        }

        Context in_zero_arm(term_id_t subject)
        {
            Context context(store);
            context.assume_equal(subject, zero());
            return context;
        }
    };
}

TEST_CASE("equal terms intern to one id", "[proof]")
{
    TermStore store;
    const term_id_t a = store.integer(3, k_i32);
    const term_id_t b = store.op(Op::t_add, k_i32, { a, store.integer(1, k_i32) });
    const term_id_t c = store.op(Op::t_add, k_i32, { store.integer(3, k_i32), store.integer(1, k_i32) });

    REQUIRE(store.integer(3, k_i32) == a);
    REQUIRE(b == c);
}

TEST_CASE("ring identities over a wrapping integer need no proof", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const term_id_t a = store.var("$a", k_i32);
    const term_id_t b = store.var("$b", k_i32);

    const term_id_t commutes = store.eq(binary(store, Op::t_add, a, b), binary(store, Op::t_add, b, a));
    REQUIRE(prover.discharge({}, commutes).verdict == Verdict::t_proven);

    const term_id_t x = store.var("$x", k_u64);
    const term_id_t y = store.var("$y", k_u64);
    const term_id_t z = store.var("$z", k_u64);

    const term_id_t distributes = store.eq(
        binary(store, Op::t_mul, x, binary(store, Op::t_add, y, z)),
        binary(store, Op::t_add, binary(store, Op::t_mul, x, y), binary(store, Op::t_mul, x, z))
    );
    REQUIRE(prover.discharge({}, distributes).verdict == Verdict::t_proven);

    const term_id_t negation = store.eq(
        store.op(Op::t_neg, k_i32, { a }), binary(store, Op::t_sub, store.integer(0, k_i32), a));
    REQUIRE(prover.discharge({}, negation).verdict == Verdict::t_proven);

    const term_id_t doubled = store.eq(
        binary(store, Op::t_add, a, a), binary(store, Op::t_mul, a, store.integer(2, k_i32)));
    REQUIRE(prover.discharge({}, doubled).verdict == Verdict::t_proven);
}

TEST_CASE("a known sum rewrites a polynomial that contains it", "[proof]")
{
    TermStore store;
    Context context(store);
    Prover prover(store);

    const term_id_t a = store.var("$a", k_i32);
    const term_id_t b = store.var("$b", k_i32);
    const term_id_t one = store.integer(1, k_i32);
    const term_id_t five = store.integer(5, k_i32);
    const term_id_t six = store.integer(6, k_i32);
    const term_id_t sum = binary(store, Op::t_add, a, b);

    context.assume_equal(sum, five);
    REQUIRE(context.normalize(binary(store, Op::t_add, sum, one)) == six);

    // the inner `a + b` never appears as a subterm
    REQUIRE(context.normalize(binary(store, Op::t_add, a, binary(store, Op::t_add, b, one))) == six);

    REQUIRE(prover.discharge(
        { store.eq(sum, five) }, store.eq(binary(store, Op::t_add, a, binary(store, Op::t_add, b, one)), six)).verdict
        == Verdict::t_proven);

    // wrapping: the next value after the top of the range is 0
    Context wrapped(store);
    const term_id_t minus_one = store.integer(static_cast<uint64_t>(-1), k_i32);
    wrapped.assume_equal(sum, minus_one);
    REQUIRE(wrapped.normalize(binary(store, Op::t_add, sum, one)) == store.integer(0, k_i32));

    // `2a = 2` does not give `a = 1`: `a = 2^{31} + 1` satisfies the premise too
    const term_id_t two = store.integer(2, k_i32);
    const Outcome halved = prover.discharge(
        { store.eq(binary(store, Op::t_mul, a, two), two) }, store.eq(a, one));
    REQUIRE(halved.verdict != Verdict::t_proven);
}

TEST_CASE("a false law is refuted with the values that break it", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const term_id_t a = store.var("$a", k_i32);
    const term_id_t b = store.var("$b", k_i32);

    const Outcome swapped = prover.discharge(
        {}, store.eq(binary(store, Op::t_sub, a, b), binary(store, Op::t_sub, b, a)));
    REQUIRE(swapped.verdict == Verdict::t_refuted);
    REQUIRE(swapped.detail == "$a = 1, $b = 0");

    // the sum wraps at the top of the range
    const Outcome next = prover.discharge(
        {}, binary(store, Op::t_lt, a, binary(store, Op::t_add, a, store.integer(1, k_i32))));
    REQUIRE(next.verdict == Verdict::t_refuted);
    REQUIRE(next.detail == "$a = 2147483647");
}

TEST_CASE("an integer difference that is a nonzero constant is never zero", "[proof]")
{
    TermStore store;
    Context context(store);

    const term_id_t a = store.var("$a", k_i32);
    const term_id_t next = binary(store, Op::t_add, a, store.integer(1, k_i32));

    REQUIRE(context.normalize(store.eq(a, next)) == store.false_term());
    REQUIRE(context.normalize(store.eq(next, next)) == store.true_term());
}

TEST_CASE("the order of integers is transitive, total and unrelated to arithmetic", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const term_id_t a = store.var("$a", k_i32);
    const term_id_t b = store.var("$b", k_i32);
    const term_id_t c = store.var("$c", k_i32);

    const term_id_t a_lt_b = binary(store, Op::t_lt, a, b);
    const term_id_t b_lt_c = binary(store, Op::t_lt, b, c);
    const term_id_t b_le_c = binary(store, Op::t_le, b, c);
    const term_id_t a_lt_c = binary(store, Op::t_lt, a, c);

    REQUIRE(prover.discharge({ a_lt_b, b_lt_c }, a_lt_c).verdict == Verdict::t_proven);
    REQUIRE(prover.discharge({ a_lt_b, b_le_c }, a_lt_c).verdict == Verdict::t_proven);
    REQUIRE(prover.discharge({}, store.negate(binary(store, Op::t_lt, a, a))).verdict == Verdict::t_proven);

    // neither below the other is equal
    const term_id_t neither = binary(
        store, Op::t_and, store.negate(a_lt_b), store.negate(binary(store, Op::t_lt, b, a)));
    REQUIRE(prover.discharge({ neither }, store.eq(a, b)).verdict == Verdict::t_proven);

    // `a < b` says nothing about `a + 1 <= b` once the sum may wrap, and here it does not wrap
    const term_id_t stepped = binary(store, Op::t_le, binary(store, Op::t_add, a, store.integer(1, k_i32)), b);
    REQUIRE(prover.discharge({ a_lt_b }, stepped).verdict == Verdict::t_stuck);

    const Outcome reversed = prover.discharge({ a_lt_b }, binary(store, Op::t_lt, b, a));
    REQUIRE(reversed.verdict == Verdict::t_refuted);
}

TEST_CASE("order through arithmetic that cannot wrap", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const Sort u32 = Sort::integer(32, false);
    const term_id_t x = store.var("$x", k_i32);
    const term_id_t b = store.var("$b", k_i32);
    const term_id_t c = store.var("$c", k_i32);
    const term_id_t zero = store.integer(0, k_i32);
    const term_id_t two = store.integer(2, k_i32);
    const term_id_t five = store.integer(5, k_i32);

    const term_id_t non_negative = binary(store, Op::t_le, zero, x);
    const term_id_t negative = binary(store, Op::t_lt, x, zero);
    const term_id_t positive_b = binary(store, Op::t_lt, zero, b);
    const term_id_t non_negative_c = binary(store, Op::t_le, zero, c);

    REQUIRE(prover.discharge({ non_negative }, binary(store, Op::t_le, binary(store, Op::t_div, x, two), x)).verdict
        == Verdict::t_proven);

    const term_id_t u = store.var("$u", u32);
    const term_id_t u_two = store.integer(2, u32);
    REQUIRE(prover.discharge({}, binary(store, Op::t_le, binary(store, Op::t_div, u, u_two), u)).verdict
        == Verdict::t_proven);

    REQUIRE(prover.discharge({ positive_b }, binary(store, Op::t_lt, binary(store, Op::t_rem, x, b), b)).verdict
        == Verdict::t_proven);

    REQUIRE(prover.discharge(
        { negative }, binary(store, Op::t_lt, binary(store, Op::t_add, x, five), five)).verdict
        == Verdict::t_proven);
    REQUIRE(prover.discharge(
        { negative, non_negative_c },
        binary(store, Op::t_lt, binary(store, Op::t_add, x, c), c)).verdict
        == Verdict::t_proven);

    // a negative dividend, towards zero, makes the quotient larger
    const Outcome half = prover.discharge({}, binary(store, Op::t_le, binary(store, Op::t_div, x, two), x));
    REQUIRE(half.verdict == Verdict::t_refuted);
    REQUIRE(half.detail == "$x = -1");

    // a signed divisor may be negative, and then the remainder is not below it
    const Outcome remainder = prover.discharge({}, binary(store, Op::t_lt, binary(store, Op::t_rem, x, b), b));
    REQUIRE(remainder.verdict == Verdict::t_refuted);

    // `x + (-1) < -1` from `x < 0` wraps at the bottom of the range
    const term_id_t minus_one = store.integer(static_cast<uint64_t>(-1), k_i32);
    const Outcome wrapped = prover.discharge(
        { negative }, binary(store, Op::t_lt, binary(store, Op::t_add, x, minus_one), minus_one));
    REQUIRE(wrapped.verdict == Verdict::t_refuted);
    REQUIRE(wrapped.detail == "$x = -2147483648");
}

TEST_CASE("the bounds of a width are part of its order", "[proof]")
{
    TermStore store;
    Context context(store);

    const term_id_t a = store.var("$a", k_i32);
    const term_id_t top = store.integer(0x7fffffff, k_i32);

    REQUIRE(context.normalize(binary(store, Op::t_le, a, top)) == store.true_term());
    REQUIRE(context.normalize(binary(store, Op::t_lt, top, a)) == store.false_term());

    context.assume(binary(store, Op::t_le, top, a));
    REQUIRE(context.normalize(a) == top);
}

TEST_CASE("signed and unsigned comparisons read the same bits differently", "[proof]")
{
    TermStore store;
    Context context(store);

    const Sort u32 = Sort::integer(32, false);

    REQUIRE(context.normalize(binary(
        store, Op::t_lt, store.integer(0xffffffff, k_i32), store.integer(0, k_i32))) == store.true_term());
    REQUIRE(context.normalize(binary(
        store, Op::t_lt, store.integer(0xffffffff, u32), store.integer(0, u32))) == store.false_term());

    // widening follows the source's sign
    REQUIRE(context.normalize(store.op(Op::t_cast, Sort::integer(64, true), { store.integer(0xff, k_i8) }))
        == store.integer(~uint64_t(0), Sort::integer(64, true)));
    REQUIRE(context.normalize(store.op(
        Op::t_cast, Sort::integer(64, true), { store.integer(0xff, Sort::integer(8, false)) }))
        == store.integer(0xff, Sort::integer(64, true)));
}

TEST_CASE("a law over a few values is decided by trying them all", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const Proof::datatype_id_t dir = store.add_datatype({ "Dir", {
        { "north", {}, {} }, { "east", {}, {} }, { "south", {}, {} }, { "west", {}, {} },
    } });

    const auto at = [&](uint32_t index) { return store.ctor(dir, index, {}); };

    const Proof::function_id_t turn = store.declare_function("turn", Sort::data(dir));
    const term_id_t parameter = store.var("$d'", Sort::data(dir));
    store.define_function(
        turn, { parameter }, store.match(parameter, { at(1), at(2), at(3), at(0) }, Sort::data(dir)));

    const term_id_t d = store.var("$d", Sort::data(dir));
    const auto turned = [&](term_id_t value) { return store.app(turn, { value }); };

    REQUIRE(prover.discharge({}, store.eq(turned(turned(turned(turned(d)))), d)).verdict == Verdict::t_proven);

    const Outcome twice = prover.discharge({}, store.eq(turned(turned(d)), d));
    REQUIRE(twice.verdict == Verdict::t_refuted);
    REQUIRE(twice.detail == "$d = Dir::north");

    // an eight-bit integer is few enough too
    const term_id_t a = store.var("$a", k_i8);
    const term_id_t masked = store.eq(
        binary(store, Op::t_bit_and, a, store.integer(0x0f, k_i8)),
        binary(store, Op::t_bit_and, binary(store, Op::t_bit_or, a, store.integer(0xf0, k_i8)), store.integer(0x0f, k_i8))
    );
    REQUIRE(prover.discharge({}, masked).verdict == Verdict::t_proven);
}

TEST_CASE("a recursive function unfolds only on a constructor", "[proof]")
{
    Naturals n;
    Context context(n.store);

    const term_id_t x = n.variable("$x");

    REQUIRE(context.normalize(n.sum(n.zero(), x)) == x);
    REQUIRE(context.normalize(n.sum(n.succ(x), n.zero())) == n.succ(n.sum(x, n.zero())));
    REQUIRE(context.normalize(n.sum(x, n.zero())) == n.sum(x, n.zero()));

    const term_id_t two = n.succ(n.succ(n.zero()));
    REQUIRE(context.normalize(n.sum(two, two)) == n.succ(n.succ(two)));
}

TEST_CASE("induction is a case split plus the law at a smaller value", "[proof]")
{
    Naturals n;
    Prover prover(n.store);

    const term_id_t x = n.variable("$x");
    const term_id_t goal = n.store.eq(n.sum(x, n.zero()), x);

    // no split on a recursive type is ever searched for
    const Outcome unaided = prover.discharge({}, goal);
    REQUIRE(unaided.verdict == Verdict::t_stuck);
    REQUIRE(unaided.reason == StuckReason::t_goal);

    REQUIRE(prover.prove(n.in_zero_arm(x), goal).verdict == Verdict::t_proven);

    Context step = n.in_succ_arm(x);
    const term_id_t pred = n.store.proj(x, 1, 0);

    REQUIRE(prover.prove(step, goal).verdict == Verdict::t_stuck);

    step.assume(n.store.eq(n.sum(pred, n.zero()), pred));
    REQUIRE(prover.prove(step, goal).verdict == Verdict::t_proven);
}

TEST_CASE("a law proven from two lemmas", "[proof]")
{
    Naturals n;
    Prover prover(n.store);

    const term_id_t a = n.variable("$a");
    const term_id_t b = n.variable("$b");
    const term_id_t goal = n.store.eq(n.sum(a, b), n.sum(b, a));

    // zero arm: add_zero($b)
    Context base = n.in_zero_arm(a);
    base.assume(n.store.eq(n.sum(b, n.zero()), b));
    REQUIRE(prover.prove(base, goal).verdict == Verdict::t_proven);

    // succ arm: add_succ($b, $p) then add_comm($p, $b)
    Context step = n.in_succ_arm(a);
    const term_id_t p = n.store.proj(a, 1, 0);

    step.assume(n.store.eq(n.sum(b, n.succ(p)), n.succ(n.sum(b, p))));
    REQUIRE(prover.prove(step, goal).verdict == Verdict::t_stuck);

    step.assume(n.store.eq(n.sum(p, b), n.sum(b, p)));
    REQUIRE(prover.prove(step, goal).verdict == Verdict::t_proven);
}

TEST_CASE("constructors are injective and distinct", "[proof]")
{
    Naturals n;

    const term_id_t x = n.variable("$x");
    const term_id_t y = n.variable("$y");

    Context equal(n.store);
    equal.assume_equal(n.succ(x), n.succ(y));
    REQUIRE(equal.normalize(x) == equal.normalize(y));

    Context impossible(n.store);
    impossible.assume_equal(n.succ(x), n.zero());
    REQUIRE(impossible.inconsistent());

    Context plain(n.store);
    REQUIRE(plain.normalize(n.store.eq(n.succ(x), n.zero())) == n.store.false_term());
}

TEST_CASE("a lexicographic order is strict", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const Proof::datatype_id_t version = store.add_datatype({ "Version", {
        { "Version", { k_i32, k_i32 }, { "major", "minor" } },
    } });

    // if ($a->major != $b->major) { return $a->major < $b->major; } return $a->minor < $b->minor;
    const Proof::function_id_t less = store.declare_function("operator <", Sort::boolean());
    const term_id_t left = store.var("$a'", Sort::data(version));
    const term_id_t right = store.var("$b'", Sort::data(version));

    store.define_function(
        less,
        { left, right },
        store.ite(
            store.negate(store.eq(store.proj(left, 0, 0), store.proj(right, 0, 0))),
            binary(store, Op::t_lt, store.proj(left, 0, 0), store.proj(right, 0, 0)),
            binary(store, Op::t_lt, store.proj(left, 0, 1), store.proj(right, 0, 1)))
        );

    const term_id_t a = store.var("$a", Sort::data(version));
    const term_id_t b = store.var("$b", Sort::data(version));
    const term_id_t c = store.var("$c", Sort::data(version));
    const auto below = [&](term_id_t x, term_id_t y) { return store.app(less, { x, y }); };

    REQUIRE(prover.discharge({}, store.negate(below(a, a))).verdict == Verdict::t_proven);
    const Outcome transitive = prover.discharge({ below(a, b), below(b, c) }, below(a, c));
    INFO(transitive.detail);
    REQUIRE(transitive.verdict == Verdict::t_proven);
    REQUIRE(prover.discharge({ below(a, b) }, store.negate(below(b, a))).verdict == Verdict::t_proven);

    const Outcome symmetric = prover.discharge({ below(a, b) }, below(b, a));
    REQUIRE(symmetric.verdict == Verdict::t_refuted);
}

TEST_CASE("a struct rebuilt from its own fields is that struct", "[proof]")
{
    TermStore store;
    Context context(store);

    const Proof::datatype_id_t point = store.add_datatype({ "Point", {
        { "Point", { k_i32, k_i32 }, { "x", "y" } },
    } });

    const term_id_t p = store.var("$p", Sort::data(point));
    const term_id_t rebuilt = store.ctor(point, 0, { store.proj(p, 0, 0), store.proj(p, 0, 1) });
    const term_id_t swapped = store.ctor(point, 0, { store.proj(p, 0, 1), store.proj(p, 0, 0) });

    REQUIRE(context.normalize(rebuilt) == p);
    REQUIRE(context.normalize(swapped) != p);
}

TEST_CASE("premises that cannot all hold are reported as such", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const term_id_t a = store.var("$a", k_i32);
    const term_id_t b = store.var("$b", k_i32);

    const Outcome outcome = prover.discharge(
        { binary(store, Op::t_lt, a, b), binary(store, Op::t_lt, b, a) }, store.false_term());

    REQUIRE(outcome.verdict == Verdict::t_proven);
    REQUIRE(outcome.vacuous);

    const Outcome honest = prover.discharge({ binary(store, Op::t_lt, a, b) }, binary(store, Op::t_le, a, b));
    REQUIRE(honest.verdict == Verdict::t_proven);
    REQUIRE_FALSE(honest.vacuous);
}

TEST_CASE("a function with no body is equal only to itself", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const Proof::function_id_t opaque = store.declare_function("opaque", k_i32);
    const term_id_t a = store.var("$a", k_i32);
    const term_id_t b = store.var("$b", k_i32);
    const auto call = [&](term_id_t x) { return store.app(opaque, { x }); };

    REQUIRE(prover.discharge({}, store.eq(call(a), call(a))).verdict == Verdict::t_proven);
    REQUIRE(prover.discharge({ store.eq(a, b) }, store.eq(call(a), call(b))).verdict == Verdict::t_proven);
    REQUIRE(prover.discharge({}, store.eq(call(a), call(b))).verdict == Verdict::t_stuck);
}

TEST_CASE("two values known to differ are strictly ordered once one is not below the other", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const term_id_t a = store.var("$a", k_i32);
    const term_id_t b = store.var("$b", k_i32);

    const term_id_t total = binary(
        store, Op::t_or,
        binary(store, Op::t_or, binary(store, Op::t_lt, a, b), store.eq(a, b)),
        binary(store, Op::t_lt, b, a)
    );

    REQUIRE(prover.discharge({}, total).verdict == Verdict::t_proven);

    const term_id_t differ = store.negate(store.eq(a, b));
    REQUIRE(prover.discharge({ binary(store, Op::t_le, a, b), differ }, binary(store, Op::t_lt, a, b)).verdict
        == Verdict::t_proven);
}

TEST_CASE("keeping the low bits commutes with the ring operations", "[proof]")
{
    TermStore store;
    Context context(store);

    const Sort u32 = Sort::integer(32, false);
    const term_id_t a = store.var("$a", u32);
    const term_id_t b = store.var("$b", u32);
    const auto narrow = [&](term_id_t value) { return store.op(Op::t_cast, k_i8, { value }); };

    REQUIRE(context.normalize(narrow(binary(store, Op::t_add, a, b)))
        == context.normalize(binary(store, Op::t_add, narrow(a), narrow(b))));
    REQUIRE(context.normalize(narrow(binary(store, Op::t_mul, a, b)))
        == context.normalize(binary(store, Op::t_mul, narrow(a), narrow(b))));

    // widening does not: the sum may carry out of the narrow width
    const term_id_t x = store.var("$x", k_i8);
    const term_id_t y = store.var("$y", k_i8);
    const auto widen = [&](term_id_t value) { return store.op(Op::t_cast, k_i32, { value }); };

    REQUIRE(context.normalize(widen(binary(store, Op::t_add, x, y)))
        != context.normalize(binary(store, Op::t_add, widen(x), widen(y))));

    // narrowing what was widened reads the original
    REQUIRE(context.normalize(narrow(widen(x))) == x);
}

TEST_CASE("a division or shift by a constant answers what the identities say", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const term_id_t x = store.var("$x", k_i32);
    const term_id_t one = store.integer(1, k_i32);
    const term_id_t ten = store.integer(10, k_i32);
    const term_id_t zero = store.integer(0, k_i32);

    REQUIRE(prover.discharge({}, store.eq(binary(store, Op::t_div, x, one), x)).verdict == Verdict::t_proven);
    REQUIRE(prover.discharge({}, store.eq(binary(store, Op::t_rem, x, one), zero)).verdict == Verdict::t_proven);
    REQUIRE(prover.discharge({}, store.eq(binary(store, Op::t_shl, x, zero), x)).verdict == Verdict::t_proven);

    // a quotient and its remainder are one division
    const term_id_t quotient = binary(store, Op::t_mul, binary(store, Op::t_div, x, ten), ten);
    const term_id_t rebuilt = binary(store, Op::t_add, quotient, binary(store, Op::t_rem, x, ten));
    REQUIRE(prover.discharge({}, store.eq(rebuilt, x)).verdict == Verdict::t_proven);

    // a value already below the divisor is its own remainder
    const std::vector<term_id_t> below = {
        binary(store, Op::t_le, zero, x), binary(store, Op::t_lt, x, ten) };
    REQUIRE(prover.discharge(below, store.eq(binary(store, Op::t_rem, x, ten), x)).verdict == Verdict::t_proven);
    REQUIRE(prover.discharge(below, store.eq(binary(store, Op::t_div, x, ten), zero)).verdict == Verdict::t_proven);
}

TEST_CASE("a remainder and a right shift are bounded by their constant", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const term_id_t x = store.var("$x", k_i32);
    const term_id_t ten = store.integer(10, k_i32);
    const term_id_t remainder = binary(store, Op::t_rem, x, ten);

    REQUIRE(prover.discharge({}, binary(store, Op::t_lt, remainder, ten)).verdict == Verdict::t_proven);
    REQUIRE(prover.discharge(
        {}, binary(store, Op::t_lt, store.integer(static_cast<uint64_t>(-10), k_i32), remainder)).verdict
        == Verdict::t_proven);

    const term_id_t y = store.var("$y", k_u64);
    const term_id_t shifted = binary(store, Op::t_shr, y, store.integer(60, k_u64));
    REQUIRE(prover.discharge({}, binary(store, Op::t_lt, shifted, store.integer(16, k_u64))).verdict
        == Verdict::t_proven);
}

TEST_CASE("bitwise identities and non-negative bounds", "[proof]")
{
    TermStore store;
    Context context(store);
    Prover prover(store);

    const Sort u32 = Sort::integer(32, false);
    const term_id_t x = store.var("$x", k_i32);
    const term_id_t y = store.var("$y", k_i32);
    const term_id_t u = store.var("$u", u32);
    const term_id_t v = store.var("$v", u32);
    const term_id_t zero = store.integer(0, k_i32);
    const term_id_t ones = store.integer(k_i32.mask(), k_i32);

    REQUIRE(context.normalize(store.op(Op::t_bit_not, k_i32, { store.op(Op::t_bit_not, k_i32, { x }) })) == x);
    REQUIRE(context.normalize(binary(store, Op::t_bit_and, x, zero)) == zero);
    REQUIRE(context.normalize(binary(store, Op::t_bit_or, x, zero)) == x);
    REQUIRE(context.normalize(binary(store, Op::t_bit_xor, x, zero)) == x);
    REQUIRE(context.normalize(binary(store, Op::t_bit_and, x, ones)) == x);
    REQUIRE(context.normalize(binary(store, Op::t_bit_or, x, ones)) == ones);
    REQUIRE(context.normalize(binary(store, Op::t_bit_xor, x, ones))
        == context.normalize(store.op(Op::t_bit_not, k_i32, { x })));
    REQUIRE(context.normalize(binary(store, Op::t_bit_xor, x, x)) == zero);
    REQUIRE(context.normalize(binary(store, Op::t_bit_and, x, x)) == x);

    REQUIRE(prover.discharge({}, binary(store, Op::t_le, binary(store, Op::t_bit_and, u, v), u)).verdict
        == Verdict::t_proven);
    REQUIRE(prover.discharge({}, binary(store, Op::t_le, u, binary(store, Op::t_bit_or, u, v))).verdict
        == Verdict::t_proven);

    const term_id_t non_negative = binary(store, Op::t_le, zero, x);
    const term_id_t y_non_negative = binary(store, Op::t_le, zero, y);
    REQUIRE(prover.discharge(
        { non_negative, y_non_negative },
        binary(store, Op::t_le, binary(store, Op::t_bit_and, x, y), x)).verdict
        == Verdict::t_proven);

    // `-1 & 0` is 0, which is not below `-1`
    const Outcome signed_and = prover.discharge({}, binary(store, Op::t_le, binary(store, Op::t_bit_and, x, y), x));
    REQUIRE(signed_and.verdict == Verdict::t_refuted);

    const term_id_t p = store.var("$p", Sort::boolean());
    const term_id_t q = store.var("$q", Sort::boolean());
    REQUIRE(prover.discharge(
        {},
        store.eq(
            store.negate(store.op(Op::t_and, Sort::boolean(), { p, q })),
            store.op(Op::t_or, Sort::boolean(), { store.negate(p), store.negate(q) }))).verdict
        == Verdict::t_proven);
}

TEST_CASE("an undefined division of constants is left alone", "[proof]")
{
    TermStore store;
    Context context(store);

    const term_id_t lowest = store.integer(uint64_t(1) << 7, k_i8);
    const term_id_t minus_one = store.integer(0xff, k_i8);

    // folding either would be a second account of what the program does there, and it does nothing
    REQUIRE(!store.is_constant(context.normalize(binary(store, Op::t_div, store.integer(3, k_i8), store.integer(0, k_i8)))));
    REQUIRE(!store.is_constant(context.normalize(binary(store, Op::t_div, lowest, minus_one))));
    REQUIRE(!store.is_constant(context.normalize(binary(store, Op::t_shl, store.integer(1, k_i8), store.integer(8, k_i8)))));
}

TEST_CASE("a case split keeps two subjects that render alike apart", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const Proof::datatype_id_t option = store.add_datatype({ "Option", { { "none", {}, {} }, { "some", { k_i8 }, { "v" } } } });
    const Proof::datatype_id_t nat = store.add_datatype({ "Nat", { { "zero", {}, {} }, { "succ", { Sort::data(0) }, { "pred" } } } });
    store.datatype(nat).constructors[1].fields[0] = Sort::data(nat);

    const auto some = [&](uint64_t value) { return store.ctor(option, 1, { store.integer(value, k_i8) }); };

    // `left` and `right` are both `some`, with different payloads, and the goal says they are equal
    const auto payloads_equal = [&](term_id_t left, term_id_t right) {
        const term_id_t inner = store.match(
            right,
            { store.true_term(), store.eq(store.proj(left, 1, 0), store.proj(right, 1, 0)) },
            Sort::boolean()
        );

        return store.match(left, { store.true_term(), inner }, Sort::boolean());
    };

    // both render `match ($n) { ... }`
    const term_id_t n = store.var("$n", Sort::data(nat));
    const term_id_t first = store.match(n, { some(1), some(2) }, Sort::data(option));
    const term_id_t second = store.match(n, { some(2), some(1) }, Sort::data(option));

    REQUIRE(prover.discharge({}, payloads_equal(first, second)).verdict != Verdict::t_proven);

    // both render `find(1)`, as two overloads of one name do
    const Proof::function_id_t narrow = store.declare_function("find", Sort::data(option));
    const Proof::function_id_t wide = store.declare_function("find", Sort::data(option));
    const term_id_t by_narrow = store.app(narrow, { store.integer(1, k_i8) });
    const term_id_t by_wide = store.app(wide, { store.integer(1, Sort::integer(16, true)) });

    REQUIRE(prover.discharge({}, payloads_equal(by_narrow, by_wide)).verdict != Verdict::t_proven);
    REQUIRE(prover.discharge({}, payloads_equal(by_narrow, by_narrow)).verdict == Verdict::t_proven);
}

TEST_CASE("a value at which an operation is undefined refutes nothing", "[proof]")
{
    TermStore store;
    Prover prover(store);

    const Sort u8 = Sort::integer(8, false);
    const term_id_t x = store.var("$x", u8);

    // `0 % 0` is undefined, so `$x = 0` is no counterexample
    const term_id_t remainder = binary(store, Op::t_lt, binary(store, Op::t_rem, x, x), x);
    REQUIRE(prover.discharge({}, remainder).verdict == Verdict::t_proven);

    // `0 << $x` folds to 0 for any count, but a count past the width is still undefined
    const term_id_t y = store.var("$y", k_u64);
    const term_id_t top = store.integer(uint64_t(1) << 63, k_u64);
    const term_id_t shifted = binary(store, Op::t_shl, store.integer(0, k_u64), y);
    const term_id_t premise = binary(store, Op::t_le, binary(store, Op::t_add, top, y), shifted);

    REQUIRE(prover.discharge({ premise }, store.false_term()).verdict != Verdict::t_refuted);

    // a defined counterexample still refutes
    REQUIRE(prover.discharge({}, binary(store, Op::t_lt, x, store.integer(200, u8))).verdict == Verdict::t_refuted);
}

TEST_CASE("an ill-sorted term is refused where it is built", "[proof]")
{
    TermStore store;

    const term_id_t a = store.var("$a", k_i8);
    const term_id_t b = store.var("$b", k_i32);
    const term_id_t flag = store.var("$f", Sort::boolean());

    // two different constants are unequal only within one sort
    REQUIRE_THROWS_AS(store.eq(store.integer(1, k_i8), store.integer(2, k_i32)), std::logic_error);
    REQUIRE_THROWS_AS(binary(store, Op::t_add, a, b), std::logic_error);
    REQUIRE_THROWS_AS(binary(store, Op::t_lt, flag, flag), std::logic_error);
    REQUIRE_THROWS_AS(store.op(Op::t_neg, k_i8, { a, a }), std::logic_error);
    REQUIRE_THROWS_AS(store.op(Op::t_not, Sort::boolean(), { a }), std::logic_error);
    REQUIRE_THROWS_AS(store.ite(a, a, a), std::logic_error);
    REQUIRE_THROWS_AS(store.ite(flag, a, b), std::logic_error);

    REQUIRE_NOTHROW(store.op(Op::t_cast, k_i32, { flag }));
    REQUIRE_NOTHROW(store.op(Op::t_cast, k_i32, { a }));
}

TEST_CASE("a function has one definition and is called at its parameters' sorts", "[proof]")
{
    TermStore store;

    const term_id_t x = store.var("$x#0", k_i8);
    const Proof::function_id_t twice = store.declare_function("twice", k_i8);
    store.define_function(twice, { x }, binary(store, Op::t_add, x, x));

    REQUIRE_THROWS_AS(store.define_function(twice, { x }, x), std::logic_error);
    REQUIRE_THROWS_AS(store.app(twice, { store.var("$y", k_i32) }), std::logic_error);
    REQUIRE_THROWS_AS(store.app(twice, {}), std::logic_error);

    // a body of another sort than the result is a second equation in disguise
    const Proof::function_id_t wrong = store.declare_function("wrong", k_i32);
    REQUIRE_THROWS_AS(store.define_function(wrong, { x }, x), std::logic_error);
}
