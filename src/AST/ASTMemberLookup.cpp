#include "AST/ASTMemberLookup.h"

#include "AST/ASTArgumentFit.h"
#include "AST/ASTReach.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTCollector.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"

#include <algorithm>

namespace
{
    // an instantiation carries the layout of `Box<int32>` but none of its members: they are the
    // template's declarations, instantiated per call site. so the receiver's *type* answers where to
    // look and ComplexType::template_or_self answers what is there - the null check is the only thing
    // this adds, and it is what lets every lookup below take an unchecked layout
    const AST::ComplexType *member_owner_of(const AST::ComplexType *ct)
    {
        return ct == nullptr ? nullptr : ct->template_or_self();
    }
}

std::vector<AST::FunctionDeclNode *> AST::find_member_functions(const AST::ComplexType *ct, const std::string &name)
{
    std::vector<AST::FunctionDeclNode *> candidates;

    const AST::ComplexType *owner = member_owner_of(ct);

    if (owner == nullptr) {
        return candidates;
    }

    // the name token rather than func_name(), which answers a std::string *by value*: this runs for
    // every method the owner declares, on every member call site
    for (auto *method : owner->methods()) {
        if (method->name_token.has_value() && method->name_token.value().value() == name) {
            candidates.push_back(method);
        }
    }

    return candidates;
}

std::vector<AST::FunctionDeclNode *> AST::find_receiver_functions(
    const AST::ComplexType *ct,
    const std::string &name,
    const Reach &reach
)
{
    // filtered before it decides: a member this reach cannot see hides no default
    std::vector<AST::FunctionDeclNode *> candidates = reach.members_seen(find_member_functions(ct, name));

    if (!candidates.empty()) {
        return candidates;
    }

    candidates = conformance_defaults(ct, name);

    // first interface wins; a second is check_default_ambiguity's error, not an ambiguous call
    if (!candidates.empty()) {
        const AST::ComplexType *first = candidates.front()->owner_type;

        std::erase_if(candidates, [first](const AST::FunctionDeclNode *offered) {
            return offered->owner_type != first;
        });
    }

    return reach.members_seen(std::move(candidates));
}

std::vector<AST::FunctionDeclNode *> AST::conformance_defaults(const AST::ComplexType *ct, const std::string &name)
{
    std::vector<AST::FunctionDeclNode *> defaults;

    if (ct == nullptr) {
        return defaults;
    }

    // the template answers which interface; default_receiver_bindings binds its arguments at the call
    for (const AST::ValueType &conformance : ct->conformances()) {
        if (!conformance.is_interface()) {
            continue;
        }

        for (AST::FunctionDeclNode *requirement : find_member_functions(conformance.get_complex_type(), name)) {
            if (requirement->default_decl != nullptr
                && std::ranges::find(defaults, requirement->default_decl) == defaults.end()) {
                defaults.push_back(requirement->default_decl);
            }
        }
    }

    return defaults;
}

std::vector<AST::FunctionDeclNode *> AST::find_static_functions(const AST::ComplexType *ct, const std::string &name)
{
    std::vector<AST::FunctionDeclNode *> candidates;

    const AST::ComplexType *owner = member_owner_of(ct);

    if (owner == nullptr) {
        return candidates;
    }

    // deliberately not asking what *kind* `owner` is. a lookup is a retrieval, and whether a `static`
    // may be declared on a given kind was already answered where it was written - which is what will
    // let an enum's case constructors be read out of this list with nothing here to change
    for (auto *fn : owner->static_methods()) {
        if (fn->name_token.has_value() && fn->name_token.value().value() == name) {
            candidates.push_back(fn);
        }
    }

    return candidates;
}

AST::FunctionDeclNode *AST::error_carrier_of(const AST::ValueType &destination)
{
    const ValueType owner = static_owner_of_destination(destination);

    if (!owner.has_complex_type()) {
        return nullptr;
    }

    for (FunctionDeclNode *candidate : find_static_functions(owner.get_complex_type(), "error")) {
        if (candidate != nullptr
            && candidate->args.size() == candidate->implicit_arg_count() + 1) {
            return candidate;
        }
    }

    return nullptr;
}

std::vector<AST::FunctionDeclNode *> AST::find_static_functions(
    Collector &collector,
    const ValueType &owner,
    const std::string &name,
    const TokenReference &at,
    const Reach &reach
)
{
    if (owner.is_type_param()) {
        return {};
    }

    if (owner.has_complex_type()) {
        return reach.members_seen(find_static_functions(owner.get_complex_type(), name));
    }

    if (FunctionDeclNode *bound = integer_bound_decl(collector, owner, name, at)) {
        return { bound };
    }

    return {};
}

const AST::ComplexType::Property *AST::callable_property_of(
    const AST::ValueType &type,
    const std::string &name
)
{
    // the compiler's own slots are nobody's to read, called or not
    if (!type.has_property_layout() || !AST::compiler_slot_refusal(name).empty()) {
        return nullptr;
    }

    ComplexType *ct = type.get_complex_type();
    const ComplexType::Property *property = ct->find_property(name);

    if (property == nullptr || !property->type.has_signature()) {
        return nullptr;
    }

    if (!find_member_functions(ct, name).empty()) {
        return nullptr;
    }

    return property;
}

bool AST::destination_names_a_static_owner(const AST::ValueType &destination)
{
    return static_owner_of_destination(destination).has_complex_type();
}

AST::ValueType AST::static_owner_of_destination(const AST::ValueType &destination)
{
    // the borrow peel is AST::parameter_auto_borrows', the one predicate that owns "does this
    // parameter position take an address", and the nullable one follows it: what a `result<T, E>& $r`
    // parameter receives is a `result<T, E>` the caller materialises, and what a `result<T, E>? $r`
    // receives is the payload's - the optional's own wrapper declares nothing.
    //
    // deliberately not AST::implicit_conversion_target, which is those same peels plus a make_mutable:
    // this answer is a call's `static_owner` rather than a comparison, so the const it was written
    // with is part of the type it names
    ValueType wanted = destination;

    if (parameter_auto_borrows(wanted)) {
        wanted = wanted.pointee();
    }

    if (wanted.is_nullable()) {
        wanted = ValueType::make_non_nullable(wanted);
    }

    // a type parameter, a `void`, an `unknown` - nothing has said what this is yet, and answering
    // "no owner" for one would turn a not-yet into a refusal
    if (!wanted.has_complex_type()) {
        return ValueType::make_unknown();
    }

    return wanted;
}

AST::FunctionCallExprNode *AST::unbound_shorthand_call_of(AST::ExprNode *expr)
{
    while (expr != nullptr) {
        if (expr->get_node_type() == AST::NodeType::n_expr_call) {
            auto *call = static_cast<AST::FunctionCallExprNode *>(expr);

            if (call->is_shorthand_static_call() && call->static_owner.is_unknown()) {
                return call;
            }

            // member call: receiver is argument 0. a constructor or static stops
            // here, so Box(.origin()) / T::from(.origin()) bind from the parameter
            if (!call->is_member_lookup()) {
                return nullptr;
            }

            expr = call->arguments[0];
            continue;
        }

        if (expr->get_node_type() == AST::NodeType::n_expr_optional_chain) {
            expr = static_cast<AST::OptionalChainExprNode *>(expr)->base;
            continue;
        }

        // parse_member_call plants AddrOf(receiver), and may wrap pointer receivers in Deref
        if (expr->get_node_type() == AST::NodeType::n_expr_addrof) {
            expr = static_cast<AST::AddrOfExprNode *>(expr)->operand;
            continue;
        }

        if (expr->get_node_type() == AST::NodeType::n_expr_deref) {
            expr = static_cast<AST::DerefExprNode *>(expr)->operand;
            continue;
        }

        if (expr->get_node_type() == AST::NodeType::n_member_access) {
            expr = static_cast<AST::MemberAccessNode *>(expr)->get_base_node().unsafe_ptr<AST::ExprNode>();
            continue;
        }

        return nullptr;
    }

    return nullptr;
}

bool AST::bind_shorthand_to(AST::ExprNode *expr, const AST::ValueType &destination)
{
    bool changed = false;
    auto *shorthand = unbound_shorthand_call_of(expr);

    if (shorthand != nullptr) {
        const ValueType owner = static_owner_of_destination(destination);

        if (owner.has_complex_type()) {
            shorthand->static_owner = owner;

            // back to unresolved so the next round looks the name up against the owner it now has. the earlier
            // rounds answered t_unknown_name, which settle() deliberately leaves non-terminal for exactly this
            shorthand->settlement = CallSettlement::t_unresolved;
            changed = true;
        }
    }

    // dest names the instance a written template owner could not: `Queue::into` at `Queue<int32>`.
    // walk the same spine shorthand does, so `.of()->into(...)` seeds too
    FunctionCallExprNode *call = shorthand;
    if (call == nullptr && expr != nullptr && expr->get_node_type() == NodeType::n_expr_call) {
        call = static_cast<FunctionCallExprNode *>(expr);
    }

    if (call == nullptr
        || call->static_owner.is_unknown()
        || !call->static_owner.has_complex_type()) {
        return changed;
    }

    const ValueType dest_owner = static_owner_of_destination(destination);

    if (!dest_owner.has_complex_type()) {
        return changed;
    }

    ComplexType *written = call->static_owner.get_complex_type();
    ComplexType *wanted = dest_owner.get_complex_type();

    if (written == nullptr || wanted == nullptr
        || wanted->template_or_self() != written->template_or_self()
        || !wanted->is_instantiated()
        || written->is_instantiated()) {
        return changed;
    }

    call->static_owner = dest_owner;
    // a generic decl already chosen is waiting on instantiate. flipping back to
    // unresolved re-chooses the template next round and `_processed` then skips rewire
    if (call->decl == nullptr || !call->decl->is_generic()) {
        call->settlement = CallSettlement::t_unresolved;
    }

    return true;
}

AST::FunctionDeclNode *AST::find_outbound_implicit_conversion(
    const AST::ComplexType *owner,
    const AST::ValueType &to
)
{
    owner = member_owner_of(owner);

    if (owner == nullptr) {
        return nullptr;
    }

    for (AST::FunctionDeclNode *candidate : owner->implicit_conversions()) {
        if (candidate->has_receiver() && candidate->get_return_type() == to) {
            return candidate;
        }
    }

    return nullptr;
}

AST::FunctionDeclNode *AST::find_inbound_implicit_conversion(
    const AST::ComplexType *owner,
    const AST::ValueType &from
)
{
    owner = member_owner_of(owner);

    if (owner == nullptr) {
        return nullptr;
    }

    // a comparison: publish already refused a borrow parameter, so the source is the
    // declared type and implicit_conversion_source is what peels a T& argument first
    for (AST::FunctionDeclNode *candidate : owner->implicit_conversions()) {
        if (!candidate->has_receiver()
            && candidate->args.size() == 1
            && candidate->parameter_type(0) == from) {
            return candidate;
        }
    }

    return nullptr;
}

AST::FunctionDeclNode *AST::find_implicit_conversion(const AST::ValueType &from, const AST::ValueType &to)
{
    // never to itself - `t_exact` already answered the identity case, and admitting it here would
    // let a type convert to itself. inbound and outbound both refuse that at the declaration too
    if (from == to) {
        return nullptr;
    }

    // the published slot, not a walk of every method: this runs from the bottom of argument_fit, once
    // per candidate per argument per fixpoint round. a type has one or two entries here, so a flat
    // scan of them is the whole cost - and the list holds only declarations
    // publish_implicit_conversion accepted, so there is nothing left to check but the target (outbound)
    // or the source (inbound). a pair has one conversion: the publisher refuses a second in either
    // direction, so the order here no longer picks a winner
    // a receiver is a non-nullable borrow, so a `Feet?` handle never reaches `Feet`'s conversion
    if (from.has_complex_type() && !from.is_nullable()) {
        if (auto *found = find_outbound_implicit_conversion(from.get_complex_type(), to)) {
            return found;
        }
    }

    if (to.has_complex_type()) {
        return find_inbound_implicit_conversion(to.get_complex_type(), from);
    }

    return nullptr;
}

AST::FunctionDeclNode *AST::find_destructor(const AST::ComplexType *ct)
{
    const AST::ComplexType *owner = member_owner_of(ct);

    return owner == nullptr ? nullptr : owner->destructor();
}

AST::FunctionDeclNode *AST::find_init(const AST::ComplexType *ct)
{
    const AST::ComplexType *owner = member_owner_of(ct);

    return owner == nullptr ? nullptr : owner->type_init();
}

bool AST::is_copy_constructor(const AST::FunctionDeclNode *decl, const AST::ValueType &self_value_type)
{
    // exactly one parameter, and args[0] *is* it: a constructor's `$this` is a body-local of value
    // type rather than a receiver argument, so there is no implicit_arg_count() offset to apply here
    // the way a method's or a destructor's would need one
    if (decl == nullptr || !decl->is_constructor() || decl->args.size() != 1) {
        return false;
    }

    const AST::ValueType param = decl->parameter_type(0);

    // a borrow, which is a pointer that cannot be null. `ptr<Foo>` is a legitimately different
    // constructor - it takes an address that may be nothing - and must not be captured
    if (!param.is_pointer() || param.is_nullable()) {
        return false;
    }

    // const dropped on both sides, so `const Foo&` is recognised too. that is the natural spelling
    // for a copy, and it costs nothing at the call site: is_implicitly_convertible already accepts a
    // `Foo&` argument for a `const Foo&` parameter, so the plain borrow the ownership pass builds
    // needs no cast. it does mean `Foo&` and `const Foo&` are two *different* signatures that both
    // answer here, which is why the parser reports the second one itself - register_function sees no
    // duplicate
    return AST::ValueType::make_mutable(param.pointee()) == AST::ValueType::make_mutable(self_value_type);
}

AST::FunctionDeclNode *AST::find_copy_constructor(const AST::ComplexType *ct)
{
    if (ct == nullptr) {
        return nullptr;
    }

    // the type's own slot first - see the header for why this one lookup does not simply redirect.
    // for anything but an instantiation that slot is the only one there is
    if (auto *own = ct->copy_constructor()) {
        return own;
    }

    return ct->is_instantiated() ? ct->template_ref->copy_constructor() : nullptr;
}

AST::ExprNode *AST::receiver_for_member_call(AST::NodeCollection &nodes, AST::ExprNode *place)
{
    if (place->result_type().is_pointer()) {
        return place;
    }

    return &nodes.emplace_back<AST::AddrOfExprNode>(place);
}

AST::ExprNode *AST::address_member_receiver(
    AST::NodeCollection &nodes,
    AST::ExprNode *receiver,
    const AST::ValueType &expected,
    bool replay
)
{
    if (parameter_auto_borrows(expected)) {
        return address_member_receiver(nodes, receiver, replay);
    }

    // by-value `$this`: unwrap the planted AddrOf, do not re-address
    if (receiver != nullptr && receiver->get_node_type() == AST::NodeType::n_expr_addrof) {
        return static_cast<AST::AddrOfExprNode *>(receiver)->operand;
    }

    return receiver;
}

AST::ExprNode *AST::address_member_receiver(
    AST::NodeCollection &nodes,
    AST::ExprNode *receiver,
    bool replay
)
{
    if (receiver == nullptr) {
        return receiver;
    }

    AST::ExprNode *self = receiver;

    // parse planted AddrOf of an unknown. unwrap so a later round peels now that
    // the type is known (`array&&` at `array&`). a seated AddrOf of a value stays
    if (self->get_node_type() == AST::NodeType::n_expr_addrof) {
        auto *addrof = static_cast<AST::AddrOfExprNode *>(self);
        const AST::ValueType planted = addrof->operand->result_type();
        if (!type_is_determined_for_fit(planted) || !planted.is_pointer()) {
            return self;
        }

        self = addrof->operand;
    } else if (replay) {
        // CallResolver: a T& receiver_for_member_call seated is already the receiver
        return receiver;
    }

    AST::ValueType type = self->result_type();
    while (type.is_pointer()) {
        self = &nodes.emplace_back<AST::DerefExprNode>(self);
        type = type.pointee();
    }

    return &nodes.emplace_back<AST::AddrOfExprNode>(self);
}

AST::ExprNode *AST::receiver_for_member_call(AST::Module &module, AST::ExprNode *place)
{
    return receiver_for_member_call(module.nodes, place);
}

AST::AddrOfExprNode *AST::parser_receiver_addrof(const AST::FunctionCallExprNode &call, const AST::VarDeclNode &decl)
{
    if (!call.is_member_lookup()) {
        return nullptr;
    }

    AST::ExprNode *arg = call.arguments[0];

    if (arg->get_node_type() != AST::NodeType::n_expr_addrof) {
        return nullptr;
    }

    auto *addrof = static_cast<AST::AddrOfExprNode *>(arg);

    if (place_root_of(addrof->operand) != &decl) {
        return nullptr;
    }

    return addrof;
}

void AST::seat_receiver_local(AST::Module &module, AST::VarDeclNode &local, AST::ExprNode *expr)
{
    // a local and a static already live, so the seated local borrows them. a call
    // result, and a place rooted in one (`Box()->n`, `Rows()->rows`), has no frame slot:
    // addressing it is TemporaryMember. copy the value instead. AST::place_outlives_statement
    // is the same question ForeachLowering asks before binding `$__src`
    local.init_expr = place_outlives_statement(expr)
        ? receiver_for_member_call(module, expr)
        : expr;
    local.set_type_node(&module.nodes.emplace_back<AST::TypeNode>(
        local.init_expr->result_type()
    ));
}

AST::VarRefNode &AST::local_place(AST::Module &module, AST::VarDeclNode &local)
{
    auto &var = module.nodes.emplace_back<AST::VarNode>(&local, local.token_varname);

    return module.nodes.emplace_back<AST::VarRefNode>(&var);
}

AST::FunctionCallExprNode &AST::make_resolved_member_call(
    AST::Module &module,
    AST::FunctionDeclNode *callee,
    const TokenReference &at,
    AST::ExprNode *place
)
{
    auto &call = module.nodes.emplace_back<AST::FunctionCallExprNode>(
        at,
        std::vector<AST::ExprNode *>{ receiver_for_member_call(module, place) }
    );

    call.decl = callee;
    call.settlement = AST::CallSettlement::t_uncoerced;

    return call;
}

AST::FunctionCallExprNode &AST::make_unresolved_member_call(
    AST::Module &module,
    AST::VarDeclNode &local,
    const std::string &name,
    const TokenReference &at
)
{
    return module.nodes.emplace_back<AST::FunctionCallExprNode>(
        module.make_virtual_token(name, Token::Type::t_identifier, at),
        std::vector<AST::ExprNode *>{
            receiver_for_member_call(module, &local_place(module, local)) }
    );
}
