#include "AST/ASTMonomorphizer.h"

#include "AST/ASTClone.h"
#include "AST/ASTFile.h"
#include "AST/ASTModule.h"
#include "AST/ASTRegion.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ExprNode.h"
#include "AST/MatchExprNode.h"
#include "AST/TypeNode.h"
#include "AST/TypeCastNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "AST/VarNode.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTCallResolution.h"
#include "AST/ASTCallableProperty.h"
#include "AST/ASTCollectionLiteral.h"
#include "AST/ASTConformance.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTIssue.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTNullability.h"
#include "AST/ASTTypeParam.h"
#include "AST/ASTOwnership.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTVisibility.h"
#include "Debugging.h"

#include <algorithm>
#include <fmt/core.h>
#include <iostream>
#include <ranges>

namespace AST
{
    namespace
    {
        // two questions, two guards: depth is a recursively growing type; instance
        // count is an OOM backstop. a program may instantiate array for every type
        // it names. MAX_ROUNDS is the fixpoint itself not converging
        constexpr size_t MAX_TYPE_DEPTH = 32;
        constexpr size_t MAX_INSTANCES = 1'000'000;
        constexpr size_t MAX_ROUNDS = 256;

        // what `$x = match { ... => $list, else => [0] }` declares: a literal waits for a destination, and
        // the arm that has a type is it. unknown where no arm waits, or none has one yet
        ValueType met_by_literal_arms(const ExprNode &init, Collector &collector)
        {
            if (init.get_node_type() != NodeType::n_expr_match) {
                return ValueType::make_unknown();
            }

            ValueType met = ValueType::make_unknown();
            CollectionLiteralExprNode *waiting = nullptr;
            bool typed = false;

            for (const MatchExprNode::Arm &arm : static_cast<const MatchExprNode &>(init).arms) {
                if (arm.value == nullptr || is_written_null(arm.value) || expression_never_returns(*arm.value)) {
                    continue;
                }

                CollectionLiteralExprNode *written = collection_literal_of(arm.value);

                if (written != nullptr && !written->bound_type.has_value()) {
                    waiting = waiting != nullptr ? waiting : written;
                }
                else if (!typed) {
                    typed = true;
                    met = ValueType::make_mutable(value_type_of(arm.value->result_type()));
                }
            }

            if (waiting == nullptr) {
                return ValueType::make_unknown();
            }

            return typed ? met : collection_literal_type_for(*waiting, collector.core_types, collector.type_registry).type;
        }
    }

    Monomorphizer::Monomorphizer(Bundle &bundle)
        : _bundle(bundle), _collector(bundle.collector), _ownership(bundle),
          _const_folding(bundle), _operators(bundle), _guards(bundle), _matches(bundle), _casts(bundle),
          _foreach(bundle), _interpolation(bundle)
    {
        _trace = std::getenv("ECO_TRACE_MONO") != nullptr;
    }

    CodeRef Monomorphizer::code_ref_for(Module &mod, const TokenReference &token)
    {
        return CodeRef{&mod, token.make_slice()};
    }

    std::optional<std::vector<ValueType>> Monomorphizer::determine_type_args(FunctionCallExprNode *call, Module &mod, bool &is_error)
    {
        const FunctionDeclNode *tmpl = call->decl;

        // the inference rules themselves are AST::can_instantiate's, which the parser scores
        // candidates with. everything below is the half the parser must *not* do: a template that
        // cannot take a call is an overload filter there and a diagnostic here, and this is the only
        // place that difference lives
        const Instantiation inst = can_instantiate(tmpl, *call, _collector);

        switch (inst.blame) {
        case InstantiationBlame::t_type_argument_count:
            _collector.collect_issue<Issue::GenericError>(code_ref_for(mod, call->token_function_name), "Wrong number of type arguments for generic function '" + tmpl->func_name() + "'");
            is_error = true;
            return std::nullopt;

        case InstantiationBlame::t_argument_count:
            _collector.collect_issue<Issue::GenericError>(code_ref_for(mod, call->token_function_name), fmt::format("Argument count mismatch for generic function '{}': it takes {}, {} given", tmpl->func_name(), tmpl->args.size() - tmpl->implicit_arg_count(), call->arguments.size() - tmpl->implicit_arg_count()));
            is_error = true;
            return std::nullopt;

        case InstantiationBlame::t_unbound_parameter:
            // nothing binds this parameter and nothing later will, so it is a real "cannot infer"
            // rather than a not-yet
            _collector.collect_issue<Issue::UnresolvedTypeParameter>(
                code_ref_for(mod, call->token_function_name),
                "Cannot infer type parameter '" + inst.param->name + "' of generic '"
                    + tmpl->func_name() + "' from the call arguments; specify it explicitly, e.g. "
                    + tmpl->func_name() + "<...>(...)"
            );
            is_error = true;
            return std::nullopt;

        case InstantiationBlame::t_constraint:
            if (inst.param->is_value_param() && inst.bound.is_const_value()) {
                const IntegerTokenBits written = bits_of_const_value(inst.bound);
                if (!const_generic_token_fits(inst.param->value_type, written)) {
                    _collector.collect_issue<Issue::IntegerOverflow>(
                        code_ref_for(mod, call->token_function_name),
                        const_generic_token_refusal(inst.param->value_type, written)
                    );
                    is_error = true;
                    return std::nullopt;
                }
            }

            {
                _collector.collect_issue<Issue::UnsatisfiedTypeConstraint>(
                    code_ref_for(mod, call->token_function_name),
                    unsatisfied_constraint_sentence(
                        inst.param->name,
                        tmpl->func_name(),
                        inst.constraint_label(),
                        inst.constraint_atoms(),
                        inst.bound
                    )
                );
            }
            is_error = true;
            return std::nullopt;

        case InstantiationBlame::t_undecided_parameter:
            // this call lives inside an un-instantiated template body: its type arguments mention
            // the enclosing template's parameters, or a receiver is not resolved. skip it silently
            // and revisit once that template is instantiated, which substitutes them to concrete
            // types. this is why the inner Box<T>(...) of a generic factory is never instantiated as
            // Box<T> - only as Box<int32> after the factory is cloned for int32
            return std::nullopt;

        case InstantiationBlame::t_conflicting_binding:
        {
            const std::string got = inst.argument < call->arguments.size()
                    && call->arguments[inst.argument] != nullptr
                ? call->arguments[inst.argument]->result_type().get_type_desciption()
                : "unknown";
            const std::string param_name = inst.param != nullptr ? inst.param->name : "?";
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(mod, call->token_function_name),
                fmt::format(
                    "Type parameter '{}' of '{}' is bound to '{}' but argument {} has type '{}'",
                    param_name,
                    tmpl->func_name(),
                    inst.bound.get_type_desciption(),
                    tmpl->user_arg_number(inst.argument),
                    got
                )
            );
            is_error = true;
            return std::nullopt;
        }

        case InstantiationBlame::t_argument_shape:
            // an argument no substitution can make fit, which is AST::TypeChecker's diagnostic
            // against the instance rather than ours - it numbers the argument and names both types.
            // so fall through and instantiate, if the other parameters decided an instance
            break;

        case InstantiationBlame::n_none:
            break;
        }

        if (!inst.decided) {
            return std::nullopt;
        }

        bool argument_produces_no_value = false;
        for (ExprNode *arg : call->arguments) {
            if (arg != nullptr && expression_produces_no_value(*arg)) {
                argument_produces_no_value = true;
                break;
            }
        }

        // `law::defined` is asked of a call that may answer nothing, and is never run
        const bool asks_defined = builtin_kind_of(tmpl) == BuiltinKind::t_law_defined;

        for (const ValueType &arg : inst.type_arguments) {
            if (auto refusal = void_as_value_refusal(arg); refusal.has_value() && !asks_defined) {
                // a void *call* is rewrite_value_edge's "'f()' produces no value". do not
                // instantiate T = void on top of that, and do not add a second sentence
                if (!argument_produces_no_value) {
                    _collector.collect_issue<Issue::GenericError>(
                        code_ref_for(mod, call->token_function_name),
                        std::move(refusal.value())
                    );
                }
                is_error = true;
                return std::nullopt;
            }

            if (auto refusal = bare_generic_type_refusal(arg)) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(mod, call->token_function_name),
                    std::move(refusal.value())
                );
                is_error = true;
                return std::nullopt;
            }
        }

        return inst.type_arguments;
    }

    FunctionDeclNode *Monomorphizer::instantiate_into(
        FunctionDeclNode *tmpl,
        const std::vector<ValueType> &args,
        Module *home,
        const TokenReference *call_at
    )
    {
        InstanceKey key = std::make_tuple(static_cast<const FunctionDeclNode *>(tmpl), args);
        if (auto it = _func_instances.find(key); it != _func_instances.end()) {
            if (_trace) {
                std::cout << "[mono]   reuse existing instance of '" << tmpl->func_name() << "'" << std::endl;
            }
            return it->second;
        }

        auto module_it = _decl_module.find(tmpl);
        if (module_it == _decl_module.end()) {
            return nullptr;
        }
        home = home != nullptr ? home : module_it->second;

        const auto report_at = [&]() -> std::optional<CodeRef> {
            if (call_at != nullptr) {
                return code_ref_for(*home, *call_at);
            }
            if (tmpl->name_token.has_value()) {
                return code_ref_for(*home, tmpl->name_token.value());
            }
            return std::nullopt;
        };

        // growing type first, and before the clone: wrapping one more Box is a depth, not a
        // count of functions. located at the call that asked, so a recursive wrap names wrap
        // rather than whatever stdlib method the clone would have reached for next
        size_t depth = 0;
        for (const auto &arg : args) {
            depth = std::max(depth, generic_application_depth(arg));
        }

        if (depth > MAX_TYPE_DEPTH) {
            if (!_depth_cap_reported) {
                if (auto at = report_at()) {
                    _collector.collect_issue<Issue::GenericError>(
                        *at,
                        "generic '" + tmpl->func_name() + "' instantiated at type depth "
                            + std::to_string(depth)
                            + ", which is likely a recursively growing type"
                    );
                    _depth_cap_reported = true;
                }
            }
            return nullptr;
        }

        // OOM backstop, not a termination proof
        if (++_instance_count > MAX_INSTANCES) {
            if (!_instance_cap_reported) {
                if (auto at = report_at()) {
                    _collector.collect_issue<Issue::GenericError>(
                        *at,
                        "generic instantiation safety limit (" + std::to_string(MAX_INSTANCES)
                            + ") exceeded while resolving '" + tmpl->func_name()
                            + "' - this cap is an OOM guard, not a sign instantiation is looping"
                    );
                    _instance_cap_reported = true;
                }
            }
            return nullptr;
        }

        if (_trace) {
            std::cout << "[mono]   create new instance of '" << tmpl->func_name() << "'" << std::endl;
        }

        // clone the template into its home module, substituting T -> concrete throughout.
        // an instance must be fully concrete, so every one of the template's parameters has to be
        // bound: positional() asserts the arity, and the loop below asserts nothing is left over
        TypeSubstitution subst = TypeSubstitution::positional(tmpl->type_parameters, args);
        for (const auto *param : tmpl->type_parameters) {
            assert(subst.covers(param) && "instantiating a template with an incomplete substitution");
        }

        CloneContext cc(home->nodes, subst, _collector.type_registry);
        auto *instance = static_cast<FunctionDeclNode *>(tmpl->clone(cc));

        // stamp the instantiation identity onto the instance. the mangled name is built from
        // these, so without them two instantiations of a generic whose parameter shows up only
        // in the return type share one symbol - see FunctionDeclNode::instantiation_args
        instance->template_ref = tmpl;
        instance->instantiation_args = args;

        _func_instances[key] = instance;
        tmpl->instances.push_back(instance);

        // make the instance visible to codegen, which emits bodies from the file root children
        File *file = home->files().first();
        if (file && file->root) {
            file->root->children.push_back(make_ref(*instance));
            publish_cloned_closures(*instance, file, tmpl, args);
        }

        return instance;
    }

    // step A: a call naming a template becomes a call naming a concrete instance
    //
    // only the declaration is rewired here. fitting the arguments to it is step C's, through the one
    // implementation the parser also uses. a second copy of that loop would disagree about the
    // case B23 is: the parser runs for a concrete callee whose arguments are not typed yet, this
    // one only ever runs after substitution
    bool Monomorphizer::instantiate_generic_calls(size_t round)
    {
        bool progressed = false;

        for (auto &[call, mod, body] : snapshot_calls().calls) {
            if (_processed.count(call) || !call->decl || !call->decl->is_generic()) {
                continue;
            }

            bool is_error = false;
            auto args = determine_type_args(call, *mod, is_error);
            if (!args) {
                // reported errors are final; unresolved template-body calls retry later
                if (is_error) {
                    _processed.insert(call);
                }
                continue;
            }

            _processed.insert(call);

            if (_trace) {
                std::string arg_desc;
                for (size_t i = 0; i < args->size(); i++) {
                    arg_desc += (i > 0 ? ", " : "") + (*args)[i].get_type_desciption();
                }
                std::cout << "[mono] round " << round << ": resolve '" << call->decl->func_name()
                          << "' with <" << arg_desc << ">" << std::endl;
            }

            FunctionDeclNode *instance = instantiate_into(call->decl, *args, call->decl->is_law() ? mod : nullptr, &call->token_function_name);
            if (instance) {
                call->decl = instance;
                progressed = true;
            }
        }

        return progressed;
    }

    // a vtable slot is not a call site, so a method of View<int32> that nobody called has no
    // instance to point a table at. uninstantiated_implementations names the pairs; this mints
    // them so OwnershipPass walks the body and interface_implementations can name the instance.
    // helpers that are not a slot stay lazy
    bool Monomorphizer::instantiate_interface_methods()
    {
        bool progressed = false;

        const auto mint_slots = [&](ComplexType *ct) {
            for (const UninstantiatedImplementation &slot :
                 uninstantiated_implementations(ct, _collector.type_registry)) {
                if (get_or_create_function_instance(slot.tmpl, slot.args) != nullptr) {
                    progressed = true;
                }
            }
        };

        for (auto &module_ptr : _bundle.modules) {
            for (TypeDeclNode *node : module_ptr->nodes.of_type<TypeDeclNode>()) {
                ComplexType &ct = node->complex_type();

                if (!ct.is_class_kind() || node->is_generic() || ct.conformances().empty()) {
                    continue;
                }

                mint_slots(&ct);
            }
        }

        for (ComplexType *ct : _collector.type_registry.instantiations()) {
            if (ct == nullptr || !ct->is_class_kind() || !ct->is_instantiated()) {
                continue;
            }

            // interned as `Bag<E>` while the template is still being walked: instantiating a method
            // with those args produces a "concrete" body that still mentions E, and TypeChecker
            // then reports UnresolvedTypeParameter on `$this`
            if (std::ranges::any_of(ct->instantiation_args, [](const ValueType &arg) {
                    return contains_type_param(arg);
                })) {
                continue;
            }

            mint_slots(ct);
        }

        return progressed;
    }

    // step B: a variable whose type was inferred from a call that had not resolved yet
    //
    // `$b = Box<int32>(...)` captured the template's un-substituted return type at parse time, and
    // `$x = f(...)` on a call the parser could not settle captured void. now that those calls point
    // somewhere concrete, re-derive from the initializer. this is what unblocks a call that takes the
    // variable as an argument, which is why it runs inside the fixpoint and reports progress
    bool Monomorphizer::rederive_stale_variable_types()
    {
        bool progressed = false;

        for (auto &module_ptr : _bundle.modules) {
            Module &mod = *module_ptr;
            for (auto *decl : mod.nodes.of_type<VarDeclNode>()) {
                if (!decl->has_type() || !decl->init_expr) {
                    continue;
                }

                // is_undetermined_type rather than contains_type_param: an unresolved call answers
                // void, so a variable initialized from one is stale in exactly the same way as one
                // that captured a `T`, and reads as undetermined for exactly the same reason
                //
                // a written type_token is information: a `T` waits for substitution, a miss is
                // unresolved_type_name_refusal. only a minted undetermined type is stale. asked first,
                // since it is one load and the other reads the whole type
                if (decl->type_node()->type_token.has_value() || !is_undetermined_type(decl->type())) {
                    continue;
                }

                // **a guard's binding is not this sweep's to derive**, and the flag says exactly why:
                // `binds_unwrapped` *means* "this declaration's type is not its initializer's type", so
                // deriving it from the initializer is guaranteed to be one level wrong. a deferred one
                // carries an unknown placeholder that would look like an invitation - AST::GuardLowering
                // is what types it, from the payload the plan gave.
                //
                // one over a `T?` was typed by the parser, and is read off what its subject has become
                if (decl->binds_unwrapped) {
                    const ValueType subject = decl->init_expr->result_type();

                    if (!contains_type_param(decl->type()) || !subject.is_nullable() || is_undetermined_type(subject)) {
                        continue;
                    }

                    decl->set_type_node(&mod.nodes.emplace_back<TypeNode>(
                        infer_declaration_type(unwrapped_type_of(subject), decl->type().is_const())
                    ));
                    progressed = true;
                    continue;
                }

                // through the same rule the parser inferred with, rather than a second spelling of
                // it: the value the initializer reads as, and the `const` the declaration was
                // written with - which is still on the stale type, since make_const survives the
                // initializer's type being undetermined
                ValueType derived =
                    infer_declaration_type(*decl->init_expr, decl->type().is_const());

                if (is_undetermined_type(derived)) {
                    derived = infer_declaration_type(met_by_literal_arms(*decl->init_expr, _collector), decl->type().is_const());
                }

                if (is_undetermined_type(derived)) {
                    continue;  // initializer is not concrete yet either; revisit next round
                }

                auto &type_node = mod.nodes.emplace_back<TypeNode>(derived);
                decl->set_type_node(&type_node);
                progressed = true;
            }
        }

        return progressed;
    }

    // step B2: a closure environment property whose type came from a variable that was not typed yet
    //
    // Capture is decided in the parser, at the read, so the property took the captured variable's type
    // as it stood *then*. For `$b = Box<int32>(5)` that was the template's un-substituted `Box<T>`,
    // stale for precisely the reason step B's variables are.
    //
    // Re-derived from the place the capture reads rather than from a remembered type. `captured_values[i]`
    // is what fills the property, so the two cannot drift, and it answers for a capture of any shape -
    // which the declaration behind it would not, a transitive capture reading the enclosing
    // environment's property rather than a local.
    //
    // Immediately after step B, so a variable that round made concrete retypes its capture in the same
    // round. And before step C, so the body's `$__env->b->get()` resolves against `Box<int32>` rather
    // than finding only the template's method and reaching codegen unresolved.
    //
    // One environment per instance: ClosureExprNode::clone mints a fresh layout and
    // publish_cloned_closures stamps the enclosing instance's identity so two same-shape
    // captures do not share a symbol
    bool Monomorphizer::rederive_stale_capture_types()
    {
        bool progressed = false;

        for (auto &module_ptr : _bundle.modules) {
            for (auto *closure : module_ptr->nodes.of_type<ClosureExprNode>()) {
                ComplexType *environment = closure->environment_type;

                if (environment == nullptr) {
                    continue;  // nothing was captured, so there are no properties to retype
                }

                // by index: the capture list and the property list are built in one order, which is
                // what lets a store in gen_closure_expr find its slot
                for (size_t i = 0; i < closure->captured_values.size(); i++) {
                    if (closure->captured_values[i] == nullptr) {
                        continue;
                    }

                    // the place's own type, *not* value_result_type: a place read into a destination of
                    // the same shape keeps that shape, which is how a captured `int32&` stays a copy of
                    // the reference rather than of the pointee - and it is the type the parse site froze
                    const ValueType derived = closure->captured_values[i]->result_type();

                    if (is_undetermined_type(derived) || derived == environment->get_property_type(i)) {
                        continue;  // not concrete yet, or already what the property says
                    }

                    environment->set_property_type(i, derived);
                    progressed = true;
                }
            }
        }

        return progressed;
    }

    // step C: choose the declaration for any call that still has none, and fit the arguments of every
    // call whose arguments are finally typed
    //
    // after step B, so a local that step A made concrete *this* round is a determined argument in the
    // same round - and before ownership, so no body is walked with a call whose arguments have not
    // been fitted yet
    bool Monomorphizer::settle_calls()
    {
        CallResolver resolver(_collector);
        bool progressed = false;
        const LiveCalls live = snapshot_calls();

        for (const LiveCall &live_call : live.calls) {
            FunctionCallExprNode *call = live_call.call;
            Module *mod = live_call.module;

            // a settled call owes nothing, and a failed one is decided on types no later round can
            // change - re-deriving its match would re-derive its diagnostic with it
            if (call_is_terminal(call->settlement)) {
                continue;
            }

            const bool had_decl = call->decl != nullptr;
            const auto result = resolver.settle(
                *call,
                mod->nodes,
                code_ref_for(*mod, call->token_function_name),
                false,
                live_call.reach()
            );

            // a generic callee returns t_pending after choose_declaration has set `decl`. counting
            // only t_settled dropped that: the next round instantiates from `decl`, and without
            // progress the fixpoint stalls with the template never cloned. an implicit constructor
            // whose type declared `init` also arrives here with `decl` still null (parse left it
            // pending); after finalize_module_construction it settles, which the first arm counts
            if (result == CallResolver::Result::t_settled
                || (call->decl != nullptr && !had_decl)) {
                progressed = true;
            }
        }

        for (const LiveIndirectCall &live_call : live.indirect_calls) {
            IndirectCallExprNode *call = live_call.call;
            Module *mod = live_call.module;

            if (call_is_terminal(call->settlement)) {
                continue;
            }
            if (resolver.settle(*call, mod->nodes, CodeRef{mod, call->token.make_slice()}, live_call.reach())
                == CallResolver::Result::t_settled) {
                progressed = true;
            }
        }

        return progressed;
    }

    void Monomorphizer::report_unknown_name(FunctionCallExprNode &call, const CodeRef &at, const Reach &reach)
    {
        // **a shorthand first, because `lookup_namespace` no longer tells the kinds apart on its own.**
        // a `.timeout(30)` has none either, so the member arm below would read its first *argument* as
        // a receiver and report that `int32` has no member `timeout` - a sentence about a type nobody
        // wrote, pointing away from the thing that is actually missing
        if (call.is_shorthand_static_call()) {
            // an owner was named and the type simply declares no such static. the owner is concrete
            // here, so this is a real answer rather than a round that ran out
            if (call.static_owner.has_complex_type()) {
                _collector.collect_issue<Issue::UnknownStaticFunction>(
                    at,
                    call.token_function_name.value(),
                    call.static_owner.get_type_desciption()
                );
                return;
            }

            // nothing ever named an owner. reported at the `.`, which is where the missing information
            // belongs - the name is not the mistake
            _collector.collect_issue<Issue::UnboundShorthandCall>(
                at_token(at, call.token_shorthand_dot),
                call.token_function_name.value()
            );
            return;
        }

        // `T(...)` through a type parameter. silent while the owner still mentions a type parameter
        // - that call sits in the template's own copy, whose clones carry the concrete type
        if (!call.constructed_type.is_unknown()) {
            if (is_undetermined_type(call.constructed_type)) {
                return;
            }

            _collector.collect_issue<Issue::CannotConstructType>(
                at,
                call.constructed_type.get_type_desciption()
            );
            return;
        }

        // `T::f(...)` through a type parameter. asked ahead of the member arm: a static call has
        // no lookup_namespace, and its first argument is not a receiver - reading it as one would
        // report that `int32` has no member `from` for `T::from(1)`
        if (!call.static_owner.is_unknown()) {
            if (is_undetermined_type(call.static_owner)) {
                return;
            }

            _collector.collect_issue<Issue::UnknownStaticFunction>(
                at,
                call.token_function_name.value(),
                call.static_owner.get_type_desciption()
            );
            return;
        }

        // which of the two remaining errors it is, is which kind of call it is - and that is
        // `lookup_namespace`, the one field that distinguishes them: a member call has none, because
        // its candidates come from the receiver sitting in argument 0
        if (call.lookup_namespace == nullptr
            && !call.arguments.empty() && call.arguments[0] != nullptr) {

            const ValueType receiver = target_type_of(call.arguments[0]->result_type());

            // **a receiver that still mentions a type parameter is a template's, not a program's.**
            // this call sits in an un-instantiated body, and the clones the fixpoint made are what
            // carry the concrete receiver - so `$c->count()` inside `f<T>(T& $c)` is answered by
            // `f<array<int32>>`'s copy and reporting the template's would blame the one body that
            // was never going to be emitted
            //
            // the same silence determine_type_args keeps for t_undecided_parameter, and the same
            // silence the generic-decl arm in finalize_calls keeps one branch up
            if (is_undetermined_type(receiver)) {
                return;
            }

            report_unknown_member(
                _collector,
                at,
                call.token_function_name.value(),
                receiver.get_type_desciption(),
                place_root_of(call.arguments[0])
            );
            return;
        }

        if (report_unreachable_function(_collector, at, call, reach)) {
            return;
        }
        _collector.collect_issue<Issue::UnknownFunction>(at, call.token_function_name.value());
    }

    void Monomorphizer::finalize_calls()
    {
        CallResolver resolver(_collector);

        // **shorthands last, and the order is the diagnostic.** the arena holds a call's arguments
        // ahead of the call itself, so `draw(.norm(2.0))` would reach the shorthand first and report
        // that nothing named its owner - true, but the thing worth saying is that `draw` is overloaded
        // and a shorthand cannot be what tells the overloads apart. letting the enclosing call speak
        // first lets it say so *and* mark the shorthand terminal, which is what leaves one diagnostic
        // rather than two for one mistake
        //
        // a shorthand nothing encloses is unaffected: its turn comes either way
        const LiveCalls live = snapshot_calls();
        auto ordered = live.calls;

        std::stable_partition(ordered.begin(), ordered.end(), [](const auto &entry) {
            return !entry.call->is_shorthand_static_call();
        });

        for (const LiveCall &live_call : ordered) {
            FunctionCallExprNode *call = live_call.call;
            Module *mod = live_call.module;

            // t_failed among the terminal states is what keeps this sweep from reporting a second
            // time on a call some round already reported. relying on the collector to
            // de-duplicate the identical message is not enough
            if (call_is_terminal(call->settlement)) {
                continue;
            }

            const CodeRef at = code_ref_for(*mod, call->token_function_name);

            // a call still naming a template is one inside a template nobody instantiated. silent,
            // exactly as determine_type_args is about it: the body is never emitted, and reporting it
            // would blame a declaration for going unused. finalize makes an inherited param of a
            // written template owner unbound, so Queue::into at file scope is t_unbound_parameter
            if (call->decl != nullptr && call->decl->is_generic()) {
                const Instantiation inst = can_instantiate(
                    call->decl,
                    *call,
                    _collector,
                    /*finalizing=*/true
                );
                if (inst.blame == InstantiationBlame::t_unbound_parameter && inst.param != nullptr
                    && !call_mentions_a_type_param(*call)) {
                    _collector.collect_issue<Issue::UnresolvedTypeParameter>(
                        at,
                        "Cannot infer type parameter '" + inst.param->name + "' of generic '"
                            + call->decl->func_name()
                            + "' from the call arguments; specify it explicitly, e.g. "
                            + call->decl->func_name() + "<...>(...)"
                    );
                    call->settlement = CallSettlement::t_failed;
                }
                continue;
            }

            if (call_mentions_a_type_param(*call)) {
                continue;
            }

            // no declaration after every round: genuinely undecidable, and now it *is* an error.
            // reported here rather than at the parse, because only being out of rounds proves that
            // nothing was going to answer the argument types. Collector::collect_issue de-duplicates
            // on (kind, token range, message), so a template body's call and each of its clones
            // report once between them
            if (call->decl == nullptr) {
                // **`t_unknown_name` is deliberately not reported by settle()** - "no such function"
                // and "no such member" are different errors at different tokens, so each caller words
                // its own. this sweep is the last caller, and it is the only one that can word a
                // *member* call whose receiver never became concrete: `parse_member_call` defers
                // those rather than reporting a receiver type the fixpoint had not answered yet,
                // which is what makes `$views[0]->count()` - an element access whose contract the
                // rewriter attaches mid-fixpoint - resolve at all
                const Reach reach = live_call.reach();
                if (resolver.settle(*call, mod->nodes, at, true, reach) == CallResolver::Result::t_unknown_name) {
                    report_unknown_name(*call, at, reach);
                }

                continue;
            }

            // a declaration, but an argument that never got a type - a string literal, an unbound
            // `null`. coerced anyway, which is precisely what happened before any of this deferral
            // existed, so the diagnostic the type checker gives it is unchanged
            resolver.coerce_arguments(*call, mod->nodes);
        }

        for (const LiveIndirectCall &live_call : live.indirect_calls) {
            IndirectCallExprNode *call = live_call.call;
            Module *mod = live_call.module;

            if (call_is_terminal(call->settlement)
                || arguments_mention_a_type_param(call->arguments)) {
                continue;
            }

            const CodeRef at{mod, call->token.make_slice()};
            resolver.settle(*call, mod->nodes, at, live_call.reach());

            if (call->settlement == CallSettlement::t_uncoerced
                && call->callee_type().has_signature()) {
                resolver.coerce_arguments(*call, mod->nodes);
            }
        }
    }

    bool Monomorphizer::bind(size_t round)
    {
        bool progressed = instantiate_generic_calls(round);
        progressed |= instantiate_interface_methods();
        progressed |= instantiate_law_obligations();
        progressed |= instantiate_generic_laws();
        progressed |= instantiate_invariants();
        return progressed;
    }

    bool Monomorphizer::decide()
    {
        // after bind (type queries need instantiation_args), ahead of desugar (rewriters mint calls
        // in arms about to vanish), before own (OwnershipPass walks a body once)
        return _const_folding.run_round();
    }

    bool Monomorphizer::desugar()
    {
        bool progressed = false;

        // operand syntax whose meaning the types just settled: a bracket over a container, an
        // operator over what was a bare type parameter. **ahead of retype**, because a declaration
        // inferred from `$a[0]` has no type at all until the element call is attached - and behind
        // bind, because it needs that round's types
        progressed |= _operators.run_round();

        // **after the rewriter and ahead of the loop lowering.** after, for two reasons that are the
        // rewriter's own: it performs the weak upgrade that turns a substituted `weak<Node>` into a
        // `Node?` - so the plan's nullable arm answers it rather than looking for a conformance - and
        // `$v = guard $slots[$i] else {...}` has no subject type until the bracket has become an
        // `operator []` call. ahead of the loop lowering, so a `foreach` over a guard's binding sees a
        // typed binding in this same round.
        //
        // and before own for its exact reason: AST::body_is_concrete answers false while
        // GuardNode::plan_decided is false, so the round a guard's plan lands in is the round its
        // body becomes eligible
        progressed |= _guards.run_round();

        // **after the rewriter, before retype.** after, because `foreach ($grid[0] as $row)` has no
        // source type until the bracket has become an `operator []` call. before, because `$__it` is
        // declared with no type node and that sweep is what types it, so lowering here saves a whole
        // round.
        //
        // and before own, which walks a body **exactly once, ever**: the round a loop lowers in has
        // to be the round its body becomes eligible. AST::body_is_concrete answers false while an
        // unlowered foreach is in the body
        progressed |= _foreach.run_round();

        // **before interpolation, and that is the whole of why it sits here.** a `"{$s}"` inside a
        // match arm is lowered in the first round that reaches it - that pass has no pending state
        // and no finalize - so a payload binding still untyped at that moment is a `str::from`
        // overload chosen against nothing at all.
        //
        // it derives its own subject's type rather than waiting for retype, which is what makes
        // running here possible - AST::MatchResolution::resolve says why, and a guard's binding
        // sets the precedent.
        //
        // and before own: AST::body_is_concrete answers false while MatchExprNode::patterns_decided
        // is false
        progressed |= _matches.run_round();

        // **after the match, before interpolation and own.** after, because a match arm can yield
        // the value being cast. before interpolation because a hole holding `$x as T` needs the
        // conversion decided the way a match binding does. before own: a declared conversion is a
        // call that returns an owner, and body_is_concrete answers false while an explicit
        // TypeCastNode is still undecided
        progressed |= _casts.run_round();

        // beside the loop lowering, and for two of its three reasons. **before settle**, because the
        // `str::from` and `append` calls it mints are exactly what that has to finish. **before
        // own**, because `str::from` returns an owning `string` and the buffer local is one, and a
        // body is walked exactly once; AST::body_is_concrete answers false while an unlowered
        // literal is in it
        progressed |= _interpolation.run_round();

        return progressed;
    }

    bool Monomorphizer::retype()
    {
        bool progressed = false;
        progressed |= rederive_stale_variable_types();

        // **after the re-derivation, and that order is the content**: bind/desugar may be what makes
        // a declaration's type concrete in this very round, and a literal written at a type that is
        // still undetermined would simply be skipped. AST::type_destination_literals is the
        // live-tree walk; this is only the moment
        progressed |= type_destination_literals(_bundle);
        progressed |= rederive_stale_capture_types();
        return progressed;
    }

    bool Monomorphizer::settle()
    {
        bool progressed = rewrite_callable_property_calls(_bundle);
        progressed |= settle_calls();
        return progressed;
    }

    bool Monomorphizer::own()
    {
        // resolve ownership for every body that is concrete now: erase its `mv` markers, report
        // the copies it cannot make, and insert its drops. inside the loop for the same reason
        // retype is - it both *needs* the concrete types this round produced and *produces* new
        // generic call sites (a drop of a `Box<int32>` local calls Box<T>'s destructor), which
        // the next round's bind instantiates through the ordinary path
        //
        // last of the six, so every call in a body it walks has already been fitted to its
        // parameters. a copy this pass inserts wraps an argument, and so does a coercion; doing
        // them in the other order would nest them the other way round
        return _ownership.run_round();
    }

    void Monomorphizer::finalize_each()
    {
        // **the fixpoint converged, so every transient node it owns has to be gone.** the two
        // rewriters leave a node in place while its types are still arriving, and nothing else ever
        // turns a permanent "not yet" into a diagnostic - PointerAdjuster throws for a survivor, and
        // it runs *before* run_semantic_passes gates on has_critical_issues(), so the abort landed on
        // top of whatever real error had explained it.
        //
        // in the round order, and for the round order's reason: a `const if` refused here leaves an
        // empty scope behind, and there is nothing left inside it for the ones below to blame
        _const_folding.finalize();
        _operators.finalize();
        _guards.finalize();
        _matches.finalize();
        _casts.finalize();
        _foreach.finalize();

        finalize_calls();
    }

    void Monomorphizer::run()
    {
        // map every function declaration to the module that owns it
        for (auto &module_ptr : _bundle.modules) {
            Module &mod = *module_ptr;
            for (auto *fn : mod.nodes.of_type<FunctionDeclNode>()) {
                _decl_module[fn] = &mod;
            }
        }

        // fixpoint: each round takes every call as far as the types now known allow, and cloning a
        // template exposes its body's calls - with concrete types - for the next round
        //
        // the six phases are ordered, and the order is the design. see each one
        bool progressed = true;
        size_t rounds = 0;
        while (progressed) {
            progressed = false;

            if (++rounds > MAX_ROUNDS) {
                // the fixpoint did not converge. locate the report at any generic call still
                // unresolved so the user has a concrete site to look at rather than a silent stall
                for (auto &[call, mod, body] : snapshot_calls().calls) {
                    if (call->decl && call->decl->is_generic() && !_processed.count(call)) {
                        _collector.collect_issue<Issue::GenericError>(
                            code_ref_for(*mod, call->token_function_name),
                            "monomorphization did not converge after " + std::to_string(MAX_ROUNDS)
                                + " rounds: generic '" + call->decl->func_name() + "' could not be resolved"
                        );
                        break;
                    }
                }
                break;
            }

            progressed |= bind(rounds);
            progressed |= decide();
            progressed |= desugar();
            progressed |= retype();
            progressed |= settle();

            // the pipeline says so, and nothing can be made of such a type
            if (_collector.type_registry.has_growing_type()) {
                return;
            }

            progressed |= own();
        }

        finalize_each();
    }

    namespace
    {
        // "name(int32, float64) -> Box<int32>" for a resolved instance. the signature itself is the
        // declaration's own rendering; only the return-type suffix belongs to this dump
        std::string describe_signature(const FunctionDeclNode *fn)
        {
            return fn->signature_description() + " -> " + fn->get_return_type().get_type_desciption();
        }
    }

    std::string Monomorphizer::debug_dump_instances() const
    {
        // instances created: the concrete clones the fixpoint produced from generic templates
        std::vector<std::string> instance_lines;
        std::unordered_set<const FunctionDeclNode *> instances;
        for (const auto &[key, instance] : _func_instances) {
            instances.insert(instance);

            // the key carries what the signature alone cannot: which template this came from and
            // which parameter took which type. without it a dump of `Box(int32) -> Box<int32>`
            // never says it is an instance of Box<T> at all
            const FunctionDeclNode *tmpl = std::get<0>(key);
            const std::vector<ValueType> &args = std::get<1>(key);

            std::string bindings;
            for (size_t i = 0; i < args.size(); i++) {
                if (i > 0) {
                    bindings += ", ";
                }
                bindings += (i < tmpl->type_parameters.size() ? tmpl->type_parameters[i]->name : "?")
                    + " = " + args[i].get_type_desciption();
            }

            instance_lines.push_back("- " + describe_signature(instance)
                + "  [" + tmpl->func_name() + "<" + bindings + ">]");
        }

        // rewired call sites: calls whose decl now points at one of those instances
        std::vector<std::string> call_lines;
        for (auto &module_ptr : _bundle.modules) {
            Module &mod = *module_ptr;
            for (auto *call : mod.nodes.of_type<FunctionCallExprNode>()) {
                if (!call->decl || !instances.count(call->decl)) {
                    continue;
                }
                std::string line = "- " + call->token_function_name.value() + "(";
                for (size_t i = 0; i < call->arguments.size(); i++) {
                    if (i > 0) {
                        line += ", ";
                    }
                    line += call->arguments[i]->result_type().get_type_desciption();
                }
                line += ") => " + describe_signature(call->decl);
                call_lines.push_back(line);
            }
        }

        // struct instantiations: the concrete ComplexTypes interned by the type registry. skip any
        // that still mention a type parameter (Box<T>) - those are template-body artifacts, not the
        // concrete instantiations (Box<int32>) the user cares about
        std::vector<std::string> struct_lines;
        for (const ComplexType *ct : _collector.type_registry.instantiations()) {
            bool concrete = true;
            for (const auto &arg : ct->instantiation_args) {
                if (contains_type_param(arg)) {
                    concrete = false;
                    break;
                }
            }
            if (concrete) {
                struct_lines.push_back("- " + ct->name.value_or("[anonymous]"));
            }
        }

        // deterministic output so the dump can be diffed and cross-checked against -a
        std::sort(instance_lines.begin(), instance_lines.end());
        std::sort(call_lines.begin(), call_lines.end());
        std::sort(struct_lines.begin(), struct_lines.end());

        auto section = [](const std::string &title, const std::vector<std::string> &lines) {
            std::string body = lines.empty() ? "  (none)\n" : "";
            for (const auto &line : lines) {
                body += DD::tabbify(line, 2) + "\n";
            }
            return title + "\n" + body;
        };

        std::string result = "Monomorphization instances\n{\n";
        result += DD::tabbify(
            section("Instances created (" + std::to_string(instance_lines.size()) + "):", instance_lines),
            2
        );
        result += DD::tabbify(section("Rewired call sites:", call_lines), 2);
        result += DD::tabbify(section("Struct instantiations:", struct_lines), 2);
        result += "}\n";
        return result;
    }
};
