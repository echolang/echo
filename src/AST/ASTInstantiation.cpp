#include "AST/ASTInstantiation.h"

#include "AST/ASTArgumentBind.h"
#include "AST/ASTArgumentFit.h"
#include "AST/ASTCFunction.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConformance.h"
#include "AST/ASTLiteralTyping.h"

#include "AST/ASTTypeParam.h"
#include "AST/ASTTypeUnify.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/VarDeclNode.h"

#include <algorithm>
#include <cassert>
#include <optional>
#include <ranges>

namespace AST
{
    namespace
    {
        Instantiation rejected(InstantiationBlame blame)
        {
            Instantiation result;
            result.fit = InstantiationFit::t_no;
            result.blame = blame;
            return result;
        }

        bool fits_existing_binding(
            const ValueType &param,
            const ValueType &argument,
            const TypeSubstitution &bindings,
            TypeRegistry &registry
        )
        {
            const ValueType expected = substitute_type(param, bindings, registry);
            if (contains_type_param(expected)) {
                return false;
            }

            const ArgumentFit fit = argument_fit(argument, nullptr, expected);
            if (fit != ArgumentFit::t_none && fit != ArgumentFit::t_conversion) {
                return true;
            }

            // argument_fit needs the expression for t_declared_conversion; instantiate has types
            // only. the instance still coerces, the same as a wrap into an existing binding
            return implicit_conversion_for(argument, nullptr, expected) != nullptr;
        }

        // `&$object` for a parameter already bound to a `weak` of its class
        bool lends_what_is_bound_weak(const ValueType &param, const ValueType &argument, const TypeSubstitution &bindings)
        {
            const ValueType *bound = param.is_type_param() ? bindings.lookup(param.get_type_param()) : nullptr;

            return bound != nullptr && bound->is_weak() && argument.is_pointer() && !argument.is_nullable()
                && ValueType::make_mutable(argument.pointee()) == ValueType::make_mutable(bound->weak_target());
        }

        bool substitutions_agree(const TypeSubstitution &a, const TypeSubstitution &b)
        {
            if (a.size() != b.size()) {
                return false;
            }

            for (const auto &binding : a.bindings) {
                const ValueType *other = b.lookup(binding.first);
                if (other == nullptr || *other != binding.second) {
                    return false;
                }
            }

            return true;
        }

        bool binding_conflict(
            const ValueType &param,
            const ValueType &argument,
            const TypeSubstitution &bindings,
            const TypeParamDecl *&conflicting_param,
            ValueType &conflicting_bound
        )
        {
            TypeSubstitution fresh;
            if (!unify_type(param, argument, fresh)) {
                return false;
            }

            for (const auto &binding : fresh.bindings) {
                const ValueType *existing = bindings.lookup(binding.first);
                if (existing == nullptr
                    || contains_type_param(*existing)
                    || *existing == binding.second) {
                    continue;
                }

                conflicting_param = binding.first;
                conflicting_bound = *existing;
                return true;
            }

            return false;
        }
    }

    // how a union of atoms answers one argument, after substitution
    enum class AtomHold
    {
        // one atom admitted the argument, or the list was empty
        t_holds,

        // nothing admitted it, and an atom still names a type parameter. not a refusal:
        // `B : Cmp<A>` stays open while A is unbound. also not an admission
        t_pending,

        // every atom was concrete and missed
        t_violates,
    };

    // one atom of a union, after substitution. true when it admits `arg`. an atom that still
    // names a type parameter sets `pending` and does not admit, so `B : Cmp<A>` does not
    // refuse B while A is still unbound and does not count as a hold either
    static bool atom_admits(
        const ValueType &atom,
        const ValueType &arg,
        const TypeSubstitution &subst,
        TypeRegistry &registry,
        bool &pending
    )
    {
        ValueType concrete = atom;

        if (contains_type_param(atom)) {
            concrete = substitute_type(atom, subst, registry);
        }

        if (contains_type_param(concrete)) {
            pending = true;
            return false;
        }

        std::vector<ValueType> one { concrete };
        return constraint_admits(one, arg);
    }

    static AtomHold atoms_hold(
        const std::vector<ValueType> &atoms,
        const ValueType &arg,
        const TypeSubstitution &subst,
        TypeRegistry &registry
    )
    {
        if (atoms.empty()) {
            return AtomHold::t_holds;
        }

        bool pending = false;

        for (const ValueType &atom : atoms) {
            if (atom_admits(atom, arg, subst, registry, pending)) {
                return AtomHold::t_holds;
            }
        }

        return pending ? AtomHold::t_pending : AtomHold::t_violates;
    }

    static TypeSubstitution substitution_of(
        const std::vector<TypeParamDecl *> &params,
        const std::vector<ValueType> &args
    )
    {
        TypeSubstitution subst;
        const size_t count = std::min(params.size(), args.size());

        for (size_t i = 0; i < count; i++) {
            // an unknown slot left in the substitution would rebuild `Cmp<T>` as
            // `Cmp<unknown>`, and that is a different question from "A is not bound yet"
            if (!args[i].is_unknown()) {
                subst.bind(params[i], args[i]);
            }
        }

        return subst;
    }

    // true when this argument is a concrete miss or a pending atom, and a miss should stop
    // the walk. `where_clause` null is the parameter's own constraint
    static bool judge_constraint(
        ConstraintJudgement &result,
        size_t index,
        const TypeParamDecl *param,
        const ValueType &arg,
        const std::vector<ValueType> &atoms,
        const TypeSubstitution &subst,
        TypeRegistry &registry,
        const FunctionDeclNode::WhereClause *where_clause
    )
    {
        // a bare type parameter is the one argument whose answer genuinely is not knowable yet:
        // it stands for whatever the enclosing template will be instantiated with, and is judged
        // then. `Box<T>` is deliberately not that case - it will be a Box whatever T becomes, so
        // its answer is already decided
        //
        // unknown carries no information at all, and a program that got one here has already been
        // told why - a constraint error on top would blame one typo twice. void is a real type
        // argument and is judged like any other
        if (arg.is_type_param() || arg.is_unknown()) {
            return false;
        }

        auto violate = [&]() {
            result.violation = index;

            if (where_clause != nullptr) {
                result.where_clause = where_clause;
            }

            return true;
        };

        // a value parameter is constrained by the integer type it was declared with, which
        // allows() owns. a `where` clause is atoms on top of that, not a replacement for it
        if (param->is_value_param()) {
            if (!param->allows(arg)) {
                return violate();
            }

            if (where_clause == nullptr) {
                return false;
            }
        } else if (arg.is_const_value()) {
            // a number where a type was required. allows() refuses this ahead of the atoms;
            // an empty constraint would otherwise admit it
            return violate();
        }

        switch (atoms_hold(atoms, arg, subst, registry)) {
        case AtomHold::t_holds:
            return false;

        case AtomHold::t_pending:
            if (!result.pending.has_value()) {
                result.pending = index;

                result.where_clause = where_clause;
            }

            return false;

        case AtomHold::t_violates:
            return violate();
        }

        assert(false);
        return violate();
    }

    static bool arguments_are_concrete(
        const std::vector<TypeParamDecl *> &params,
        const std::vector<ValueType> &args
    )
    {
        if (args.size() < params.size()) {
            return false;
        }

        const size_t count = params.size();

        for (size_t i = 0; i < count; i++) {
            if (is_undetermined_type(args[i])) {
                return false;
            }
        }

        return true;
    }

    ConstraintJudgement first_constraint_violation(
        const std::vector<TypeParamDecl *> &params,
        const std::vector<ValueType> &args,
        TypeRegistry &registry,
        const std::vector<FunctionDeclNode::WhereClause> &where_clauses
    )
    {
        ConstraintJudgement result;
        const size_t count = std::min(params.size(), args.size());
        const TypeSubstitution subst = substitution_of(params, args);

        for (size_t i = 0; i < count; i++) {
            if (judge_constraint(
                result,
                i,
                params[i],
                args[i],
                params[i]->constraint,
                subst,
                registry,
                nullptr
            )) {
                return result;
            }
        }

        for (const FunctionDeclNode::WhereClause &clause : where_clauses) {
            // the parser refuses a name that is not one of this function's parameters,
            // so a miss here is a broken declaration rather than a clause to skip
            assert(clause.index < params.size());
            assert(params[clause.index] == clause.param);

            if (clause.index >= args.size()) {
                continue;
            }

            if (judge_constraint(
                result,
                clause.index,
                clause.param,
                args[clause.index],
                clause.atoms,
                subst,
                registry,
                &clause
            )) {
                return result;
            }
        }

        // every argument is concrete and an atom still names a parameter. substitution
        // had its chance — the parameter the atom names is not one of these bindings —
        // so the constraint does not hold. leaving it pending would admit the call
        if (!result.violation.has_value()
            && result.pending.has_value()
            && arguments_are_concrete(params, args)) {
            result.violation = result.pending;
            result.pending.reset();
        }

        return result;
    }

    TypeSubstitution static_owner_bindings(const FunctionDeclNode *tmpl, const ValueType &owner)
    {
        // a static and a constructor both have no receiver. the inherited prefix is the owner's
        // own parameter list, and `T(...)` after substitution is `box<YetAnotherOne>(...)`, so T
        // comes from the constructed type rather than from the argument
        if (tmpl == nullptr || !owner.has_complex_type()
            || (!tmpl->is_static_method() && !tmpl->is_constructor())) {
            return {};
        }

        // the owner's *instantiation* is what says what its parameters are. an owner that is still a
        // template - `result<T, E>` inside its own body, or inside a generic that has not been
        // instantiated - carries none, and binding nothing is what keeps that a not-yet
        const std::vector<ValueType> &args = owner.get_complex_type()->instantiation_args;
        const size_t inherited = tmpl->inherited_type_param_count;
        TypeSubstitution bindings;

        for (size_t i = 0; i < inherited && i < args.size() && i < tmpl->type_parameters.size(); i++) {
            if (!is_undetermined_type(args[i])) {
                bindings.bind(tmpl->type_parameters[i], args[i]);
            }
        }

        return bindings;
    }

    TypeSubstitution default_receiver_bindings(
        const FunctionDeclNode *tmpl,
        const ValueType &receiver,
        TypeRegistry &registry
    )
    {
        if (tmpl == nullptr || !tmpl->is_default()) {
            return {};
        }

        const ValueType conformer = target_type_of(receiver);

        if (!conformer.has_complex_type()) {
            return {};
        }

        // the conformance's args stop short of `Self`, which unifying the receiver binds
        const std::vector<ValueType> conformances =
            conformances_matching_template(conformer.get_complex_type(), tmpl->owner_type);

        if (conformances.empty()) {
            return {};
        }

        TypeSubstitution bindings;

        for (const auto &[param, bound] :
             conformance_bindings(conformer.get_complex_type(), conformances.front(), registry).substitution.bindings) {
            if (!is_undetermined_type(bound)) {
                bindings.bind(param, bound);
            }
        }

        return bindings;
    }

    Instantiation can_instantiate(
        const FunctionDeclNode *tmpl,
        const std::vector<ValueType> &argument_types,
        TypeRegistry &registry,
        const std::vector<ValueType> &explicit_type_args,
        const ValueType &static_owner,
        const std::vector<bool> &argument_defers,
        bool finalizing
    )
    {
        Instantiation result;

        // **the static's substitute for a receiver**, seeded before anything is inferred so that every
        // arm below reads it exactly as it reads what argument 0 bound. see static_owner_bindings
        // a default's are seeded from the receiver's conformance the same way
        result.bindings = tmpl->is_default() && !argument_types.empty()
            ? default_receiver_bindings(tmpl, argument_types[0], registry)
            : static_owner_bindings(tmpl, static_owner);

        // which argument's shape could not be reconciled. collected rather than returned on, so
        // that the parameters can still be judged - a template with one bad argument is usually
        // still a template naming a perfectly good instance, and the type checker is the one that
        // reports the argument
        std::optional<size_t> mismatched_argument;

        // a later typed argument that would bind a parameter already seated to a different
        // concrete type. deferred literals stay on mismatched_argument so a huge one can still
        // IntegerOverflow against the instance
        std::optional<size_t> conflicting_argument;
        const TypeParamDecl *conflicting_param = nullptr;
        ValueType conflicting_bound;

        // did an argument with no type yet decline to bind anything? it is the difference between
        // the two unresolved blames: a parameter nothing *can* bind is a "cannot infer", while one
        // that an untyped argument would have bound is a not-yet, and the fixpoint answers it
        bool saw_untyped_argument = false;

        // constructors invert what `<...>` means: `Box<int32>(5)` names the *type*, so the
        // arguments bind the inherited prefix. a method's `$b->map<float64>()` names the method's
        // own parameters, and the owner's T comes from the receiver
        bool infer_from_arguments = false;

        if (!explicit_type_args.empty() && tmpl->is_constructor()) {
            if (explicit_type_args.size() != tmpl->inherited_type_param_count) {
                return rejected(InstantiationBlame::t_type_argument_count);
            }

            for (size_t i = 0; i < explicit_type_args.size() && i < tmpl->type_parameters.size(); i++) {
                result.bindings.bind(
                    tmpl->type_parameters[i],
                    retype_const_generic(*tmpl->type_parameters[i], explicit_type_args[i])
                );
            }

            if (tmpl->args.size() != argument_types.size()) {
                return rejected(InstantiationBlame::t_argument_count);
            }

            infer_from_arguments = true;
        } else if (!explicit_type_args.empty()) {
            // explicit type arguments win: foo<int>(...)
            //
            // a method carries its owner's parameters ahead of its own, and only the *own* ones can
            // be spelled at the call site: `$b->map<float64>()` says nothing about Box's T, which
            // the receiver already fixes
            //
            // **a prefix is allowed.** `make<Handle>(7)` names T and leaves A to the argument.
            // more than the own count is still a refusal - there is nothing a third name could bind.
            // fewer than the own count infers the tail, which is why the argument walk runs
            const size_t inherited = tmpl->inherited_type_param_count;
            const size_t own = tmpl->own_type_param_count();

            if (explicit_type_args.size() > own) {
                return rejected(InstantiationBlame::t_type_argument_count);
            }

            // the owner's parameters come from the receiver, which is argument 0. inferred rather
            // than read off the receiver's instantiation_args so there is one binding rule: the
            // receiver parameter is `Box<T>&` and unify_type already descends a generic application
            if (inherited > 0 && !argument_types.empty() && !tmpl->args.empty() && tmpl->args[0]->has_type()) {
                unify_type(tmpl->args[0]->type(), argument_types[0], result.bindings);
            }

            for (size_t i = 0; i < explicit_type_args.size(); i++) {
                result.bindings.bind(
                    tmpl->type_parameters[inherited + i],
                    retype_const_generic(
                        *tmpl->type_parameters[inherited + i],
                        explicit_type_args[i]
                    )
                );
            }

            if (explicit_type_args.size() < own) {
                if (tmpl->args.size() != argument_types.size()) {
                    return rejected(InstantiationBlame::t_argument_count);
                }

                infer_from_arguments = true;
            }

            // exact own count: no argument-count check, the type arguments named the instance and a
            // wrong *value* arity is an ordinary bad call against it. no inference either: the list
            // is the instance, and an argument must not rename what the author wrote
        } else {
            if (tmpl->args.size() != argument_types.size()) {
                return rejected(InstantiationBlame::t_argument_count);
            }

            infer_from_arguments = true;
        }

        if (infer_from_arguments) {

            // a receiver's type is declared: `map<string, int64> $m` says V, the `5` in `$m[$k] = 5`
            // does not. later inference must not replace it. operators are free functions, so
            // has_receiver() is false; argument 0 is still the container the author typed
            const size_t authoritative =
                ((tmpl->has_receiver() || tmpl->is_operator()) && !tmpl->args.empty()) ? 1 : 0;

            // **two passes, and the second one is the arguments with no opinion.**
            //
            // an untyped literal has a type only because something had to be written on the node -
            // `int32` unless the digits need more - and treating that default as a binding as strong
            // as a declared type is backwards. `pick(0, $n)` over a `usize $n` bound `T = int32` from
            // the `0` and then narrowed `$n` to fit it, dropping the top half of a 64-bit value with
            // nothing at the source to suggest it.
            //
            // so a literal binds nothing another argument could bind, and AST::CallResolver types it
            // at whatever they decided. two literals and nothing else - `0 .. 10` - still reach the
            // second pass with the parameter unbound and default there exactly as they always did,
            // which is the case that must not change
            const auto defers = [&](size_t i) {
                return i < argument_defers.size() && argument_defers[i];
            };

            const auto argument_type_for = [&](size_t i) {
                ValueType argument_type = argument_types[i];

                if (tmpl->args[i]->has_type()) {
                    argument_type = function_ref_as(argument_type, tmpl->args[i]->type());
                }

                return argument_type;
            };

            const auto unify_argument = [&](size_t i, bool write_back_only_new) {
                // an argument with no type yet cannot contradict the template, and must not bind
                // anything either: binding `T` to unknown would name the instance after
                // information that has not arrived. it is the reason for the t_maybe answer below
                if (is_undetermined_type(argument_types[i])) {
                    saw_untyped_argument = true;
                    return;
                }

                // a parameter with no type at all is a hole left by a failed parse, already
                // reported where it was read. not a not-yet - nothing is coming for it
                if (!tmpl->args[i]->has_type()) {
                    return;
                }

                const ValueType argument_type = argument_type_for(i);

                // a literal unifies into a *copy*, and only the parameters nothing else reached are
                // written back. asked through `covers` rather than by enumerating what the parameter
                // mentions, because a nested application binds several in one descent
                if (write_back_only_new) {
                    TypeSubstitution attempt = result.bindings;

                    if (unify_type(tmpl->args[i]->type(), argument_type, attempt)) {
                        for (const auto &binding : attempt.bindings) {
                            if (result.bindings.covers(binding.first)) {
                                continue;
                            }

                            // an instance method's T is the receiver's. a deferred literal
                            // must not name the instance while that receiver is still the
                            // template. constructors, statics and enum cases bind from the
                            // argument: `Box(7)`, `.make(5)`, `.leaf(3)`
                            bool inherited = false;
                            for (size_t p = 0; p < tmpl->inherited_type_param_count; p++) {
                                if (tmpl->type_parameters[p] == binding.first) {
                                    inherited = true;
                                    break;
                                }
                            }

                            if (inherited && tmpl->has_receiver() && !tmpl->is_constructor()) {
                                continue;
                            }

                            result.bindings.bind(binding.first, binding.second);
                        }
                    }

                    // a deferred literal does not unseat a concrete binding and does not
                    // reject the template. TypeChecker types it at whatever the others
                    // decided - wrap, promotion, IntegerOverflow, InvalidTypeConversion
                    return;
                }

                if (lends_what_is_bound_weak(tmpl->args[i]->type(), argument_type, result.bindings)) {
                    return;
                }

                // what the receiver has already decided, kept across this argument's unification.
                // taken as a copy rather than asked of `covers` afterwards, because a nested
                // application binds several parameters in one descent
                const TypeSubstitution decided =
                    i >= authoritative ? result.bindings : TypeSubstitution();

                const bool mismatched = !unify_type(
                    tmpl->args[i]->type(),
                    argument_type,
                    result.bindings
                );

                for (const auto &binding : decided.bindings) {
                    result.bindings.bind(binding.first, binding.second);
                }

                if (!mismatched) {
                    return;
                }

                if (fits_existing_binding(
                    tmpl->args[i]->type(),
                    argument_type,
                    result.bindings,
                    registry
                )) {
                    return;
                }

                // a receiver/operator argument 0 that already named a concrete instance:
                // TypeChecker reports the write. while a parameter is still open, later
                // arguments must still bind it
                if (authoritative > 0) {
                    const ValueType expected = substitute_type(
                        tmpl->args[i]->type(),
                        result.bindings,
                        registry
                    );
                    if (!contains_type_param(expected)) {
                        return;
                    }
                }

                if (!mismatched_argument.has_value()) {
                    mismatched_argument = i;
                }

                if (conflicting_argument.has_value()) {
                    return;
                }

                if (binding_conflict(
                    tmpl->args[i]->type(),
                    argument_type,
                    result.bindings,
                    conflicting_param,
                    conflicting_bound
                )) {
                    conflicting_argument = i;
                }
            };

            for (size_t i = 0; i < argument_types.size(); i++) {
                if (!defers(i)) {
                    unify_argument(i, false);
                }
            }

            for (size_t i = 0; i < argument_types.size(); i++) {
                if (defers(i)) {
                    unify_argument(i, true);
                }
            }
        }

        // T : Store<S> binds S from T's matching conformances. several matches must agree
        {
            const auto bind_from_constraint = [&](
                const TypeParamDecl *param,
                const std::vector<ValueType> &atoms
            ) {
                const ValueType *bound = result.bindings.lookup(param);
                if (bound == nullptr || is_undetermined_type(*bound) || !bound->has_complex_type()) {
                    return;
                }

                for (const ValueType &atom : atoms) {
                    if (!atom.is_interface() || !contains_type_param(atom)) {
                        continue;
                    }

                    ComplexType *atom_ct = atom.get_complex_type();
                    if (atom_ct == nullptr) {
                        continue;
                    }

                    const std::vector<ValueType> matches = conformances_matching_template(
                        bound->get_complex_type(),
                        atom_ct
                    );
                    if (matches.empty()) {
                        continue;
                    }

                    std::optional<TypeSubstitution> agreed;
                    bool conflict = false;
                    for (const ValueType &match : matches) {
                        TypeSubstitution attempt = result.bindings;
                        if (!unify_type(atom, match, attempt)) {
                            continue;
                        }

                        if (!agreed.has_value()) {
                            agreed = std::move(attempt);
                            continue;
                        }

                        if (!substitutions_agree(*agreed, attempt)) {
                            conflict = true;
                            break;
                        }
                    }

                    if (!conflict && agreed.has_value()) {
                        result.bindings = std::move(*agreed);
                    }
                }
            };

            bool progressed = true;
            while (progressed) {
                const size_t before = result.bindings.size();
                for (const TypeParamDecl *param : tmpl->type_parameters) {
                    bind_from_constraint(param, param->constraint);
                }

                for (const FunctionDeclNode::WhereClause &clause : tmpl->where_clauses) {
                    bind_from_constraint(clause.param, clause.atoms);
                }

                progressed = result.bindings.size() > before;
            }
        }

        // unification binds in *argument* order; a type-argument list has to come back out in
        // *declaration* order, because that order is what identifies the instantiation
        std::vector<ValueType> bound_types;
        bound_types.reserve(tmpl->type_parameters.size());

        const TypeParamDecl *unbound = nullptr;
        const TypeParamDecl *undecided = nullptr;
        std::optional<size_t> unresolved_index;

        for (size_t i = 0; i < tmpl->type_parameters.size(); i++) {
            const TypeParamDecl *param = tmpl->type_parameters[i];
            const ValueType *bound = result.bindings.lookup(param);
            const bool resolved = bound != nullptr && !is_undetermined_type(*bound);

            bound_types.push_back(resolved ? *bound : ValueType::make_unknown());

            if (resolved) {
                continue;
            }

            if (!unresolved_index.has_value()) {
                unresolved_index = i;
            }

            // a parameter nothing *can* bind is a "cannot infer". one that an untyped argument would
            // have bound, or that is bound to something still mentioning a type parameter, is a
            // not-yet. an owner's parameter is retryable during the fixpoint: dest-seeding may
            // still name an instance. finalize: a written template owner that never became one
            // leaves that param unbound
            const bool owner_template_uninstantiated = static_owner.has_complex_type()
                && !static_owner.get_complex_type()->is_instantiated()
                && !contains_type_param(static_owner);
            const bool inherited_retryable = i < tmpl->inherited_type_param_count
                && !(finalizing && owner_template_uninstantiated);

            const bool retryable = bound != nullptr
                || (saw_untyped_argument && !finalizing)
                || inherited_retryable;

            if (retryable) {
                if (undecided == nullptr) {
                    undecided = param;
                }
            } else if (unbound == nullptr) {
                unbound = param;
            }
        }

        // a receiver nobody has typed yet says what its owner's parameters are, and not an argument
        const bool waits_for_receiver = !finalizing && tmpl->has_receiver() && tmpl->inherited_type_param_count > 0
            && !argument_types.empty() && is_undetermined_type(argument_types[0]);

        if (waits_for_receiver) {
            undecided = undecided != nullptr ? undecided : tmpl->type_parameters[0];
            unresolved_index = 0;
        }

        // parameter constraints and `where` clauses, one walk. a pending atom is not a
        // hold: while a binding is still open the instantiation stays undecided, and once
        // every argument is concrete the same atom is a violation
        const ConstraintJudgement judged = first_constraint_violation(
            tmpl->type_parameters,
            bound_types,
            registry,
            tmpl->where_clauses
        );
        const std::optional<size_t> violation = judged.violation;
        const bool held_back = judged.pending.has_value() && !violation.has_value();

        // the fit, which is all overload resolution reads. an argument whose shape cannot be
        // reconciled is a definite no - no substitution will ever make it fit - while a parameter
        // nobody has decided yet is only a not-yet. between the two parameter-level complaints the
        // first one in declaration order decides, so a constraint the user can see violated is not
        // hidden behind a later parameter that has not been inferred
        //
        // a violation with nothing unresolved is always `constraint_first`, so the two no-arms are
        // one: t_maybe is reached only by a violation that a *later* parameter's constraint reports
        const bool constraint_first = violation.has_value()
            && (!unresolved_index.has_value() || *violation < *unresolved_index);

        if (mismatched_argument.has_value() || constraint_first) {
            result.fit = InstantiationFit::t_no;
        } else if (unresolved_index.has_value() || held_back) {
            result.fit = InstantiationFit::t_maybe;
        } else {
            result.fit = InstantiationFit::t_yes;
        }

        // the blame, in reporting order, which is not the fit order: everything a diagnostic can
        // name outranks a shape mismatch, because that one is the type checker's to report
        if (unbound != nullptr) {
            result.blame = InstantiationBlame::t_unbound_parameter;
            result.param = unbound;
        } else if (undecided != nullptr || held_back) {
            result.blame = InstantiationBlame::t_undecided_parameter;
            result.param = undecided != nullptr
                ? undecided
                : tmpl->type_parameters[*judged.pending];
        } else if (violation.has_value()) {
            result.blame = InstantiationBlame::t_constraint;
            result.param = tmpl->type_parameters[*violation];
            result.bound = bound_types[*violation];
            result.where_clause = judged.where_clause;
        } else if (conflicting_argument.has_value()) {
            result.blame = InstantiationBlame::t_conflicting_binding;
            result.argument = *conflicting_argument;
            result.param = conflicting_param;
            result.bound = conflicting_bound;
        } else if (mismatched_argument.has_value()) {
            result.blame = InstantiationBlame::t_argument_shape;
            result.argument = *mismatched_argument;
        }

        result.decided = !unresolved_index.has_value() && !held_back;

        if (result.decided) {
            result.type_arguments = std::move(bound_types);
        }

        return result;
    }

    std::vector<ValueType> argument_types_of(const FunctionCallExprNode &call)
    {
        std::vector<ValueType> argument_types;
        argument_types.reserve(call.arguments.size());

        for (const auto *arg : call.arguments) {
            argument_types.push_back(arg ? arg->result_type() : ValueType::make_unknown());
        }

        return argument_types;
    }

    std::vector<bool> argument_defers_of(const FunctionCallExprNode &call)
    {
        std::vector<bool> defers;
        defers.reserve(call.arguments.size());

        for (const auto *arg : call.arguments) {
            defers.push_back(is_untyped_literal(arg));
        }

        return defers;
    }

    std::vector<ValueType> explicit_type_args_of(const FunctionCallExprNode &call)
    {
        std::vector<ValueType> explicit_type_args;
        explicit_type_args.reserve(call.explicit_type_args.size());

        for (const auto *type_node : call.explicit_type_args) {
            explicit_type_args.push_back(type_node ? type_node->type : ValueType::make_unknown());
        }

        return explicit_type_args;
    }

    Instantiation can_instantiate(
        const FunctionDeclNode *tmpl,
        const FunctionCallExprNode &call,
        Collector &collector,
        bool finalizing
    )
    {
        // a static names its owner; a constructor names the type it builds. they are mutually
        // exclusive on the node, and either is the seed static_owner_bindings reads
        const ValueType &owner = call.static_owner.is_unknown() ? call.constructed_type : call.static_owner;

        // names and defaults still sit on the call: apply_argument_binding runs after this, once
        // the instance exists. bind here so a named list and a hole that has a default infer T
        // against the parameter order, not the written order
        const ArgumentBinding binding = bind_arguments(
            *tmpl,
            call.arguments,
            call.argument_names
        );
        if (binding.kind != ArgumentBindKind::t_ok) {
            return rejected(InstantiationBlame::t_argument_count);
        }

        const BoundSlots slots = bound_slots(*tmpl, binding, collector);

        return can_instantiate(
            tmpl,
            slots.types,
            collector.type_registry,
            explicit_type_args_of(call),
            owner,
            slots.defers,
            finalizing
        );
    }

    bool arguments_mention_a_type_param(const std::vector<ExprNode *> &arguments)
    {
        // **an argument that still mentions a type parameter is a template's, not a program's.**
        //
        // this call sits in an un-instantiated body, the clones the fixpoint made are what carry
        // concrete argument types, and reporting the template's would blame the one body that is
        // never emitted. if nobody instantiated it there is nothing to report. if somebody did,
        // the clone reports for itself, with the types the author can actually see.
        //
        // load-bearing for an overload set over a type parameter. `hash::of($key)` inside
        // `map<K, V>` is undecidable in the template - every concrete overload scores neutrally
        // against a bare `K`, so match_function answers t_undecidable - and it becomes decidable
        // in `map<string, int32>`'s clone
        return std::ranges::any_of(arguments, [](const ExprNode *argument) {
            return argument != nullptr && contains_type_param(argument->result_type());
        });
    }

    bool call_mentions_a_type_param(const FunctionCallExprNode &call)
    {
        if (arguments_mention_a_type_param(call.arguments)) {
            return true;
        }

        if (contains_type_param(call.constructed_type)
            || contains_type_param(call.static_owner)) {
            return true;
        }

        // `Link<R>()` stores R on explicit_type_args; constructed_type stays unknown
        return std::ranges::any_of(call.explicit_type_args, [](const TypeNode *node) {
            return node != nullptr && contains_type_param(node->type);
        });
    }

};
