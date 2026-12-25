#include "AST/ASTCallResolution.h"

#include "AST/ASTConstructForward.h"
#include "AST/ASTVariadic.h"
#include "AST/ASTVisibility.h"

#include "AST/ASTArgumentBind.h"
#include "AST/ASTArgumentFit.h"
#include "AST/ASTArrayLiteral.h"
#include "AST/ASTCollectionLiteral.h"
#include "AST/ASTCFunction.h"
#include "AST/ASTCast.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConstness.h"
#include "AST/ASTConstructor.h"
#include "AST/ASTFile.h"
#include "AST/ASTFunctionMatcher.h"
#include "AST/ASTInstantiation.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "Token.h"
#include "AST/ASTNullability.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MatchExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/TypeNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <cassert>
#include <cstddef>

namespace AST
{
    namespace
    {
        // **is any of these candidates a near miss?** - which for an operator is the question "does any
        // of them name a type the author actually wrote here". operators all share the root namespace,
        // so an overload set is the whole program's rather than this use site's: `operator +(A, A)`
        // beside `$p + $q` where `$q` is a `B` is worth showing, and the standard library's
        // `operator ==(const string&, const string&)` beside two structs is not
        //
        // compared on the named type, through the borrow and the const a parameter is declared with,
        // since ValueType equality is exact and a `const A&` parameter would otherwise not match an `A`
        // operand. a primitive operand answers false and rightly: `int32` is in half the signatures a
        // program links
        bool candidates_mention_operands(
            const std::vector<FunctionDeclNode *> &candidates,
            const std::vector<ValueType> &operand_types
        )
        {
            const auto names_the_same_type = [](const ValueType &a, const ValueType &b) {
                return a.has_complex_type() && b.has_complex_type()
                    && a.get_complex_type() == b.get_complex_type();
            };

            for (const FunctionDeclNode *candidate : candidates) {
                for (const VarDeclNode *param : candidate->args) {
                    if (param == nullptr || !param->has_type()) {
                        continue;
                    }

                    const ValueType declared = value_type_of(param->type());

                    for (const ValueType &operand : operand_types) {
                        if (names_the_same_type(declared, value_type_of(operand))) {
                            return true;
                        }
                    }
                }
            }

            return false;
        }

        // when a parameter is a borrow and the argument is addressable, wrap it in an AddrOfExprNode
        // so its address is passed instead of a loaded value. this is the implicit form of the
        // address-of that `&$x` makes explicit
        //
        // The whole rule lives in argument_fit - which parameters auto-borrow, which arguments can be
        // borrowed, and that an argument which already fits is left alone. It has to, because overload
        // resolution predicts this decision exactly, and a candidate accepted there and then not
        // wrapped here would reach codegen passing a value where an address is expected.
        //
        // the wrap a borrow rank scored. t_borrow_through peels first - AddrOf(Deref) - because a
        // bare AddrOf of a `ptr<T>` would build `ptr<ptr<T>>`. the other four take the address of the
        // argument as it is. both land as AddrOf, which is what PointerAdjuster's argument arm already
        // routes through adjust_place without asking
        //
        // the difference among the four - whether the operand already has storage or has to be given
        // some - is a question about the operand's shape, which AST::OwnershipPass asks of the tree.
        ExprNode *borrow_if_wanted(NodeCollection &nodes, ExprNode *arg, ArgumentFit fit)
        {
            if (fit_is_borrow_through(fit)) {
                return borrow_through_pointer(nodes, arg);
            }

            // the four ranks that plant a bare AddrOf, asked of AST::borrow_place_if_wanted rather
            // than enumerated here: the const it gains is already on the operand's type, and which
            // ranks are those borrows is the fit ordering's own question. OwnershipPass plants the
            // same node at a T& declaration
            return borrow_place_if_wanted(nodes, arg, fit);
        }

        // a value handed to a parameter its own type declared a conversion to becomes a call to that
        // `#[implicit]` method. beside borrow_if_wanted because it is the same shape - ask the one fit
        // rule whether this case applies, and if so wrap the argument - and because this is the single
        // place that coerces arguments, so neither can be forgotten at some other call site.
        //
        // `at` locates the resulting call at the *caller*, not at the stdlib declaration, so anything
        // reported inside it points where the user wrote something
        ExprNode *convert_if_wanted(
            NodeCollection &nodes,
            ExprNode *arg,
            ArgumentFit fit,
            const ValueType &expected,
            const TokenReference &at
        )
        {
            if (fit != ArgumentFit::t_declared_conversion) {
                return arg;
            }

            // read once: MemberAccessNode::result_type() recurses the whole `->` chain, and the
            // receiver rule below asks the same question
            const ValueType arg_type = arg->result_type();

            // the same expression argument_fit ranked with, and through the same function, so this is
            // retrieval. a borrow parameter is answered by a conversion to its pointee, a borrowed
            // argument by the conversions its pointee declares, and the borrow of the conversion's
            // result is the separate rank the re-ask below picks up
            FunctionDeclNode *conversion = implicit_conversion_for(arg_type, arg, expected);

            // the rank identifies the case, so this is retrieval and not a second decision. sharing
            // t_conversion with the primitive casts one step below would make a null answer here
            // the only way to tell them apart
            assert(conversion != nullptr && "the fit rank promised a declared conversion");

            // the mint is AST::emit_declared_conversion's, shared with a written `$x as T`
            return emit_declared_conversion(nodes, arg, conversion, expected, at);
        }

        // the per-argument wrap: fit, a declared conversion, re-fit, then borrow. the residual
        // TypeCastNode is a separate step so a receiver refused for const-ness can skip it
        void wrap_argument(
            ExprNode *&slot,
            const ValueType &expected,
            const TokenReference &at,
            NodeCollection &nodes
        )
        {
            if (slot == nullptr || expression_produces_no_value(*slot)) {
                return;
            }

            ArgumentFit fit = argument_fit(slot->result_type(), slot, expected);
            ExprNode *converted = convert_if_wanted(nodes, slot, fit, expected, at);

            if (converted != slot) {
                fit = argument_fit(converted->result_type(), converted, expected);
            }

            slot = borrow_if_wanted(nodes, converted, fit);
        }

        void residual_cast(ExprNode *&slot, const ValueType &expected, NodeCollection &nodes)
        {
            if (slot == nullptr || expression_produces_no_value(*slot)) {
                return;
            }

            const ValueType coerced = slot->result_type();

            if (!is_implicitly_convertible(coerced, expected)
                || arrival_wraps_optional(coerced, expected)) {
                slot = &nodes.emplace_back<TypeCastNode>(expected, slot, true);
            }
        }

        void coerce_argument(
            ExprNode *&slot,
            const ValueType &expected,
            const TokenReference &at,
            NodeCollection &nodes
        )
        {
            wrap_argument(slot, expected, at, nodes);
            residual_cast(slot, expected, nodes);
        }

        // one argument at its parameter's type, false while a collection literal still owes its expansion.
        // a `match` and a `??` hand the parameter on to what they answer, as they do at a declaration
        bool bind_destination_typed_argument(
            ExprNode *&argument,
            const ValueType &expected,
            NodeCollection &nodes,
            Collector &collector,
            const CodeRef &at,
            const Reach &reach
        )
        {
            if (argument == nullptr) {
                return true;
            }

            if (argument->get_node_type() == NodeType::n_expr_match) {
                bool ready = true;

                for (MatchExprNode::Arm &arm : static_cast<MatchExprNode *>(argument)->arms) {
                    ready = bind_destination_typed_argument(arm.value, expected, nodes, collector, at, reach) && ready;
                }

                return ready;
            }

            if (argument->get_node_type() == NodeType::n_expr_null_coalesce) {
                ExprNode *&fallback = static_cast<NullCoalesceExprNode *>(argument)->rhs;
                return bind_destination_typed_argument(fallback, expected, nodes, collector, at, reach);
            }

            bind_null_to(argument, expected);
            bind_function_ref_to(argument, expected, collector, reach);
            bind_weak_reference_to(argument, expected);
            bind_arrow_closure_to(argument, expected, nodes);

            // **the one destination a shorthand cannot reach at parse time**, which is why it is
            // here rather than only in the expression parser: a parameter's type sits on a
            // declaration nobody had chosen yet when the argument was read
            //
            // nothing waits on it here: an unbound shorthand answers `void` from result_type(), so
            // arguments_are_determined below already holds the call for it
            bind_shorthand_to(argument, expected);

            // bind answers whether bound_type changed; waiting is whether expansion still owes
            // a name. a pack is dest-typed and done - nothing hoists it
            bind_collection_literal_to(argument, expected, collector);

            bool ready = true;

            if (CollectionLiteralExprNode *literal = collection_literal_of(argument)) {
                const ArrayLiteralExprNode *array = array_literal_of(argument);
                ready = (array != nullptr && array->is_variadic_pack) || literal->expansion_decided;
            }

            // asked only of a literal nobody has typed, so a round that runs again over a settled
            // argument does nothing - and so an *explicit* cast the author wrote is never undone
            if (is_untyped_literal(argument)) {
                const LiteralTyping typing = type_literal_at(argument, value_type_of(expected), nodes);
                const CodeRef here = code_ref_at_literal(at, argument);

                report_literal_warning(collector, here, typing);

                if (typing.result == LiteralTyping::Result::t_refused) {
                    report_literal_refusal(collector, here, typing);
                }
                else {
                    argument = typing.node;
                }
            }

            return ready;
        }

        // a direct call's parameter types are unknown at parse time, so `null`, an array literal,
        // and a number literal are typed here: this is the first point holding both the argument
        // and a resolved parameter. a parameter that does not admit `null` is left for TypeChecker.
        // an unexpanded array literal waits a round (the rewriter replaces it with a name). a
        // number literal is typed at the parameter so `int32 $x = 2.5` and `$a[] = 2.5` refuse alike
        template <typename ExpectedAt>
        bool bind_destination_typed_arguments(
            std::vector<ExprNode *> &arguments,
            ExpectedAt expected_at,
            size_t parameter_count,
            const CoreTypes &core,
            NodeCollection &nodes,
            Collector &collector,
            const CodeRef &at,
            const Reach &reach
        )
        {
            bool ready = true;

            for (size_t i = 0; i < arguments.size() && i < parameter_count; i++) {
                ready = bind_destination_typed_argument(
                    arguments[i],
                    expected_at(i),
                    nodes,
                    collector,
                    at,
                    reach
                ) && ready;
            }

            return ready;
        }

        // `Cel<T>` of `Row<T>`'s constructor as this call has it. what the call wrote answers first; the other
        // arguments do only once each of them has its type
        ValueType parameter_named_by(
            const FunctionCallExprNode &call,
            const FunctionDeclNode &decl,
            const ValueType &written,
            Collector &collector
        )
        {
            if (!contains_type_param(written)) {
                return written;
            }

            const ValueType &owner = call.static_owner.is_unknown() ? call.constructed_type : call.static_owner;
            const std::vector<ValueType> unread(call.arguments.size(), ValueType::make_unknown());

            const ValueType named = substitute_type(
                written,
                can_instantiate(&decl, unread, collector.type_registry, explicit_type_args_of(call), owner).bindings,
                collector.type_registry
            );

            const bool all_read = std::all_of(call.arguments.begin(), call.arguments.end(), [](ExprNode *argument) {
                return argument == nullptr || unbound_shorthand_call_of(argument) != nullptr
                    || type_is_determined_for_fit(argument->result_type());
            });

            if (!contains_type_param(named) || !all_read) {
                return named;
            }

            return substitute_type(named, can_instantiate(&decl, call, collector).bindings, collector.type_registry);
        }

        void seed_bound_static_owners(
            const FunctionCallExprNode &call,
            FunctionDeclNode *decl,
            const ArgumentBinding &binding,
            Collector &collector
        )
        {
            if (decl == nullptr) {
                return;
            }

            for (size_t i = 0; i < binding.filled.size() && i < decl->args.size(); i++) {
                if (binding.filled[i].value == nullptr || decl->args[i] == nullptr) {
                    continue;
                }

                if (unbound_shorthand_call_of(binding.filled[i].value) == nullptr
                    && binding.filled[i].value->get_node_type() != NodeType::n_expr_call) {
                    continue;
                }

                bind_shorthand_to(
                    binding.filled[i].value,
                    parameter_named_by(call, *decl, decl->args[i]->type(), collector)
                );
            }
        }

        // the first argument that is a shorthand nothing has named an owner for, or null. what a tie
        // needs to know before it words itself: an argument with no type of its own is why the
        // candidates could not be told apart, and it is not one a cast can fix
        FunctionCallExprNode *first_unbound_shorthand_argument(const FunctionCallExprNode &call)
        {
            for (auto *arg : call.arguments) {
                if (auto *shorthand = unbound_shorthand_call_of(arg)) {
                    return shorthand;
                }
            }

            return nullptr;
        }

        // true when every argument's type is known, so a decision made about them is final rather
        // than premature
        bool arguments_are_determined(const std::vector<ExprNode *> &arguments)
        {
            for (auto *arg : arguments) {
                // a hole left by a failed parse cannot be waited on - there is nothing coming that
                // would give it a type, and the diagnostic for it was already reported where it was
                // read
                if (arg == nullptr) {
                    continue;
                }

                // **a variadic pack is answered by its elements**, not by itself. an array literal's
                // result_type() is unknown by design and stays unknown here - nothing expands a pack
                // into a declaration the way a collection literal is expanded - so asking the node
                // would leave every call to a C variadic function pending forever
                if (auto *pack = variadic_pack_of(arg)) {
                    for (const auto *element : pack->elements) {
                        if (element != nullptr && !type_is_determined_for_fit(element->result_type())) {
                            return false;
                        }
                    }

                    continue;
                }

                // AST::type_is_determined_for_fit: a match binding is declared `unknown&`, and
                // ranking that as determined lets a lone candidate settle by match rule 2
                if (!type_is_determined_for_fit(arg->result_type())) {
                    return false;
                }
            }

            return true;
        }

        // bind destination-typed arguments, wait until they are determined, then coerce. shared
        // by both settle overloads: an indirect call has no declaration, but the same last step
        //
        // after the generic gate, so a `T?` parameter is never what a null learns its shape from -
        // the round that rewires `decl` to the instance is the first one with a concrete type to
        // bind. an array literal also makes the call wait: what finally reaches the parameter is
        // the declaration AST::OperatorRewriter hoists, not the literal itself
        //
        // coercing against a type that says nothing cannot tell "no conversion needed" from "no
        // information": the borrow rule declines to wrap, and the residual cast fires for a
        // mismatch that was never a mismatch. so wait instead
        template <typename ExpectedAt, typename Coerce>
        CallResolver::Result fit_arguments(
            std::vector<ExprNode *> &arguments,
            ExpectedAt expected_at,
            size_t parameter_count,
            Collector &collector,
            NodeCollection &nodes,
            const CodeRef &at,
            const Reach &reach,
            Coerce coerce
        )
        {
            if (!bind_destination_typed_arguments(
                arguments,
                expected_at,
                parameter_count,
                collector.core_types,
                nodes,
                collector,
                at,
                reach
            )) {
                return CallResolver::Result::t_pending;
            }

            if (!arguments_are_determined(arguments)) {
                return CallResolver::Result::t_pending;
            }

            coerce();
            return CallResolver::Result::t_settled;
        }
    }

    std::vector<FunctionDeclNode *> CallResolver::candidates_for(const FunctionCallExprNode &call, const Reach &reach) const
    {
        // **constructing a type**: `T(...)` after the callee is a type rather than a function name.
        // asked first so a constructor's arguments cannot be read as a receiver or a free call - a
        // type parameter is a not-yet (empty → t_unknown_name, retryable), a primitive or interface
        // is a real empty set. a struct or class looks up the same overload set a written `Foo(...)`
        // already uses: constructors are namespace functions named after the type
        if (!call.constructed_type.is_unknown()) {
            return constructors_of(call.constructed_type, _collector.functions);
        }

        // a **static** call: the type names the overload set. a closed search - falling through
        // would let argument 0 be read as a receiver, so `usize::nope($s)` would become `$s->nope()`.
        // asked ahead of the namespace arm because `Type::f()` carries both a written owner and the
        // namespace the parser was standing in, and the owner is the one that decides
        //
        // a type-parameter owner is a not-yet, the same empty set a shorthand has: `T::from(...)`
        // inside a template body has nothing to search until substitution names the type
        if (!call.static_owner.is_unknown()) {
            return find_static_functions(
                _collector,
                call.static_owner,
                call.lookup_name(),
                call.token_function_name,
                reach
            );
        }

        // a shorthand whose destination has not named an owner yet. empty rather than falling through
        // to either arm below: `.ok(5)`'s arguments are not a receiver, and reading argument 0 as one
        // is what reported "int32 has no member ok". CallResolver::settle turns an empty set into the
        // retryable t_unknown_name, which is exactly the not-yet this is
        if (call.is_shorthand_static_call()) {
            return {};
        }

        // a free call: the namespace it was written in, searched outward by the registry
        if (call.lookup_namespace != nullptr) {
            return _collector.functions.overloads(
                call.lookup_name(),
                *call.lookup_namespace,
                reach,
                private_namespace_of(call.token_function_name)
            );
        }

        // a member call. the receiver is argument 0, already addressed by the parser as
        // `AddrOf(Deref^n(recv))`, so the type to look on is what `->` reaches through - every
        // pointer level, which is AST::target_type_of. is_member_lookup is that shape, shared
        // with unbound_shorthand_call_of so a type-parameter static cannot drift
        if (!call.is_member_lookup()) {
            return {};
        }

        const ValueType receiver_type = target_type_of(call.arguments[0]->result_type());
        if (!receiver_type.has_complex_type()) {
            return {};
        }

        return find_receiver_functions(receiver_type.get_complex_type(), call.lookup_name(), reach);
    }

    namespace
    {
        // an argument still names a type parameter, and some type there could make every one fit
        bool could_match_later(const std::vector<ValueType> &arguments, const std::vector<ValueType> &parameters)
        {
            if (arguments.size() != parameters.size() || std::ranges::none_of(arguments, [](const ValueType &type) { return contains_type_param(type); })) {
                return false;
            }

            for (size_t i = 0; i < arguments.size(); i++) {
                if (!could_meet(arguments[i], parameters[i])) {
                    return false;
                }
            }

            return true;
        }
    }

    CallResolver::Result CallResolver::choose_declaration(
        FunctionCallExprNode &call,
        const std::vector<FunctionDeclNode *> &candidates,
        const CodeRef &at,
        bool report,
        NodeCollection &nodes,
        const Reach &reach
    )
    {
        const std::string &name = call.token_function_name.value();
        // only a refusal reads it: building it walks the unfiltered set, every call, every round
        const auto reach_note = [&] {
            return out_of_reach_note(_collector.functions, call, reach);
        };

        // pass 2 registers the memberwise constructor with a signature whose arity may still
        // shrink once `init` has been parsed. AST::constructor_arity_pending is the same wait
        // construct-wrap uses on the *target's* constructors
        for (auto *candidate : candidates) {
            if (candidate != nullptr && constructor_arity_pending(*candidate, at.module)) {
                return Result::t_pending;
            }
        }

        struct BoundCandidate
        {
            FunctionDeclNode *decl = nullptr;
            ArgumentBinding binding;
            ConstructWrap wrap;
        };

        std::vector<BoundCandidate> bound;
        bound.reserve(candidates.size());

        bool saw_pending_construct = false;
        ValueType failed_construct_type = ValueType::make_unknown();
        std::vector<FunctionDeclNode *> failed_construct_ctors;

        for (auto *candidate : candidates) {
            ConstructWrap plan = consider_construct_wrap(
                *candidate,
                call,
                _collector.type_registry,
                _collector.functions,
                at.module
            );

            if (plan.kind == ConstructWrap::Kind::t_pending) {
                saw_pending_construct = true;
                continue;
            }

            if (plan.kind == ConstructWrap::Kind::t_unconstructable) {
                failed_construct_type = plan.target;
                failed_construct_ctors = std::move(plan.constructors);
                continue;
            }

            if (plan.kind == ConstructWrap::Kind::t_wrap) {
                bound.push_back(BoundCandidate {
                    .decl = candidate,
                    .wrap = std::move(plan),
                });
                continue;
            }

            ArgumentBinding binding = bind_arguments(
                *candidate,
                call.arguments,
                call.argument_names
            );

            if (binding.kind != ArgumentBindKind::t_ok) {
                continue;
            }

            bound.push_back(BoundCandidate {
                .decl = candidate,
                .binding = std::move(binding),
            });
        }

        if (bound.empty()) {
            if (saw_pending_construct) {
                return Result::t_pending;
            }

            if (!failed_construct_type.is_unknown()) {
                _collector.collect_issue<Issue::NoMatchingOverload>(at, fmt::format(
                    "No constructor of '{}' accepts these arguments. Candidates are:{}",
                    failed_construct_type.get_type_desciption(),
                    describe_candidates(failed_construct_ctors)
                ), reach_note());
                return Result::t_failed;
            }

            // bind failures are final, like t_no_viable: a name that matches nothing, a missing
            // label, an unfilled required parameter. they are not waiting on a later type.
            // construction calls are not resolved at parse, so this is never asked against a
            // memberwise parameter list that finalize_module_construction still rewrites
            report_argument_bind_failure(_collector, call, candidates, at);
            return Result::t_failed;
        }

        const std::vector<ValueType> argument_types = argument_types_of(call);

        // a unique non-operator `t_no` stays in the set so TypeChecker numbers the argument.
        // operators, and every other generic, are filtered when they cannot instantiate
        const bool lone_bind_survivor = bound.size() == 1;

        // the first operator template that only its constraint kept out, which is the miss to name
        std::optional<Instantiation> missed_constraint;

        std::vector<FunctionCandidate> match_candidates;
        match_candidates.reserve(bound.size());

        for (BoundCandidate &entry : bound) {
            auto *candidate = entry.decl;
            auto parameter_types = candidate->parameter_types();
            const ArgumentBinding &binding = entry.wrap.kind == ConstructWrap::Kind::t_wrap
                ? entry.wrap.binding : entry.binding;
            BoundSlots slots = bound_slots(*candidate, binding, _collector);
            if (entry.wrap.kind == ConstructWrap::Kind::t_wrap
                && entry.wrap.remaining_start < slots.types.size()) {
                slots.types[entry.wrap.remaining_start] = entry.wrap.target;
                slots.exprs[entry.wrap.remaining_start] = nullptr;
                slots.defers[entry.wrap.remaining_start] = false;
                if (entry.wrap.remaining_start < slots.rejected.size()) {
                    slots.rejected[entry.wrap.remaining_start] = false;
                }
            }

            // written `<...>` on a non-constructor names a generic. constructors read `<...>`
            // as the type (`array<uint32>()`). a concrete `add(Kind)` is not `add<int32>(...)`.
            // a generic with too many arguments stays in the set so the monomorphizer reports
            // `t_type_argument_count` rather than `NoMatchingOverload` for a unique name
            if (!call.explicit_type_args.empty()
                && !candidate->is_constructor()
                && !candidate->is_generic()
                && candidate->own_type_param_count() < call.explicit_type_args.size()) {
                continue;
            }

            bool may_match_later = false;

            if (candidate->is_generic()) {
                // score a template against the parameters it would actually be instantiated with,
                // not against the bare `T`. an unsubstituted parameter is undetermined, which the
                // matcher treats as neutral - so `pick<T>(T)` would tie with `pick(int32)` for a
                // float64 argument and lose the non-generic tiebreak, calling the concrete overload
                // through a narrowing conversion when the template matched exactly
                //
                // the same question the monomorphizer asks of the call it commits to, asked here of
                // a candidate that may be discarded - so only `fit` decides. the blame is kept
                // for an operator nothing answers, and reported nowhere else: a constraint that
                // rejects a template filters it out of the set, and reporting it here would turn
                // an overload the user never meant into an error
                //
                // **the owner goes in here too, not only at the monomorphizer's ask.** a static
                // overload set over a generic owner is scored against these substituted parameters,
                // and without the seed every candidate is still holding a bare `T` - so they all
                // rank undetermined and tie, and the call never resolves
                const ValueType &owner = call.static_owner.is_unknown() ? call.constructed_type : call.static_owner;
                const Instantiation inst = can_instantiate(
                    candidate,
                    slots.types,
                    _collector.type_registry,
                    explicit_type_args_of(call),
                    owner,
                    slots.defers
                );

                if (candidate->is_operator() && !missed_constraint.has_value()
                    && inst.blame == InstantiationBlame::t_constraint) {
                    missed_constraint = inst;
                }

                // the template cannot be instantiated for these arguments at all, so it is not a
                // candidate. this is also how a type constraint filters an overload set. a unique
                // non-operator stays so TypeChecker still numbers the argument
                if (inst.fit == InstantiationFit::t_no) {
                    if (!lone_bind_survivor || candidate->is_operator()) {
                        if (!could_match_later(slots.types, parameter_types)) {
                            continue;
                        }

                        may_match_later = true;
                    }
                }

                // t_maybe leaves the parameters as written, still mentioning `T`, which the matcher
                // reads as undetermined - the honest answer while the call sits in a template body
                // whose own parameters are not bound yet
                if (inst.fit == InstantiationFit::t_yes) {
                    for (auto &parameter_type : parameter_types) {
                        parameter_type = substitute_type(parameter_type, inst.bindings, _collector.type_registry);
                    }

                    for (auto &slot_type : slots.types) {
                        slot_type = substitute_type(slot_type, inst.bindings, _collector.type_registry);
                    }
                }
            }

            match_candidates.push_back(FunctionCandidate {
                .decl = candidate,
                .parameter_types = std::move(parameter_types),
                // an owner's parameters are the receiver's to bind, so only its own make it a template here
                .is_generic = candidate->own_type_param_count() > 0,
                .argument_types = slots.types,
                .arguments = slots.exprs,
                .rejected = slots.rejected,
                .may_match_later = may_match_later,
            });
        }

        const auto match = match_function(match_candidates);

        switch (match.outcome) {
        case FunctionMatch::Outcome::t_resolved:
            call.decl = match.decl;
            for (BoundCandidate &entry : bound) {
                if (entry.decl != match.decl || entry.wrap.kind != ConstructWrap::Kind::t_wrap) {
                    continue;
                }

                apply_construct_wrap(call, entry.wrap, nodes);
                break;
            }
            call.settlement = CallSettlement::t_uncoerced;
            return Result::t_settled;

        case FunctionMatch::Outcome::t_undecidable:
            // several candidates fit and the arguments that would separate them have no type yet - an
            // unbound `null`, a string literal, a variable typed from a generic call. the only
            // deferrable outcome: the fixpoint may answer those types, and reporting here would
            // reject a program that is perfectly well typed. `decl` stays null, which
            // result_type() answers as unknown and is_undetermined_type reads as "no information", so
            // a caller waiting on *this* call is undecidable in turn rather than wrongly decided
            if (!report) {
                if (lone_bind_survivor) {
                    BoundCandidate &entry = bound.front();
                    const ArgumentBinding &binding = entry.wrap.kind == ConstructWrap::Kind::t_wrap
                        ? entry.wrap.binding : entry.binding;
                    seed_bound_static_owners(call, entry.decl, binding, _collector);
                }
                return Result::t_pending;
            }

            // `return Link<R>()` inside a template: the type argument still names a
            // parameter, so nothing here can stamp. the body is never emitted
            if (call_mentions_a_type_param(call)) {
                return Result::t_pending;
            }

            // **an unbound shorthand argument is a different sentence**, and the remedy is why: the
            // message below tells the reader to cast the argument, and a `.f(...)` has no type to cast
            // *from*. the same shape as the t_no_viable arm below asking is_written_null before it
            // words its own refusal
            if (auto *shorthand = first_unbound_shorthand_argument(call)) {
                _collector.collect_issue<Issue::AmbiguousShorthandCall>(
                    at_token(at, shorthand->token_shorthand_dot),
                    fmt::format(
                        "The overload of '{}' cannot be chosen: '.{}(...)' has no type of its own, so "
                        "nothing here separates these:{}",
                        name, shorthand->token_function_name.value(), describe_candidates(match.tied)
                    )
                );

                // **the shorthand is finished too, and saying so is what keeps this one diagnostic.**
                // it is still unresolved, so the monomorphizer's finalizing sweep would reach it and
                // report that nothing named its owner - true, and already the whole content of the
                // sentence above. `t_failed` is terminal, which is exactly the "some round already
                // reported this" that sweep skips on
                shorthand->settlement = CallSettlement::t_failed;

                return Result::t_failed;
            }

            _collector.collect_issue<Issue::AmbiguousCall>(at, fmt::format(
                "The call to '{}' cannot be resolved: the types of its arguments are not known "
                "here, and these overloads all remain possible:{}\nAn explicit cast on the "
                "argument picks one.",
                name, describe_candidates(match.tied)
            ));
            return Result::t_failed;

        case FunctionMatch::Outcome::t_ambiguous:
            // final the first time it is seen, whoever is asking: the matcher routes every tie that
            // an undetermined argument had a hand in to t_undecidable above, so a tie reaching here
            // was decided on types that are already known and no later round can break it
            _collector.collect_issue<Issue::AmbiguousCall>(at, fmt::format(
                "The call to '{}' is ambiguous. These overloads all match equally well:{}",
                name, describe_candidates(match.tied)
            ));
            return Result::t_failed;

        case FunctionMatch::Outcome::t_no_viable:
        case FunctionMatch::Outcome::t_no_candidates:
            // final: a written `null` at a determined destination that refuses absence is t_none.
            // an operator with an empty `match.tied` is its own wording: listing every root-namespace
            // `==` is the same list in every program. a non-empty tie is worth naming
            if (!candidates.empty() && candidates.front()->is_operator()) {
                const std::string spelling = candidates.front()->operator_spelling();
                const Operator *op = _collector.operators.get_operator(spelling);

                // **what is wrong with the operands comes first**, and it is the same rule
                // TypeChecker::visitBinaryExpr reads for a use site the parser kept as a
                // BinaryExprNode. which of the two a program reaches is decided by whether *anybody*
                // declared an infix form of the symbol, so the answer must not depend on it
                //
                // asked here rather than ahead of the matcher because it is a fallback: a declared
                // operator that actually fits still has to win. identity comparison against a written
                // `null` is no longer a call at all (`binary_has_builtin_meaning`). operands are
                // `parse_time_operand`, AST::PointerAdjuster running long after the fixpoint this sits in
                if (op != nullptr && call.arguments.size() == 2) {
                    const auto refusal = binary_operand_refusal(op, parse_time_operand(call.arguments[0]), parse_time_operand(call.arguments[1]));

                    if (refusal.has_value()) {
                        _collector.collect_issue<Issue::NoMatchingOverload>(at, *refusal, reach_note());
                        return Result::t_failed;
                    }
                }

                // **a written `null` is its own refusal, whatever the tie says.** a determined
                // parameter that cannot hold one is t_none, so those candidates are already gone;
                // this arm is the operator whose remaining overloads all missed too. the wording is
                // AST::null_operand_refusal's, shared with the type checker, which reaches this same
                // refusal from the other direction: one overload, taken by the matcher without
                // consulting types at all, and refused by the coercion afterwards
                const bool has_null_operand = std::any_of(
                    call.arguments.begin(),
                    call.arguments.end(),
                    [](const ExprNode *operand) { return is_written_null(operand); }
                );

                if (has_null_operand) {
                    _collector.collect_issue<Issue::NoMatchingOverload>(at, null_operand_refusal(spelling), reach_note());
                    return Result::t_failed;
                }

                // **a candidate that names neither operand is somebody else's declaration.** every
                // `operator` shares the root namespace, so a program carries every operator's overload
                // set whether it uses those types or not - and `$a == $b` on a struct was answered by
                // listing the standard library's `string` pair, a type no file of the author's
                // mentions. where nothing in the set is a near miss the useful sentence is the one a
                // use site had before any operator was declared anywhere: these operands have no
                // meaning for this symbol
                //
                // the converse is the whole reason this is a question rather than "is it built-in":
                // `operator +(A, A)` beside `$p + $q` where `$q` is a `B` *is* a near miss, and the
                // candidate list is exactly what says so. so is every custom symbol, whose candidates
                // are by definition the author's
                if (op != nullptr && !op->is_custom() && call.arguments.size() == 2
                    && !candidates_mention_operands(candidates, argument_types)) {
                    _collector.collect_issue<Issue::NoMatchingOverload>(at, binary_unsupported_operands(op, parse_time_operand(call.arguments[0]), parse_time_operand(call.arguments[1])), reach_note());
                    return Result::t_failed;
                }

                // **one that fits but for its constraint** is the near miss to name: `&$words[]` of strings
                if (missed_constraint.has_value()) {
                    _collector.collect_issue<Issue::UnsatisfiedTypeConstraint>(at, unsatisfied_constraint_sentence(
                        missed_constraint->param->name,
                        name,
                        missed_constraint->constraint_label(),
                        missed_constraint->constraint_atoms(),
                        missed_constraint->bound
                    ));
                    return Result::t_failed;
                }

                if (match.tied.empty()) {
                    _collector.collect_issue<Issue::NoMatchingOverload>(at, fmt::format(
                        "no overload of operator '{}' accepts {}. Declare one for it, or convert the "
                        "operands first.",
                        spelling, describe_operands(argument_types)
                    ), reach_note());
                    return Result::t_failed;
                }
            }

            if (!call.constructed_type.is_unknown()) {
                _collector.collect_issue<Issue::NoMatchingOverload>(at, fmt::format(
                    "No constructor of '{}' accepts these arguments. Candidates are:{}",
                    call.constructed_type.get_type_desciption(),
                    describe_candidates(match.tied.empty() ? candidates : match.tied)
                ), reach_note());
                return Result::t_failed;
            }

            _collector.collect_issue<Issue::NoMatchingOverload>(at, fmt::format(
                "No overload of '{}' accepts these arguments. Candidates are:{}",
                name, describe_candidates(match.tied.empty() ? candidates : match.tied)
            ), reach_note());
            return Result::t_failed;
        }

        return Result::t_failed;
    }

    void CallResolver::coerce_arguments(FunctionCallExprNode &call, NodeCollection &nodes)
    {
        assert(call.decl != nullptr && "coercing a call that has no declaration");

        for (size_t i = 0; i < call.arguments.size() && i < call.decl->args.size(); i++) {
            if (call.arguments[i] == nullptr || expression_produces_no_value(*call.arguments[i])) {
                continue;
            }

            const ValueType expected = call.decl->args[i]->type();
            ExprNode *argument = call.arguments[i];

            // **a variadic tail is coerced element by element, and to nothing the declaration said.**
            // there is no parameter on the other side of one, so what each element is coerced to is
            // C's own answer for an argument that has none - AST::variadic_promotion_of. done here
            // because this is the only thing that coerces arguments, which is what keeps codegen from
            // carrying a second, differing copy of the promotion table
            // and a tail position that did *not* receive a list is left exactly as written. there is
            // no conversion to a `variadic_args` and never will be - AST::TypeChecker reports the
            // shape, and a cast minted here would bury that under "cannot implicitly convert"
            if (is_variadic_args(expected, _collector.core_types)
                && array_literal_of(argument) == nullptr) {
                continue;
            }

            if (auto *pack = variadic_pack_of(argument)) {
                for (auto *&element : pack->elements) {
                    if (element == nullptr) {
                        continue;
                    }

                    const ValueType from = element->result_type();
                    const ValueType promoted = variadic_promotion_of(from);

                    if (!(from == promoted)) {
                        element = &nodes.emplace_back<TypeCastNode>(promoted, element, true);
                    }
                }

                continue;
            }

            // parser planted AddrOf after peeling known pointers. a generic body's
            // receiver was unknown then: address_member_receiver replays the peel.
            // a by-value `$this` unwraps that AddrOf and does not re-address
            if (i == 0 && call.is_member_lookup() && call.decl->has_receiver()) {
                call.arguments[i] = address_member_receiver(nodes, call.arguments[i], expected, /*replay=*/true);
            }

            wrap_argument(call.arguments[i], expected, call.token_function_name, nodes);

            // **a receiver refused for its const-ness gets no residual cast.** `ptr<const Foo>` and
            // `ptr<Foo>` are the same value, so there is nothing here for codegen to lower - the
            // cast's only effect would be visitTypeCast reporting "cannot implicitly convert",
            // drowning the located refusal AST::TypeChecker::check_receiver_const words about the
            // same call
            if (i == 0 && const_receiver_refused(*call.decl, call.arguments[i]->result_type())) {
                continue;
            }

            residual_cast(call.arguments[i], expected, nodes);
        }

        call.settlement = CallSettlement::t_settled;
    }

    void CallResolver::coerce_arguments(IndirectCallExprNode &call, NodeCollection &nodes)
    {
        const ValueType callee_type = call.callee_type();
        assert(callee_type.has_signature() && "coercing an indirect call with no signature");

        const auto &signature = callee_type.signature();

        for (size_t i = 0; i < call.arguments.size() && i < signature.parameter_types.size(); i++) {
            coerce_argument(
                call.arguments[i],
                signature.parameter_types[i],
                call.token,
                nodes
            );
        }

        call.settlement = CallSettlement::t_settled;
    }

    CallResolver::Result CallResolver::settle(
        FunctionCallExprNode &call,
        NodeCollection &nodes,
        const CodeRef &at,
        bool report,
        const Reach &reach
    )
    {
        // both terminal states answer from the node, so asking again costs nothing and reports
        // nothing - which is what lets the fixpoint ask about every call every round
        if (call_is_terminal(call.settlement)) {
            return call.settlement == CallSettlement::t_settled ? Result::t_settled : Result::t_failed;
        }

        // the state, not `decl == nullptr`, decides which half runs. they agree for every call this
        // resolver made, and differ for the one other producer of a decided call - the ownership
        // pass, whose drops and copies name their callee outright and owe only the coercion
        if (call.settlement == CallSettlement::t_unresolved) {
            // parser planted AddrOf of an unknown receiver (`$c->arg($k)->arg($v)` while `$k`
            // was still untyped). once the inner call settles to `C&`, that AddrOf is `C&&` and
            // ranking is final. replay the peel before choose_declaration so both overloads
            // see `C&`. coerce_arguments still replays after a winner, for by-value `$this`
            if (call.is_member_lookup() && !call.arguments.empty()) {
                call.arguments[0] = address_member_receiver(nodes, call.arguments[0], /*replay=*/true);
            }

            const auto candidates = candidates_for(call, reach);

            // retryable, deliberately: a member call's candidates come from its receiver's type,
            // which a later round may still make concrete. so this is not a terminal state
            if (candidates.empty()) {
                // a leftover case is in the table and not in the overload set, so "no such function"
                // is the wrong sentence. final either way: the case list is complete before any body
                // is parsed, and a later round declares no leftover constructor
                if (!call.static_owner.is_unknown()) {
                    const std::string refusal =
                        enum_case_construction_refusal(call.static_owner, call.lookup_name());

                    if (!refusal.empty()) {
                        _collector.collect_issue<Issue::GenericError>(at, refusal);
                        call.settlement = CallSettlement::t_failed;
                        return Result::t_failed;
                    }
                }

                return Result::t_unknown_name;
            }

            const auto chosen = choose_declaration(call, candidates, at, report, nodes, reach);

            if (chosen == Result::t_failed) {
                call.settlement = CallSettlement::t_failed;
            }

            if (chosen != Result::t_settled) {
                return chosen;
            }
        }

        // a generic callee is the monomorphizer's: it determines the type arguments, clones the
        // instance and rewires `decl` to it, and only then are there concrete parameters to fit
        // anything to. so this half of the state machine runs again after that one
        if (call.decl->is_generic()) {
            // `.make(5)` at `take<A>(Dep<A>)` has to name Dep<A> as owner before we wait
            // for the instance. names stay on the call so can_instantiate can still bind
            const ArgumentBinding binding = bind_arguments(
                *call.decl,
                call.arguments,
                call.argument_names
            );
            if (binding.kind == ArgumentBindKind::t_ok) {
                seed_bound_static_owners(call, call.decl, binding, _collector);
            }
            return Result::t_pending;
        }

        // after the instance exists, so a default still mentioning T is cloned from the substituted
        // recipe rather than the template's. names stay on the call until here, which is what lets
        // can_instantiate bind a named list against the template before this runs
        if (!apply_binding_to_call(call, at, nodes, _collector)) {
            call.settlement = CallSettlement::t_failed;
            return Result::t_failed;
        }

        return fit_arguments(
            call.arguments,
            [&](size_t i) { return call.decl->args[i]->type(); },
            call.decl->args.size(),
            _collector,
            nodes,
            at,
            reach,
            [&] { coerce_arguments(call, nodes); }
        );
    }

    CallResolver::Result CallResolver::settle(
        IndirectCallExprNode &call,
        NodeCollection &nodes,
        const CodeRef &at,
        const Reach &reach
    )
    {
        if (call_is_terminal(call.settlement)) {
            return call.settlement == CallSettlement::t_settled ? Result::t_settled : Result::t_failed;
        }

        const ValueType callee_type = call.callee_type();

        if (is_undetermined_type(callee_type)) {
            return Result::t_pending;
        }

        // TypeChecker words a determined non-callable. terminal so OwnershipPass can walk
        if (!callee_type.has_signature()) {
            call.settlement = CallSettlement::t_failed;
            return Result::t_failed;
        }

        const auto &signature = callee_type.signature();

        return fit_arguments(
            call.arguments,
            [&](size_t i) { return signature.parameter_types[i]; },
            signature.parameter_types.size(),
            _collector,
            nodes,
            at,
            reach,
            [&] { coerce_arguments(call, nodes); }
        );
    }
};
