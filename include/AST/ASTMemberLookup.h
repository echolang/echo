#ifndef ASTMEMBERLOOKUP_H
#define ASTMEMBERLOOKUP_H

#pragma once

#include "AST/ASTReach.h"
#include "AST/ASTValueType.h"

#include "Token.h"

#include <string>
#include <vector>

namespace AST
{
    class AddrOfExprNode;
    class Collector;
    class ExprNode;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class Module;
    class NodeCollection;
    class VarDeclNode;
    class VarRefNode;

    // what the type *declared* under `name`. an instantiation redirects through template_ref and
    // hands back the template's declarations. `$obj->name(...)` is find_receiver_functions: this
    // list, or the defaults the conformances offer when it is empty. that redirect is why
    // TypeRegistry::get_or_create_instantiation needs to know nothing about members
    std::vector<FunctionDeclNode *> find_member_functions(const ComplexType *ct, const std::string &name);

    // what `$obj->name(...)` can reach: the declared methods, or if none, the first interface's defaults.
    // `reach` drops an `extension` member from a module the asker does not admit
    std::vector<FunctionDeclNode *> find_receiver_functions(
        const ComplexType *ct,
        const std::string &name,
        const Reach &reach
    );

    // every default `ct`'s conformances offer under `name`, in conformance order, each once
    std::vector<FunctionDeclNode *> conformance_defaults(const ComplexType *ct, const std::string &name);

    // statics on `ct`, with the same template_ref redirect. not member_surface_namespace:
    // TypeRegistry names an instantiation `result<int32, string>`, and FunctionRegistry::overloads
    // walks outward (`Foo::f()` must not find a free `f`)
    std::vector<FunctionDeclNode *> find_static_functions(const ComplexType *ct, const std::string &name);

    // the closed static search for an owner type: ComplexType statics, or T::min()/T::max()
    // interned on an integer primitive. empty for a type parameter (not yet) and for anything
    // else. never a receiver walk - argument 0 of `usize::nope($b)` is not a method receiver.
    // CallResolver::candidates_for and function_ref_candidates both ask this
    std::vector<FunctionDeclNode *> find_static_functions(
        Collector &collector,
        const ValueType &owner,
        const std::string &name,
        const TokenReference &at,
        const Reach &reach
    );

    // the arity-1 static `error` a destination names, or null. `try` plants `return .error($__fail)`,
    // and the two askers (parse_try and GuardLowering) have to agree on whether that call exists
    FunctionDeclNode *error_carrier_of(const ValueType &destination);

    // **`->name(` through a callable property**, not a method. the property exists, its type
    // has a signature, and the type declares no member function of that name - so `$h->op(21)`
    // cannot steal a real method. one owner: the parser asks it when the receiver is already
    // typed, and rewrite_callable_property_calls retries it once an index or generic receiver
    // becomes concrete
    const ComplexType::Property *callable_property_of(const ValueType &type, const std::string &name);

    // **may a value arriving here name a static owner?** - asked of a destination type, by the two
    // things that have to agree about it: Parser::parse_return's gate on whether to hand the return
    // type down as a parse-time destination at all, and AST::bind_shorthand_to, which takes the owner.
    //
    // one predicate rather than a `has_complex_type()` at each, because the *peels* are the content -
    // a borrow parameter and a `T?` both name an owner their spelling does not
    bool destination_names_a_static_owner(const ValueType &destination);

    // the owner a destination names, peeled - or `unknown` when it names none. the answer
    // destination_names_a_static_owner is a yes/no over, so the peel is written once
    ValueType static_owner_of_destination(const ValueType &destination);

    // **gives a shorthand `.f(...)` the owner its destination names.** the exact shape of
    // AST::bind_null_to beside it, and for the same reason: a value with no type of its own, typed by
    // the place it is going, at whichever of the four positions can say.
    //
    // a no-op on anything that is not an unbound shorthand, and on a destination that names no owner -
    // that second one being a *not-yet* rather than a refusal, since a parameter still mentioning a
    // type parameter says nothing about anything. the refusal, when the destination is real and simply
    // has no owner to give, belongs to the finalizing sweep, which is the only reader that knows no
    // later round is coming
    //
    // **idempotent**, like bind_array_literal_to: several passes may reach one call, and the first
    // destination to name an owner is the one that meant it
    //
    // a leading `.of()->add(...)` is a member call whose receiver is the shorthand. the destination
    // of the whole expression names the owner of `.of()`; AST::unbound_shorthand_call_of walks that
    // spine, and this takes the owner. later steps type-check as ordinary member calls on whatever
    // that returns
    bool bind_shorthand_to(ExprNode *expr, const ValueType &destination);

    // the unbound shorthand at the left of a postfix spine, or null. a leading `.of()->add(...)`
    // / `.of()?->add(...)` is a member call (or optional chain) whose receiver is the shorthand,
    // so both readers walk the same peel: AddrOf / Deref / member-access / is_member_lookup's
    // receiver / optional-chain base. constructors, free calls, and statics (a type-parameter
    // owner included) are not a spine - `take(Box(.origin()))` binds `.origin()` from Box's parameter
    //
    // unbound is the whole question rather than a mode, both readers wanting a call still waiting on a
    // destination: bind_shorthand_to, whose binding an already-bound call must not have redone, and the
    // tie diagnostic, which is about an argument that has no type for the overloads to be told apart by
    FunctionCallExprNode *unbound_shorthand_call_of(ExprNode *expr);

    // there is deliberately no find_member_type here. a nested type is only ever reached through an
    // owner *named in source*, which is a declaration and never an instantiation, so there is nothing
    // for the template_ref redirect below to do - ComplexType::find_member_type_decl is the whole
    // lookup, and it hands back the declaration its three callers actually want. that also lines up
    // with the refusal of a nested type inside a *generic* owner at its declaration site: one
    // `Iterator` shared by `Box<int32>` and `Box<float>` is the right answer only while it cannot
    // mention `T`, and deciding that per instantiation is what TypeRegistry::derive_instantiation
    // would have to grow - it substitutes an instantiation's properties and conformances and knows
    // nothing about member types

    // the `#[implicit]` method that converts `from` to `to`, or null. source first: outbound method
    // on `from` (parameterless, return exactly `to`), then inbound static on `to` (sole parameter
    // exactly `from`). exact match, no chains. ranked t_declared_conversion, below every built-in.
    // a pair has one conversion: publish_implicit_conversion refuses a second in either direction
    FunctionDeclNode *find_implicit_conversion(const ValueType &from, const ValueType &to);

    // the outbound conversion `owner` already published to `to`, or null. the half of the lookup
    // publish_implicit_conversion asks so a second method to the same target is the same question,
    // not a second walk of the slot
    FunctionDeclNode *find_outbound_implicit_conversion(const ComplexType *owner, const ValueType &to);

    // the inbound conversion `owner` already published from `from`, or null. the inbound twin of
    // the function above: two statics that both take `int32` collide even when their names differ
    FunctionDeclNode *find_inbound_implicit_conversion(const ComplexType *owner, const ValueType &from);

    // `ct`'s destructor, or null when the type has none of its own. the same template_ref redirect
    // the overload lookup above does, and for the same reason: `Box<int32>` holds no destructor, the
    // template does, and the ownership pass hands the *template's* declaration to the drop call it
    // inserts so the monomorphizer's ordinary fixpoint instantiates it from the receiver type
    //
    // a type having no destructor does not mean it needs none - a struct whose property owns
    // something is destroyed member-wise. that question is AST::needs_destruction (ASTDestruction.h)
    FunctionDeclNode *find_destructor(const ComplexType *ct);

    // `ct`'s `init { }`, or null. the same template_or_self redirect find_destructor uses
    FunctionDeclNode *find_init(const ComplexType *ct);

    // is this constructor the one that says how to copy `self_value_type`?
    //
    // A user-written constructor whose parameter list is exactly one non-nullable borrow of its own type
    // - `Foo&` or `const Foo&` - *is* the copy constructor. Nothing had to be added to the language for
    // that. A constructor is an ordinary FunctionDeclNode, a borrow parameter an ordinary parameter, and
    // `Foo($a)` an ordinary overload resolution. So this recognises the declaration that can already be
    // written, rather than introducing a second construction path beside it.
    //
    // Asked here rather than in the parser, because it is the same rule find_copy_constructor answers
    // from the other direction - recognise versus retrieve - and one rule with two readers drifts.
    //
    // `self_value_type` is the struct's self type, which for a generic is the interned self-application
    // `Box<T>`. The comparison is ValueType::operator==, which is exact, so only `Box<T>&` matches and a
    // bare `Box&` - which resolves to the template - deliberately does not. The parser reports that
    // spelling rather than silently not recognising it
    bool is_copy_constructor(const FunctionDeclNode *decl, const ValueType &self_value_type);

    // `ct`'s copy constructor, or null. the type's **own slot first**, and only then the template_ref
    // redirect find_destructor does - the one lookup here that does not simply redirect
    //
    // a **written** copy constructor is a member like any other and lives on the template, so an
    // instantiation reaches it through the redirect and the monomorphizer's ordinary fixpoint
    // instantiates it from the receiver type. a **synthesized** one is per instantiation, like a
    // class's deinit, because whether the compiler can write it at all depends on the concrete
    // property types: `Box<Handle>` is a retain per field and `Box<Buffer>` has no copy at all. so an
    // instance's slot is not a cache of the template's - it holds a different declaration, and it wins
    //
    // the two can never both be set: AST::copy_is_synthesizable (ASTCopy.h) declines a type this very
    // lookup already answers for, and it is the only gate OwnershipPass synthesizes behind
    FunctionDeclNode *find_copy_constructor(const ComplexType *ct);

    // **argument 0 of a synthesized member call: the place, addressed unless it already is an address.**
    // the parameter is the borrow `Foo&`, so a value ranked against it would be no fit at all - but a
    // place that is *already* a pointer must be handed over bare. a synthesized class deinit's `$this` is
    // one, and so is a borrow parameter a `foreach` iterates. addressing one of those twice hands the
    // callee a `ptr<ptr<Foo>>`, which unifies against nothing: the call is then **never instantiated at
    // all, silently**, and only the type checker notices, far away. one function, because a rule whose
    // failure mode is silence must not have two copies of itself to keep in step - and it is asked of the
    // *expression*, so a receiver whose declaration is not typed yet answers `unknown` and gets addressed
    //
    // the arena overload is for a caller holding one without the module around it: AST::CallResolver
    // addresses an `#[implicit]` conversion's receiver while coercing, and coercion is handed the
    // NodeCollection alone. one body, so the rule stays single even where the seam differs
    ExprNode *receiver_for_member_call(NodeCollection &nodes, ExprNode *place);
    ExprNode *receiver_for_member_call(Module &module, ExprNode *place);

    // **`->`'s peel, then AddrOf.** every pointer level, so `$p->m()` on a `ptr<Foo>` calls
    // on `Foo`. parse plants this; CallResolver replays it on a stale AddrOf once a generic
    // body's receiver is concrete (`array&&` at `array&`). undetermined is not a pointer,
    // so parse AddrOfs the unknown and a later round peels. `replay` is CallResolver: a
    // seated T& from receiver_for_member_call is already the receiver and stays
    ExprNode *address_member_receiver(NodeCollection &nodes, ExprNode *receiver, bool replay = false);

    // CallResolver: `expected` is args[0]. a borrow still peels-then-AddrOf; a by-value
    // `$this` (`function take(mv $this)`) unwraps the planted AddrOf and does not re-address
    ExprNode *address_member_receiver(
        NodeCollection &nodes,
        ExprNode *receiver,
        const ValueType &expected,
        bool replay
    );

    // **the parser's wrap of `decl` as member-call argument 0.** `$el->m()` is AddrOf($el) because
    // `$el` was untyped at parse. ForeachLowering reseats it through receiver_for_member_call after
    // eliding to `const V&`; is_never_written skips it so the call, not the AddrOf, answers. a
    // written `&$el` is a different argument and is not this
    AddrOfExprNode *parser_receiver_addrof(const FunctionCallExprNode &call, const VarDeclNode &decl);

    // **seat `expr` as the initializer of a local a later member call will receive.**
    // AST::place_outlives_statement decides: a living place is borrowed, through
    // receiver_for_member_call; a call's result, and a place rooted in one, is owned -
    // addressing `Box()->n` is TemporaryMember. the local is typed from what it holds,
    // so `$local->m()` has a receiver type to resolve against. GuardLowering's
    // `$__guardN`, ForeachLowering's `$__src`, and the cursor `$__it` are the readers -
    // one function so a place that is already `T&` cannot become `ptr<ptr<T>>` in one
    // lowering and not the other
    void seat_receiver_local(Module &module, VarDeclNode &local, ExprNode *expr);

    // **`$local` as a place expression**, for a pass minting a call on a local it just declared. two
    // nodes and no rule of its own - it exists so the two shapes below share one spelling of it, since a
    // pass reaching for a *resolved* call on a local wants the receiver the unresolved one already builds
    // the concrete node rather than ExprNode&, so a caller building a NodeReference out of it can:
    // AST::make_ref is over a type that carries its own node_type
    VarRefNode &local_place(Module &module, VarDeclNode &local);

    // **a member call a pass synthesizes, with its callee already chosen.** a member call is a
    // FunctionCallExprNode with the receiver prepended - there is no other machinery - so all this owns is
    // the rule above and the settlement below.
    //
    // the call is published as **resolved but uncoerced**: there is no name to look up and no overload
    // set to search, and for an instantiation `callee` is the *template's* declaration - the
    // monomorphizer's next round binds the owner's parameters from the receiver and rewires the call to
    // the instance. fitting the receiver to the borrow parameter stays AST::CallResolver's, in a later
    // round, which is why both callers run inside that fixpoint
    FunctionCallExprNode &make_resolved_member_call(
        Module &module,
        FunctionDeclNode *callee,
        const TokenReference &at,
        ExprNode *place
    );

    // **a member call a pass synthesizes on a local it just minted, with the callee named rather than
    // chosen.** the receiver is `$local`, addressed through the rule above, and the call is left
    // **unresolved with `lookup_namespace` null** - which is the whole of what makes it a member call:
    // CallResolver::candidates_for reads the receiver's type off argument 0, and the fixpoint's own
    // settle_calls finishes it. A local a lowering declared is not typed until later in the round, and
    // an untyped receiver is exactly what receiver_for_member_call's `unknown` arm is for.
    //
    // it is also what makes an *erased* receiver work with no arm anywhere: find_member_functions finds
    // the requirement in the interface's own `_methods`, and ExprCodegen::gen_function_call routes on
    // FunctionDeclNode::is_interface_requirement().
    //
    // **two readers.** AST::ForeachLowering, for the three calls a cursor's own protocol declares -
    // `advance`, `current`, `key`. AST::InterpolationLowering, for `append` / `take` on the
    // `str::text` a multi-piece `"..."` becomes. AST::GuardLowering was a third and is not any
    // more: its callees come off AST::UnwrapPlan now, which is the rule IterationPlan::iterate
    // already stated
    FunctionCallExprNode &make_unresolved_member_call(
        Module &module,
        VarDeclNode &local,
        const std::string &name,
        const TokenReference &at
    );
};

#endif
