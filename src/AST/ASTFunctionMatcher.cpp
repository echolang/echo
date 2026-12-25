#include "AST/ASTFunctionMatcher.h"

#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"

#include <fmt/core.h>

#include <algorithm>

namespace
{
    // a candidate that survived filtering, with the per-argument fits it survived on
    struct Viable
    {
        const AST::FunctionCandidate *candidate;
        std::vector<AST::ArgumentFit> fits;
    };

    bool wraps_at(const Viable &v, size_t i)
    {
        return AST::arrival_wraps_optional(
            v.candidate->argument_types[i],
            v.candidate->parameter_types[i]
        );
    }

    // one type, whatever borrow and `const` stand around it
    bool same_place_type(const AST::ValueType &a, const AST::ValueType &b)
    {
        const AST::ValueType left = a.is_pointer() ? a.pointee() : a;
        const AST::ValueType right = b.is_pointer() ? b.pointee() : b;

        return AST::ValueType::make_mutable(left) == AST::ValueType::make_mutable(right);
    }

    // "is `a` at least as good as `b` on every argument, and better on at least one" - the
    // Pareto comparison. arguments that told us nothing are skipped on both sides, so they can
    // neither break a tie nor create one
    //
    // wrapping is a second key on the same payload rank: `g(string)` and `g(string?)` both score
    // t_exact for `'a'`, and the one that does not wrap wins. a rank of its own would flatten
    // wrap-of-exact with wrap-of-promotion, so `f(int32?)` vs `f(int64?)` for an int32 would tie
    bool strictly_better(const Viable &a, const Viable &b)
    {
        bool better_somewhere = false;

        if (a.fits.size() != b.fits.size()) {
            return false;
        }

        for (size_t i = 0; i < a.fits.size(); i++) {
            if (a.fits[i] == AST::ArgumentFit::t_undetermined || b.fits[i] == AST::ArgumentFit::t_undetermined) {
                continue;
            }

            // the enum is ordered best to worst, so a smaller value is a better fit
            if (a.fits[i] > b.fits[i]) {
                return false;
            }

            if (a.fits[i] < b.fits[i]) {
                better_somewhere = true;
                continue;
            }

            const bool a_wraps = wraps_at(a, i);
            const bool b_wraps = wraps_at(b, i);

            if (a_wraps && !b_wraps) {
                return false;
            }

            if (!a_wraps && b_wraps) {
                better_somewhere = true;
            }
        }

        return better_somewhere;
    }
}

bool AST::could_meet(const ValueType &from, const ValueType &to)
{
    const auto peeled = [](ValueType type) {
        while (true) {
            if (type.is_pointer()) {
                type = ValueType(type.pointee());
            }
            else if (type.is_wrapped_optional()) {
                type = ValueType(type.optional_payload());
            }
            else {
                return type;
            }
        }
    };

    const ValueType a = peeled(from);
    const ValueType b = peeled(to);

    if (a.is_unknown() || b.is_unknown() || a.is_type_param() || b.is_type_param()) {
        return true;
    }

    if (!contains_type_param(a) && !contains_type_param(b)) {
        return ValueType::make_mutable(a) == ValueType::make_mutable(b);
    }

    if (a.is_inline_array() != b.is_inline_array() || a.has_complex_type() != b.has_complex_type()) {
        return false;
    }

    if (a.is_inline_array()) {
        return could_meet(a.array_element(), b.array_element()) && could_meet(a.array_length(), b.array_length());
    }

    if (!a.has_complex_type()) {
        return true;
    }

    const ComplexType *left = a.get_complex_type();
    const ComplexType *right = b.get_complex_type();

    if (left->template_or_self() != right->template_or_self()) {
        return false;
    }

    const size_t shared = std::min(left->instantiation_args.size(), right->instantiation_args.size());

    for (size_t i = 0; i < shared; i++) {
        if (!could_meet(left->instantiation_args[i], right->instantiation_args[i])) {
            return false;
        }
    }

    return true;
}

AST::FunctionMatch AST::match_function(const std::vector<AST::FunctionCandidate> &candidates)
{
    FunctionMatch result;

    // every "this one wins" exit goes through here, so a resolved match is filled in one way only
    const auto resolved = [&result](FunctionDeclNode *decl) {
        result.decl = decl;
        result.outcome = FunctionMatch::Outcome::t_resolved;
        return result;
    };

    if (candidates.empty()) {
        result.outcome = FunctionMatch::Outcome::t_no_candidates;
        return result;
    }

    // 1. arity
    std::vector<const FunctionCandidate *> by_arity;
    for (const auto &candidate : candidates) {
        if (candidate.parameter_types.size() == candidate.argument_types.size()) {
            by_arity.push_back(&candidate);
        }
    }

    if (by_arity.empty()) {
        result.outcome = FunctionMatch::Outcome::t_no_viable;
        for (const auto &candidate : candidates) {
            result.tied.push_back(candidate.decl);
        }
        return result;
    }

    // 2. the single-candidate short circuit. deliberately before any type check: with one
    // candidate there is nothing to choose between, and letting a type mismatch fall through to
    // the type checker keeps its located, argument-numbered diagnostic as the thing the user sees
    //
    // **not while an argument still names a type parameter.** `describe($v)` inside
    // `show<T>(T $v)` has one candidate `describe(int32)` and binding it here stamps
    // that decl onto every clone, so a consumer's `describe(Point)` never gets a look.
    // a written `null` or a shorthand is unknown, not a parameter - those still bind so
    // CallResolver can type them
    if (by_arity.size() == 1) {
        const FunctionCandidate *only = by_arity.front();

        for (const ValueType &type : only->argument_types) {
            if (contains_type_param(type)) {
                result.outcome = FunctionMatch::Outcome::t_undecidable;
                result.tied.push_back(only->decl);
                return result;
            }
        }

        return resolved(only->decl);
    }

    // 3. score, dropping anything an argument cannot reach at all
    std::vector<Viable> viable;

    // the candidates a type in a parameter's place could still bring in, or take back
    std::vector<FunctionDeclNode *> open;
    for (const auto *candidate : by_arity) {
        if (candidate->may_match_later) {
            open.push_back(candidate->decl);
            continue;
        }

        Viable scored { candidate, {} };
        bool fits = true;
        bool depends = false;

        const std::vector<ValueType> &arg_types = candidate->argument_types;
        const std::vector<ExprNode *> &arg_exprs = candidate->arguments;
        const std::vector<bool> &rejected = candidate->rejected;

        for (size_t i = 0; i < arg_types.size(); i++) {
            if (i < rejected.size() && rejected[i]) {
                fits = false;
                break;
            }

            auto *expr = i < arg_exprs.size() ? arg_exprs[i] : nullptr;
            const auto fit = argument_fit(arg_types[i], expr, candidate->parameter_types[i]);

            // what a type parameter scores is every type's answer only where the shapes agree
            const bool decided_later = contains_type_param(arg_types[i])
                && (fit == ArgumentFit::t_none || fit == ArgumentFit::t_undetermined)
                && !same_place_type(arg_types[i], candidate->parameter_types[i])
                && could_meet(arg_types[i], candidate->parameter_types[i]);

            if (decided_later) {
                depends = true;
                continue;
            }

            if (fit == ArgumentFit::t_none) {
                fits = false;
                break;
            }

            scored.fits.push_back(fit);
        }

        if (fits && depends) {
            open.push_back(candidate->decl);
        }
        else if (fits) {
            viable.push_back(std::move(scored));
        }
    }

    if (!open.empty()) {
        result.outcome = FunctionMatch::Outcome::t_undecidable;
        result.tied = std::move(open);

        for (const Viable &v : viable) {
            result.tied.push_back(v.candidate->decl);
        }

        return result;
    }

    if (viable.empty()) {
        result.outcome = FunctionMatch::Outcome::t_no_viable;
        for (const auto *candidate : by_arity) {
            result.tied.push_back(candidate->decl);
        }
        return result;
    }

    // 4. Pareto: keep the candidates nothing beats
    //
    // this comes *before* the generic tiebreak below, and the order matters. how well each
    // argument fits is a statement about the call; "concrete or template" is a statement about
    // the declaration, and only gets a say once the call itself cannot tell them apart
    // reversed, `pick<T>(T)` and `pick(int32)` called with a float64 would resolve to the
    // concrete one and silently narrow, when the template matched the argument exactly
    std::vector<const Viable *> best;
    for (const auto &v : viable) {
        const bool beaten = std::any_of(viable.begin(), viable.end(), [&](const Viable &other) {
            return &other != &v && strictly_better(other, v);
        });

        if (!beaten) {
            best.push_back(&v);
        }
    }

    if (best.size() == 1) {
        return resolved(best.front()->candidate->decl);
    }

    // 5. a concrete overload settles a tie against a template. a template matches a whole family
    // of calls, so when it fits exactly as well as a function written for this one, the specific
    // one is what the author meant. narrowing only when something survives it, so a tie between
    // templates alone stays a tie rather than emptying the set
    std::vector<const Viable *> concrete;
    for (const auto *v : best) {
        if (!v->candidate->is_generic) {
            concrete.push_back(v);
        }
    }

    if (!concrete.empty()) {
        best = std::move(concrete);

        if (best.size() == 1) {
            return resolved(best.front()->candidate->decl);
        }
    }

    for (const auto *v : best) {
        result.tied.push_back(v->candidate->decl);
    }

    // 6. an undetermined argument is the difference between "the program is wrong" and "we
    // cannot tell yet". if any survivor was scored on an argument that had no type, a later
    // pass may still separate them, so this is not reported as an error here
    const bool waiting_on_a_type = std::any_of(best.begin(), best.end(), [](const Viable *v) {
        return std::any_of(v->fits.begin(), v->fits.end(), [](ArgumentFit fit) {
            return fit == ArgumentFit::t_undetermined;
        });
    });

    result.outcome = waiting_on_a_type
        ? FunctionMatch::Outcome::t_undecidable
        : FunctionMatch::Outcome::t_ambiguous;

    return result;
}

std::string AST::describe_operands(const std::vector<AST::ValueType> &operand_types)
{
    if (operand_types.empty()) {
        return "these operands";
    }

    std::string buffer;

    for (size_t i = 0; i < operand_types.size(); i++) {
        if (i > 0) {
            buffer += i + 1 == operand_types.size() ? " and " : ", ";
        }

        buffer += fmt::format("a '{}'", operand_types[i].get_type_desciption());
    }

    return buffer;
}

std::string AST::describe_candidates(const std::vector<AST::FunctionDeclNode *> &candidates)
{
    std::string buffer;

    for (const auto *candidate : candidates) {
        if (candidate == nullptr) {
            continue;
        }

        buffer += "\n  " + candidate->signature_description();
    }

    return buffer;
}
