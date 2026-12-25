#ifndef ASTINSTANTIATION_H
#define ASTINSTANTIATION_H

#pragma once

#include "AST/ASTTypeParam.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"

#include <optional>
#include <string>
#include <vector>

namespace AST
{
    class Collector;
    class ExprNode;
    class FunctionCallExprNode;

    // how a template answers a call. declaration order is best to worst
    enum class InstantiationFit
    {
        // every type parameter came out bound to a concrete type and satisfies its constraint, so
        // the substitution can be used on the template's signature and the instance it names is
        // known
        t_yes,

        // nothing contradicted the template, but some parameter is not decided yet because an
        // argument had no type to bind it from. this is the ordinary state of a call written
        // *inside* an un-instantiated template body - `fac($n - 1)` where `$n` is `T` - which the
        // fixpoint answers later. the substitution is incomplete and must not be substituted with
        t_maybe,

        // the template cannot apply to these arguments at all
        t_no,
    };

    // what a diagnostic would blame, when there is a diagnostic to write
    //
    // this is a *separate* ordering from `fit`, over the same facts, and the difference is the
    // point: `fit` is asked by overload resolution, which only wants to know whether the candidate
    // is in or out, while `blame` is asked by the monomorphizer, which has to name something. they
    // disagree about a shape mismatch (`t_argument_shape`) and agree that a later typed argument
    // replacing a concrete binding (`t_conflicting_binding`) is out
    enum class InstantiationBlame
    {
        // nothing to blame
        n_none,

        // the call passes a different number of arguments than the template takes
        t_argument_count,

        // `foo<int32, float64>(...)` named *more* type arguments than the template has *own*
        // type parameters. fewer is a prefix: `make<Handle>(7)` binds T and infers A. a method's
        // inherited prefix cannot be spelled at a call site, so it is not counted here
        t_type_argument_count,

        // two typed arguments bind the same parameter to different concrete types.
        // `pick($int32, $int64)` is the shape: T is int32 from the first, and the second would
        // bind int64. the monomorphizer reports this rather than instantiating `pick<int32>`
        // and silently narrowing. a deferred literal that disagrees stays `t_argument_shape`,
        // so `pick($small, 9223372036854775807)` can still IntegerOverflow against the instance
        //
        // `param` is the parameter, `bound` is what already won, `argument` is the later one
        t_conflicting_binding,

        // `unify_type` could not reconcile argument `argument` with its parameter, so no
        // substitution makes this argument fit
        //
        // ranked *last* of everything, and deliberately: an argument that does not fit is
        // AST::TypeChecker's diagnostic, reported against the substituted signature with the
        // argument's number in it. the other parameters may still decide the instance perfectly
        // well, which is why `type_arguments` can be filled while `fit` is `t_no` - the
        // monomorphizer instantiates through this blame rather than reporting it
        t_argument_shape,

        // `param` never got a binding, and no later round will give it one: it appears nowhere the
        // arguments could bind it from, and every argument that exists had a type to be read.
        // `pick<T, U>(T $x)` is the shape - `U` is unreachable
        t_unbound_parameter,

        // `param` is not decided *yet*: it is bound to something still mentioning a type parameter,
        // or unbound while an argument that could bind it has no type, or it belongs to a receiver
        // that is not resolved. this is the ordinary state of a call inside an un-instantiated
        // template body, and the reason a generic body is never instantiated as `Box<T>`
        t_undecided_parameter,

        // `param` is bound to `bound`, which its constraint does not allow
        t_constraint,
    };

    // the whole answer to "could a call with these arguments instantiate this template, and if not,
    // what is to blame"
    //
    // side-effect free by design: nothing here reports, records an issue or mutates a declaration,
    // which is what lets the parser ask it of a candidate it is about to discard. a template that
    // fails is simply not in the overload set, so a type constraint reads as an overload filter
    // rather than as an error the user has to work around - while the monomorphizer, asking the
    // same question of a call it has already committed to, reads the blame fields and reports
    struct Instantiation
    {
        InstantiationFit fit = InstantiationFit::t_no;
        InstantiationBlame blame = InstantiationBlame::n_none;

        // t_unbound_parameter, t_undecided_parameter, t_constraint, t_conflicting_binding
        const TypeParamDecl *param = nullptr;

        // t_constraint: what the parameter was bound to. t_conflicting_binding: the
        // concrete type that already won
        ValueType bound;

        // t_constraint: the `where` clause that refused, null when it was the parameter's own constraint
        const FunctionDeclNode::WhereClause *where_clause = nullptr;

        const std::string &constraint_label() const {
            if (where_clause != nullptr) {
                return where_clause->spelling;
            }

            static const std::string empty;
            return param != nullptr ? param->constraint_spelling : empty;
        }

        const std::vector<ValueType> &constraint_atoms() const {
            return where_clause != nullptr ? where_clause->atoms : param->constraint;
        }

        // t_argument_shape, t_conflicting_binding: which argument, indexed into the call's
        // argument list
        size_t argument = 0;

        // the identity of the instance this call names: every type parameter bound to a concrete
        // type, in *declaration* order, which is the order that identifies an instantiation.
        // unification binds in argument order, so this is not that order
        //
        // filled whenever every parameter is decided, **independently of `fit`** - see
        // InstantiationBlame::t_argument_shape for why those are different questions
        std::vector<ValueType> type_arguments;

        // is `type_arguments` the answer? false while any parameter is unbound or bound to
        // something not concrete
        bool decided = false;

        // what bound, keyed by declaration. complete only when `decided`
        TypeSubstitution bindings;
    };

    // the owner's type parameters for a static or constructor: no args[0] to unify against.
    // `result<T, E>::ok(T $v)` binds E from the named owner. empty while `owner` still names a
    // type parameter
    TypeSubstitution static_owner_bindings(const FunctionDeclNode *tmpl, const ValueType &owner);

    // a default's interface parameters, bound from the receiver's conformance (`Cargo : Stack<string>` binds `T`)
    TypeSubstitution default_receiver_bindings(
        const FunctionDeclNode *tmpl,
        const ValueType &receiver,
        TypeRegistry &registry
    );

    // instantiate from argument types plus any explicit type args. `argument_defers` marks untyped
    // literals so `pick(0, $n)` over a `usize $n` does not bind T=int32. `static_owner` seeds a
    // static / constructor; unknown otherwise. constructors read `<...>` as the type's arguments
    Instantiation can_instantiate(
        const FunctionDeclNode *tmpl,
        const std::vector<ValueType> &argument_types,
        TypeRegistry &registry,
        const std::vector<ValueType> &explicit_type_args = {},
        const ValueType &static_owner = ValueType::make_unknown(),
        const std::vector<bool> &argument_defers = {},
        bool finalizing = false
    );

    // the same question asked of a call node: argument types are read off the arguments, type
    // arguments off `explicit_type_args`. for a caller that has not already got the argument types
    // in hand - AST::CallResolver has, since the matcher needs them too. `collector` is what
    // bound_slots asks for collection fill, the same object ranking uses. `finalizing` makes an
    // inherited param of a written template owner unbound: dest-seeding has had its chance
    Instantiation can_instantiate(
        const FunctionDeclNode *tmpl,
        const FunctionCallExprNode &call,
        Collector &collector,
        bool finalizing = false
    );

    // true when any argument still names a type parameter, so finalize stays silent: the call
    // sits in an un-instantiated template, and the clone reports with concrete types
    bool arguments_mention_a_type_param(const std::vector<ExprNode *> &arguments);

    // arguments, constructed_type, static_owner, or an explicit `<R>` on `Link<R>()`
    bool call_mentions_a_type_param(const FunctionCallExprNode &call);

    // how a call's types are read, in one place: an argument slot or type node left null by a failed
    // parse counts as unknown rather than as absent, so the vectors stay positional and every reader
    // agrees about what a hole means. shared by the call-node overload of `can_instantiate` and by
    // AST::CallResolver, which needs the argument types for the matcher as well
    std::vector<ValueType> argument_types_of(const FunctionCallExprNode &call);
    std::vector<ValueType> explicit_type_args_of(const FunctionCallExprNode &call);

    // and which of them are AST::is_untyped_literal, in the same positional shape. read off the nodes
    // here rather than at each caller so the two that ask can_instantiate cannot disagree about it
    std::vector<bool> argument_defers_of(const FunctionCallExprNode &call);

    // one ask of the constraint rule. `violation` is the first parameter a concrete argument
    // missed. `pending` is a parameter whose atom still names a type parameter after
    // substitution, which is not an admission: the instantiation stays undecided while a
    // binding is still open, and becomes `violation` once every argument is concrete.
    // `where_clause` is set when the miss came from one, and is the function's own
    struct ConstraintJudgement
    {
        std::optional<size_t> violation;
        std::optional<size_t> pending;
        const FunctionDeclNode::WhereClause *where_clause = nullptr;
    };

    // **the** constraint rule, for a parameter's own constraint and for a function's `where`
    // clauses. one substitution, one notion of pending.
    //
    // a bare type parameter is not a violation - it is judged once something is substituted for it.
    // shared with the struct-template mirror in Parser::parse_type, so `Vec<bool>` and
    // `only_numbers(true)` are rejected by one rule and differ only in the message they get.
    //
    // `where_clauses` is the function's `where` list, judged against the same `params`. empty
    // is a type with no `where` — a struct application, an array literal — not a request to
    // skip a clause the function has. pass `tmpl->where_clauses`, never a pointer to the
    // function: a forgotten argument used to drop every clause
    ConstraintJudgement first_constraint_violation(
        const std::vector<TypeParamDecl *> &params,
        const std::vector<ValueType> &args,
        TypeRegistry &registry,
        const std::vector<FunctionDeclNode::WhereClause> &where_clauses = {}
    );
};

#endif
