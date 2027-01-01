#include <catch2/catch_test_macros.hpp>

#include <AST/ASTArgumentFit.h>
#include <AST/ASTFunctionMatcher.h>
#include <AST/ASTTypeParam.h>
#include <AST/ASTValueType.h>
#include <AST/FunctionDeclNode.h>
#include <AST/TypeDeclNode.h>

#include "helpers.h"

using AST::ArgumentFit;
using AST::FunctionCandidate;
using AST::FunctionMatch;
using AST::ValueType;

namespace
{
    ValueType prim(AST::ValueTypePrimitive p) {
        return ValueType(p);
    }

    const ValueType t_int32 = prim(AST::ValueTypePrimitive::t_int32);
    const ValueType t_int64 = prim(AST::ValueTypePrimitive::t_int64);
    const ValueType t_uint8 = prim(AST::ValueTypePrimitive::t_uint8);
    const ValueType t_uint32 = prim(AST::ValueTypePrimitive::t_uint32);
    const ValueType t_int16 = prim(AST::ValueTypePrimitive::t_int16);
    const ValueType t_float32 = prim(AST::ValueTypePrimitive::t_float32);
    const ValueType t_float64 = prim(AST::ValueTypePrimitive::t_float64);
    const ValueType t_bool = prim(AST::ValueTypePrimitive::t_bool);

    // candidates carry no declaration: the matcher only ever compares parameter types, which is
    // the whole reason FunctionCandidate is a view rather than the declaration itself. that keeps
    // these tests free of a parse tree, a NodeCollection and a Collector
    FunctionCandidate candidate(std::vector<ValueType> params, bool is_generic = false) {
        return FunctionCandidate { nullptr, std::move(params), is_generic };
    }

    FunctionMatch match(const std::vector<FunctionCandidate> &candidates, const std::vector<ValueType> &args) {
        std::vector<FunctionCandidate> with_args = candidates;
        for (FunctionCandidate &candidate : with_args) {
            candidate.argument_types = args;
        }

        return AST::match_function(with_args);
    }
}

TEST_CASE("argument_fit ranks conversions best to worst", "[fnmatch]")
{
    REQUIRE( AST::argument_fit(t_int32, nullptr, t_int32) == ArgumentFit::t_exact );

    // a borrow converts to a nullable pointer over the same pointee, below every reading of its value
    const ValueType borrow = ValueType::make_pointer(t_int32, false);
    const ValueType nullable = ValueType::make_pointer(t_int32, true);
    const ValueType const_borrow = ValueType::make_pointer(ValueType::make_const(t_int32), false);
    const ValueType const_nullable = ValueType::make_pointer(ValueType::make_const(t_int32), true);
    REQUIRE( AST::argument_fit(borrow, nullptr, nullable) == ArgumentFit::t_borrow_to_pointer );
    REQUIRE( AST::argument_fit(borrow, nullptr, const_nullable) == ArgumentFit::t_borrow_to_pointer );
    REQUIRE( ArgumentFit::t_read_through < ArgumentFit::t_borrow_to_pointer );
    REQUIRE( ArgumentFit::t_declared_conversion < ArgumentFit::t_borrow_to_pointer );
    REQUIRE( ArgumentFit::t_borrow_to_pointer < ArgumentFit::t_undetermined );

    // adding const alone keeps the promise, so both of these stay a widening
    REQUIRE( AST::argument_fit(borrow, nullptr, const_borrow) == ArgumentFit::t_widening );
    REQUIRE( AST::argument_fit(nullable, nullptr, const_nullable) == ArgumentFit::t_widening );

    // a wider type of the same family keeps the value and stays a promotion
    REQUIRE( AST::argument_fit(t_int32, nullptr, t_int64) == ArgumentFit::t_promotion );
    REQUIRE( AST::argument_fit(t_float32, nullptr, t_float64) == ArgumentFit::t_promotion );
    REQUIRE( AST::argument_fit(t_uint8, nullptr, t_uint32) == ArgumentFit::t_promotion );

    // narrowing, a sign change and crossing families are all plain conversions
    REQUIRE( AST::argument_fit(t_int64, nullptr, t_int32) == ArgumentFit::t_conversion );
    REQUIRE( AST::argument_fit(t_int32, nullptr, t_uint32) == ArgumentFit::t_conversion );
    REQUIRE( AST::argument_fit(t_float64, nullptr, t_int32) == ArgumentFit::t_conversion );
    REQUIRE( AST::argument_fit(t_int32, nullptr, t_float64) == ArgumentFit::t_conversion );

    // an unknown on either side is "no information", never a mismatch
    REQUIRE( AST::argument_fit(t_int32, nullptr, ValueType::make_unknown()) == ArgumentFit::t_undetermined );
    REQUIRE( AST::argument_fit(ValueType::make_unknown(), nullptr, t_int32) == ArgumentFit::t_undetermined );

    // void is determined: void vs int32 is a mismatch, not "no information"
    REQUIRE( AST::argument_fit(ValueType::void_type(), nullptr, t_int32) == ArgumentFit::t_none );

    // a value cannot become a pointer without a place to take the address of, and no expression
    // was handed over here
    REQUIRE( AST::argument_fit(t_int32, nullptr, nullable) == ArgumentFit::t_none );

    // the enum order *is* the overload ranking, and a `#[implicit]` conversion sits below every
    // built-in one - which is what makes an overload taking the owning type always beat one taking
    // the window. the case itself needs a ComplexType carrying a published method, so it is pinned
    // end to end in tests_eco/structs/implicit_conversion; only the ordering can be asked here
    REQUIRE( ArgumentFit::t_conversion < ArgumentFit::t_declared_conversion );

    // and a borrow of a value the compiler had to invent storage for sits between the two groups, with a
    // different reason on each side. below every read and widening above, because it is the only rank
    // that adds an alloca and a lifetime to the program rather than reading a value that already exists -
    // so it is the fallback that lets a caller hand a value where a borrow is wanted, never a way to hide
    // a better-matching overload. above every conversion below, because it is the last rank that leaves
    // the *type* alone, and a conversion pays the same materialisation cost while changing the type too.
    //
    // pinned from both sides, because a rank in entirely the wrong place still satisfies one of them:
    // below t_borrow means real storage always wins, and below t_promotion means `w(int64)` beats
    // `w(int32&)` for `w(42)`. both are asserted end to end in tests_eco/functions/borrow_temporary_rank
    REQUIRE( ArgumentFit::t_borrow < ArgumentFit::t_borrow_temporary );
    REQUIRE( ArgumentFit::t_promotion < ArgumentFit::t_borrow_temporary );

    // a `ptr<T>` at a `T&` sits below a read-through of the same pointer, so `f(T)` still beats
    // `f(T&)` for a `ptr<T>` argument - a by-value parameter still copies
    REQUIRE( ArgumentFit::t_read_through < ArgumentFit::t_borrow_through );
    REQUIRE( ArgumentFit::t_borrow_through < ArgumentFit::t_promotion );
    REQUIRE( ArgumentFit::t_borrow_temporary < ArgumentFit::t_undetermined );

    // and the boundary that makes an overload pair over a type and its `#[implicit]` view usable at
    // all: while a declared conversion out-ranked a temporary borrow, a literal meeting a borrow of
    // *its own type* lost to a conversion to a different one, and `$s == 'hello'` was ambiguous
    // against the two `==` pairs in stdlib/core/string.eco
    REQUIRE( ArgumentFit::t_borrow_temporary < ArgumentFit::t_conversion );
    REQUIRE( ArgumentFit::t_borrow_temporary_const < ArgumentFit::t_declared_conversion );

    // the `_const` twin stays one step below its own arm rather than moving on its own, or const
    // overloading resolves for a place and is ambiguous for a temporary
    REQUIRE( ArgumentFit::t_borrow_temporary < ArgumentFit::t_borrow_temporary_const );

    // **a null expression still declines it**, exactly as it declines t_borrow. that is what keeps
    // visitTypeCast correct: a cast is not an address-of, so it offers no expression and must not be
    // told that a value reaches a borrow parameter
    REQUIRE( AST::argument_fit(t_int32, nullptr, ValueType::make_pointer(t_int32, false)) == ArgumentFit::t_none );
}

TEST_CASE("wrapping into T? is worse than T", "[fnmatch]")
{
    // a tagged optional is an interned layout, so the rank has to be asked of a real registry
    auto bundle = EchoTests::tests_make_parsed_bundle("int32 $n = 1;\n");
    const ValueType i32_opt = bundle->collector.type_registry.get_or_create_optional(t_int32);
    const ValueType i64_opt = bundle->collector.type_registry.get_or_create_optional(t_int64);

    REQUIRE( AST::argument_fit(t_int32, nullptr, t_int32) == ArgumentFit::t_exact );
    REQUIRE( AST::argument_fit(t_int32, nullptr, i32_opt) == ArgumentFit::t_exact );
    REQUIRE( AST::argument_fit(t_int32, nullptr, i64_opt) == ArgumentFit::t_promotion );
    REQUIRE( AST::argument_fit(i32_opt, nullptr, i32_opt) == ArgumentFit::t_exact );

    // a present value cannot unwrap, so T? at T is a mismatch
    REQUIRE( AST::argument_fit(i32_opt, nullptr, t_int32) == ArgumentFit::t_none );

    AST::FunctionDeclNode exact;
    AST::FunctionDeclNode wrap;
    std::vector<FunctionCandidate> candidates = {
        { &exact, { t_int32 }, false, { t_int32 }, {} },
        { &wrap, { i32_opt }, false, { t_int32 }, {} },
    };

    const FunctionMatch picked = AST::match_function(candidates);

    REQUIRE( picked.outcome == FunctionMatch::Outcome::t_resolved );
    REQUIRE( picked.decl == &exact );

    // wrap-of-exact beats wrap-of-promotion: flattening both to one rank would make this a tie
    const std::vector<FunctionCandidate> wrap_exact_or_promote = {
        candidate({ i32_opt }),
        candidate({ i64_opt }),
    };
    REQUIRE( match(wrap_exact_or_promote, { t_int32 }).decl == wrap_exact_or_promote[0].decl );

    // same payload rank: the candidate that does not wrap wins
    const std::vector<FunctionCandidate> promote_or_wrap = {
        candidate({ t_int64 }),
        candidate({ i64_opt }),
    };
    REQUIRE( match(promote_or_wrap, { t_int32 }).decl == promote_or_wrap[0].decl );
}

TEST_CASE("a borrow parameter is answered by a conversion to what it borrows", "[fnmatch]")
{
    // AST::implicit_conversion_target is the peel that makes the declared conversion and the borrow of
    // its result compose on one argument. without it the arm could never fire for a borrow parameter at
    // all: find_implicit_conversion compares return types exactly, and `string::view` never equals
    // `string::view&` - so `f('hello')` reported an ordinary mismatch. the conversion itself needs a
    // ComplexType carrying a published method, so it is pinned end to end in
    // tests_eco/strings/view_conversion_literal; only the rule about the parameter can be asked here

    // a by-value parameter is its own target - the conversion has to return exactly it
    REQUIRE( AST::implicit_conversion_target(t_int32) == t_int32 );

    // a borrow is answered one level in: the conversion produces a value, and borrowing that value is
    // the separate, later rank
    const ValueType borrow = ValueType::make_pointer(t_int32, false);
    REQUIRE( AST::implicit_conversion_target(borrow) == t_int32 );

    // `const` is dropped, so `const T&` is answered by the declaration a bare `T&` is. the resulting
    // `T&` reaches the parameter without a cast, is_implicitly_convertible already accepting it
    const ValueType const_borrow = ValueType::make_pointer(ValueType::make_const(t_int32), false);
    REQUIRE( AST::implicit_conversion_target(const_borrow) == t_int32 );

    // **a nullable pointer is not a borrow**, so it is its own target and no peel happens - the same
    // exclusion parameter_auto_borrows makes, and shared with it rather than spelled again. taking an
    // address is a decision the caller should be able to see in the source
    const ValueType nullable = ValueType::make_pointer(t_int32, true);
    REQUIRE( AST::implicit_conversion_target(nullable) == nullable );
}

TEST_CASE("a weak of the same class drops const as widening", "[fnmatch]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "class Handle { int32 $tag; }\n"
        "class Other { int32 $tag; }\n");
    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto &m = bundle->modules.find_module("test");
    const ValueType handle = EchoTests::type_named(m, "Handle")->value_type();
    const ValueType other = EchoTests::type_named(m, "Other")->value_type();
    const ValueType weak = ValueType::make_weak(handle);
    const ValueType const_weak = ValueType::make_const(weak);
    const ValueType other_weak = ValueType::make_weak(other);

    REQUIRE( AST::argument_fit(weak, nullptr, weak) == ArgumentFit::t_exact );
    REQUIRE( AST::argument_fit(const_weak, nullptr, weak) == ArgumentFit::t_widening );
    REQUIRE( AST::argument_fit(weak, nullptr, const_weak) == ArgumentFit::t_widening );
    REQUIRE( AST::argument_fit(weak, nullptr, other_weak) == ArgumentFit::t_none );
}

TEST_CASE("a lone candidate with a type-parameter argument stays pending", "[fnmatch]")
{
    // describe($v) inside show<T>(T) has one candidate; binding it would stamp
    // describe(int32) onto every clone. a written null is unknown, not a parameter,
    // and still binds
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "function id<T>(T $v) : T { return $v; }\n");
    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    AST::TypeParamDecl *param = nullptr;
    for (auto &module_ptr : bundle->modules) {
        for (auto *fn : module_ptr->nodes.of_type<AST::FunctionDeclNode>()) {
            if (!fn->type_parameters.empty()) {
                param = fn->type_parameters[0];
                break;
            }
        }
    }

    REQUIRE(param != nullptr);

    const ValueType t_param = ValueType::make_type_param(param);
    const std::vector<FunctionCandidate> candidates = {
        candidate({ t_int32 }),
    };

    REQUIRE( match(candidates, { t_param }).outcome == FunctionMatch::Outcome::t_undecidable );
    REQUIRE( match(candidates, { ValueType::make_unknown() }).outcome
        == FunctionMatch::Outcome::t_resolved );
    REQUIRE( match(candidates, { t_bool }).outcome == FunctionMatch::Outcome::t_resolved );
}

TEST_CASE("arity filters before anything else", "[fnmatch]")
{
    const std::vector<FunctionCandidate> candidates = {
        candidate({ t_int32 }),
        candidate({ t_int32, t_int32 }),
    };

    REQUIRE( match(candidates, { t_int32 }).outcome == FunctionMatch::Outcome::t_resolved );
    REQUIRE( match(candidates, { t_int32, t_int32 }).outcome == FunctionMatch::Outcome::t_resolved );

    // no candidate of this arity exists
    REQUIRE( match(candidates, { t_int32, t_int32, t_int32 }).outcome == FunctionMatch::Outcome::t_no_viable );
}

TEST_CASE("a lone candidate is taken without consulting types", "[fnmatch]")
{
    // this is what keeps a program with no overloads behaving exactly as it did before overload
    // resolution existed: a bad argument stays the type checker's diagnostic to report, with its
    // argument number and expected type, rather than becoming "no overload accepts these"
    const std::vector<FunctionCandidate> candidates = { candidate({ t_int32 }) };

    REQUIRE( match(candidates, { ValueType::make_pointer(t_float64, true) }).outcome == FunctionMatch::Outcome::t_resolved );
}

TEST_CASE("an exact match beats a conversion", "[fnmatch]")
{
    const std::vector<FunctionCandidate> candidates = {
        candidate({ t_int32 }),
        candidate({ t_float64 }),
    };

    REQUIRE( match(candidates, { t_float64 }).decl == candidates[1].decl );
    REQUIRE( match(candidates, { t_int32 }).decl == candidates[0].decl );
}

TEST_CASE("no candidate accepts the arguments", "[fnmatch]")
{
    const std::vector<FunctionCandidate> candidates = {
        candidate({ ValueType::make_pointer(t_int32, true) }),
        candidate({ ValueType::make_pointer(t_float64, true) }),
    };

    // an int32 value reaches neither pointer parameter, and with no expression there is no place
    // to borrow from
    auto result = match(candidates, { t_int32 });
    REQUIRE( result.outcome == FunctionMatch::Outcome::t_no_viable );
    REQUIRE( result.tied.size() == 2 );
}

TEST_CASE("an equally good pair on different arguments is ambiguous", "[fnmatch]")
{
    const std::vector<FunctionCandidate> candidates = {
        candidate({ t_int32, t_float64 }),
        candidate({ t_float64, t_int32 }),
    };

    // each is exact on one argument and a conversion on the other, so neither dominates
    auto result = match(candidates, { t_int32, t_int32 });
    REQUIRE( result.outcome == FunctionMatch::Outcome::t_ambiguous );
    REQUIRE( result.tied.size() == 2 );
}

TEST_CASE("a concrete overload settles a tie against a template", "[fnmatch]")
{
    const std::vector<FunctionCandidate> candidates = {
        candidate({ t_int32 }, true),
        candidate({ t_int32 }),
    };

    auto result = match(candidates, { t_int32 });
    REQUIRE( result.outcome == FunctionMatch::Outcome::t_resolved );
    REQUIRE( result.decl == candidates[1].decl );
}

TEST_CASE("how well each argument fits is compared before generic-ness", "[fnmatch]")
{
    // the template arrives already substituted with what it would be instantiated as, so it is
    // exact where the concrete overload would narrow. the specific-beats-generic rule must not
    // pre-empt that, or the call silently loses precision
    const std::vector<FunctionCandidate> candidates = {
        candidate({ t_float64 }, true),
        candidate({ t_int32 }),
    };

    auto result = match(candidates, { t_float64 });
    REQUIRE( result.outcome == FunctionMatch::Outcome::t_resolved );
    REQUIRE( result.decl == candidates[0].decl );
}

TEST_CASE("an undetermined argument is neutral, not a tiebreaker", "[fnmatch]")
{
    const std::vector<FunctionCandidate> candidates = {
        candidate({ t_int32, t_int32 }),
        candidate({ t_int32, t_float64 }),
    };

    // the second argument says nothing, so it can neither separate the candidates nor condemn
    // them. that is undecidable - a later pass may know more - and deliberately not "ambiguous",
    // which would be a claim that the program is wrong
    REQUIRE( match(candidates, { t_int32, ValueType::make_unknown() }).outcome == FunctionMatch::Outcome::t_undecidable );

    // an argument that *does* carry a type still separates them, undetermined neighbours or not
    const std::vector<FunctionCandidate> separable = {
        candidate({ t_int32, t_bool }),
        candidate({ t_float64, t_bool }),
    };
    auto decided = match(separable, { t_int32, t_bool });
    REQUIRE( decided.outcome == FunctionMatch::Outcome::t_resolved );
    REQUIRE( decided.decl == separable[0].decl );

    // and an int64 argument is a conversion to both, so those two tie on real information
    REQUIRE( match(separable, { t_int64, t_bool }).outcome == FunctionMatch::Outcome::t_ambiguous );
}

TEST_CASE("a promotion beats a conversion, and an exact match beats both", "[fnmatch]")
{
    const std::vector<FunctionCandidate> widen_or_cross = {
        candidate({ t_int64 }),
        candidate({ t_float64 }),
    };

    // int32 into int64 keeps both the value and the family; into float64 it changes families.
    // without the promotion tier these two ranked identically and the call was ambiguous
    REQUIRE( match(widen_or_cross, { t_int32 }).decl == widen_or_cross[0].decl );
    REQUIRE( match(widen_or_cross, { t_float32 }).decl == widen_or_cross[1].decl );

    const std::vector<FunctionCandidate> exact_or_promote = {
        candidate({ t_int64 }),
        candidate({ t_int32 }),
    };
    REQUIRE( match(exact_or_promote, { t_int32 }).decl == exact_or_promote[1].decl );

    // a narrowing and a sign change are both plain conversions, so they genuinely tie
    const std::vector<FunctionCandidate> equally_lossy = {
        candidate({ t_int16 }),
        candidate({ t_uint32 }),
    };
    REQUIRE( match(equally_lossy, { t_int32 }).outcome == FunctionMatch::Outcome::t_ambiguous );
}

TEST_CASE("no candidates at all is distinct from none matching", "[fnmatch]")
{
    // the caller turns this one into UnknownFunction and the other into NoMatchingOverload -
    // a name nobody declared is a different mistake from a name declared differently
    REQUIRE( match({}, { t_int32 }).outcome == FunctionMatch::Outcome::t_no_candidates );
}

TEST_CASE("a rejected slot drops the candidate before argument_fit waits", "[fnmatch]")
{
    FunctionCandidate fillable = candidate({ t_int32 });
    fillable.argument_types = { t_int32 };

    FunctionCandidate unfillable = candidate({ t_int32 });
    unfillable.argument_types = { ValueType::make_unknown() };

    // unknown vs int32 waits, so both remain possible
    REQUIRE( AST::match_function({ fillable, unfillable }).outcome == FunctionMatch::Outcome::t_undecidable );

    // bound_slots already knows this dest cannot fill; waiting would keep it forever
    unfillable.rejected = { true };
    REQUIRE( AST::match_function({ fillable, unfillable }).outcome == FunctionMatch::Outcome::t_resolved );
}

TEST_CASE("a short callback's parameters pick an overload before the omitted return", "[fnmatch]")
{
    // `(int32 $a) => expr` is function<unknown(int32)>. that used to score t_none against every
    // function<R(P...)> because the unknown return failed equality, so two overloads that
    // differed only in the callback's parameters both rejected the short form
    const ValueType short_cb = ValueType::make_callable(ValueType::make_unknown(), { t_int32 });
    const ValueType one_param = ValueType::make_callable(t_int32, { t_int32 });
    const ValueType two_params = ValueType::make_callable(t_int32, { t_int32, t_int32 });

    REQUIRE( AST::argument_fit(short_cb, nullptr, one_param) == ArgumentFit::t_undetermined );
    REQUIRE( AST::argument_fit(short_cb, nullptr, two_params) == ArgumentFit::t_none );
    REQUIRE( AST::argument_fit(one_param, nullptr, one_param) == ArgumentFit::t_exact );
    REQUIRE( AST::argument_fit(one_param, nullptr, two_params) == ArgumentFit::t_none );
    REQUIRE( AST::argument_fit(one_param, nullptr, ValueType::make_const(one_param)) == ArgumentFit::t_widening );

    const std::vector<FunctionCandidate> candidates = {
        candidate({ one_param }),
        candidate({ two_params }),
    };

    REQUIRE( match(candidates, { short_cb }).outcome == FunctionMatch::Outcome::t_resolved );
}
