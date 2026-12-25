#include "AST/ASTFramework.h"
#include "AST/ASTMatchResolution.h"

#include "AST/ASTCFunction.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConstructor.h"
#include "AST/ASTConstness.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTIssue.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTMutation.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTReach.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRegion.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTTypeUnify.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MatchExprNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

namespace AST
{

namespace
{

class UnprovenWriteFinder : public RecursiveVisitor
{
public:
    bool found() const { return _found; }

    void visit_assign(AssignNode &node) override
    {
        _found = true;
        RecursiveVisitor::visit_assign(node);
    }

    void visit_addr_of_expr(AddrOfExprNode &node) override
    {
        _found = true;
        RecursiveVisitor::visit_addr_of_expr(node);
    }

    void visit_move_expr(MoveExprNode &node) override
    {
        _found = true;
        RecursiveVisitor::visit_move_expr(node);
    }

    void visitFunctionCallExpr(FunctionCallExprNode &node) override
    {
        if (!is_print_call(node)) {
            _found = true;
        }

        RecursiveVisitor::visitFunctionCallExpr(node);
    }

    void visit_indirect_call_expr(IndirectCallExprNode &node) override
    {
        _found = true;
        RecursiveVisitor::visit_indirect_call_expr(node);
    }

private:
    bool _found = false;
};

bool arm_has_unproven_write(MatchExprNode::Arm &arm)
{
    UnprovenWriteFinder finder;

    if (arm.scope != nullptr) {
        arm.scope->accept(finder);
    }

    if (arm.value != nullptr) {
        arm.value->accept(finder);
    }

    return finder.found();
}

bool binding_arm_may_write(MatchExprNode &node, ExprNode *place, Collector &collector, const Reach &reach)
{
    VarDeclNode *root = place_root_of(place);

    for (MatchExprNode::Arm &arm : node.arms) {
        if (arm.bindings.empty()) {
            continue;
        }

        if (root == nullptr) {
            // no frame local to ask is_never_written of. a call in the arm might
            // mutate a static; `=> $l` does not, and copying would make a return of
            // that payload dangle
            if (arm_has_unproven_write(arm)) {
                return true;
            }

            continue;
        }

        if (arm.scope != nullptr && !is_never_written(*root, *arm.scope, collector, reach)) {
            return true;
        }

        if (arm.value != nullptr && !is_never_written(*root, *arm.value, collector, reach)) {
            return true;
        }
    }

    return false;
}

// a place whose value cannot be written: `const T&`, or a const value. copying it so a
// binding arm cannot alias a mutation is a no-op that still costs the copy - hydrahon's
// `match ($n)` of a `const Node&` inside a generic, and a local `const&` whose arm only
// *calls* something. the payload bindings already carry the subject's const
bool place_is_const(ExprNode &place)
{
    const ValueType ty = place.result_type();

    if (is_undetermined_type(ty) && !ty.is_pointer()) {
        return false;
    }

    return value_type_of(ty).is_const();
}

// `$__match`'s type when the subject names storage. a computed value is owned by this
// declaration (the caller leaves it alone). a place is borrowed, except a *mutable*
// place a binding arm may write: then a const copy, so `$x` does not alias `$e = ...`
//
// re-asked every round: a generic instance used to inherit a peeled value type from
// the template/`infer_declaration_type` sweep, and `has_type()` then skipped the wrap.
// a const place that `is_never_written` could not prove (unsettled calls, this pass
// runs before settle) used to take the copy arm and stick
bool seat_place_subject(
    MatchExprNode &node,
    VarDeclNode &subject,
    Module &module,
    Collector &collector,
    const Reach &reach
)
{
    ExprNode *init = subject.init_expr;

    if (init == nullptr || !is_place_expression(*init)) {
        return false;
    }

    const bool already_address = init->result_type().is_pointer();
    const bool as_const = place_is_const(*init);
    const bool copy = !as_const && binding_arm_may_write(node, init, collector, reach);

    ValueType seated;

    if (copy) {
        const ValueType derived = already_address
            ? value_type_of(init->result_type())
            : infer_declaration_type(*init, false);

        if (is_undetermined_type(derived)) {
            return false;
        }

        seated = ValueType::make_const(derived);
    } else if (already_address) {
        seated = init->result_type();

        if (is_undetermined_type(value_type_of(seated))) {
            return false;
        }
    } else {
        const ValueType derived = infer_declaration_type(*init, false);

        if (is_undetermined_type(derived)) {
            return false;
        }

        subject.init_expr = receiver_for_member_call(module, init);
        seated = subject.init_expr->result_type();
    }

    if (subject.has_type() && subject.type() == seated) {
        return false;
    }

    auto &type_node = module.nodes.emplace_back<TypeNode>(seated);
    subject.set_type_node(&type_node);
    return true;
}

}

MatchResolution::MatchResolution(Bundle &bundle)
    : FixpointLowering(bundle)
{
}

void MatchResolution::visitFunctionDecl(FunctionDeclNode &node)
{
    if (!function_is_fixpoint_open(node)) {
        return;
    }

    FunctionDeclNode *previous = _enclosing_function;
    _enclosing_function = &node;
    RecursiveVisitor::visitFunctionDecl(node);
    _enclosing_function = previous;
}

void MatchResolution::visit_match(MatchExprNode &node)
{
    // the subject and the arms first: a match may hold another, and the inner one's subject is settled
    // by the same rounds this one's is. resolving outside-in would answer the outer arms' types from
    // an inner match that has not answered yet
    RecursiveVisitor::visit_match(node);

    if (!node.patterns_decided) {
        resolve(node);
    }
}

void MatchResolution::refuse(MatchExprNode &node, const TokenReference &at, std::string why)
{
    _collector.collect_issue<Issue::GenericError>(code_ref_for(at), std::move(why));

    // **decided, so nothing asks again** - and unknown, so a use site of the value asks nothing further
    // either. the node stays in the tree: its arms are read after it, and forgetting the subtree would
    // free declarations those reads still point at
    node.patterns_decided = true;
    node.result = ValueType::make_unknown();
}

void MatchResolution::resolve(MatchExprNode &node)
{
    VarDeclNode *subject = node.subject;

    // **the subject's type is derived here rather than by the monomorphizer's stale-variable sweep**,
    // and that is what lets this pass run ahead of the loop and interpolation lowerings rather than
    // behind them. it has to: `"{$s}"` inside an arm is lowered by AST::InterpolationLowering in the
    // first round that reaches it, with no pending state and no finalize, so a binding that is still
    // untyped when it gets there is a `str::from` overload chosen against nothing.
    //
    // a place is a borrow (`seat_place_subject`); the sweep peels, so it must not win. this pass
    // runs in desugar, before retype. a computed value is inferred here, the same
    // AST::infer_declaration_type the sweep would have used. a guard's binding is the precedent
    // for "not the sweep's to derive"
    if (subject != nullptr && subject->init_expr != nullptr) {
        if (seat_place_subject(node, *subject, *_current_module, _collector, current_reach())) {
            _changed = true;
        } else if (!subject->has_type() || is_undetermined_type(subject->type())) {
            // a computed value is owned by this declaration. a place still pending (bare `T`
            // on a template, an unresolved call) waits; the instance seats it
            const ValueType derived = infer_declaration_type(*subject->init_expr, false);

            if (!is_undetermined_type(derived) && !is_place_expression(*subject->init_expr)) {
                auto &type_node = _current_module->nodes.emplace_back<TypeNode>(derived);
                subject->set_type_node(&type_node);
                _changed = true;
            }
        }
    }

    if (subject == nullptr || !subject->has_type() || is_undetermined_type(subject->type())) {
        // not settled yet. **being out of rounds is the proof that it never will be**, which is the
        // only moment this can be said - a round that reported here would report once per round, and
        // the first round's guess would be the diagnostic
        if (_finalizing) {
            refuse(node, node.token,
                "the value this 'match' is over has no settled type, so which enum its patterns name "
                "cannot be worked out");
        }

        return;
    }

    // **peeled, because the subject is a borrow whenever it named storage.** every question below is about
    // the enum - which cases it has, which one a pattern names, where a payload lives - and none of them is
    // about how this node reached it. exactly one level, through the one rule: AST::value_type_of
    const ValueType peeled_subject = value_type_of(subject->type());
    const ValueType subject_type = ValueType::make_mutable(peeled_subject);

    if (!subject_type.is_enum()) {
        // **peeled for the message too**, and that is not cosmetic: the borrow is this pass's own doing, so
        // naming it would report a type the author did not write. `match ($n)` over an `int32` has to read
        // "'int32' is not an enum" however this node reached the value
        refuse(node, node.token, fmt::format(
            "'match' reads which case an enum is holding, and '{}' is not an enum.",
            peeled_subject.get_type_desciption()
        ));
        return;
    }

    // the *instantiation* rather than the template: TypeRegistry::get_or_create_instantiation carries
    // the case table across, and the payload property types on it are the substituted ones - which is
    // exactly what a binding of `result<int32, string>::ok($v)` has to hold
    const ComplexType *ct = subject_type.get_complex_type();

    // which arms have already claimed a case, so a second claim is a duplicate rather than a silently
    // dead arm. by ordinal, since two spellings of one case are one case
    std::vector<bool> covered(ct->enum_cases().size(), false);
    bool has_else = false;

    for (MatchExprNode::Arm &arm : node.arms) {
        if (arm.is_else()) {
            if (has_else) {
                refuse(node, arm.token, "this 'match' already has an 'else' arm.");
                return;
            }

            has_else = true;
            continue;
        }

        // an owner written in the pattern has to be the subject's own type. it is allowed to be written
        // at all because it reads better and because a reader wants to see which enum they are matching
        // - but it names nothing new, so disagreeing with the subject is a mistake and not a conversion
        if (arm.owner != nullptr && ValueType::make_mutable(arm.owner->type) != subject_type) {
            refuse(node, arm.token, fmt::format(
                "this 'match' is over '{}', so its patterns name that enum's cases - '{}' is a "
                "different type.",
                subject_type.get_type_desciption(), arm.owner->type.get_type_desciption()
            ));
            return;
        }

        const ComplexType::EnumCase *entry = ct->find_enum_case(arm.case_name);

        if (entry == nullptr) {
            refuse(node, arm.token, fmt::format(
                "'{}' has no case named '{}'.",
                subject_type.get_type_desciption(), arm.case_name
            ));
            return;
        }

        if (covered[entry->ordinal]) {
            refuse(node, arm.token, fmt::format(
                "'{}' is already covered by an earlier arm.",
                arm.case_name
            ));
            return;
        }

        covered[entry->ordinal] = true;
        arm.case_ordinal = entry->ordinal;

        // the bindings the parser recorded on the arm, not every leading declaration in
        // the block: a local at the start of `{ }` is a VarDecl too. checked against the
        // case rather than the constructor: a pattern is not a call, and asking the
        // overload set would make "how many names may I write here" depend on a ranking
        const std::vector<VarDeclNode *> &bindings = arm.bindings;

        if (bindings.size() != entry->payload_field_count) {
            refuse(node, arm.token, fmt::format(
                "'{}' carries {} value{}, so this pattern binds {} name{} - {} written.",
                arm.case_name,
                entry->payload_field_count,
                entry->payload_field_count == 1 ? "" : "s",
                entry->payload_field_count,
                entry->payload_field_count == 1 ? "" : "s",
                bindings.size()
            ));
            return;
        }

        for (size_t i = 0; i < bindings.size(); i++) {
            VarDeclNode *binding = bindings[i];

            // the parser seats a `unknown&` placeholder so a member call in the arm knows the
            // receiver is already an address - so "has it been given its real type" is a question
            // about the *pointee*, not about whether a type node is there at all
            if (binding->has_type() && !value_type_of(binding->type()).is_unknown()) {
                continue;  // already seated on an earlier round
            }

            const ComplexType::Property &prop =
                ct->get_property(entry->first_payload_property + i);

            // `V& $v = &$__match->__cN_field`: a borrow, carrying the subject's const. a copy would
            // drop at the arm's brace, one instruction before the arm's value reads it
            ExprNode *member = make_member_place(*_current_module, *subject, prop.name, arm.token);

            binding->init_expr = &_current_module->nodes.emplace_back<AddrOfExprNode>(member);

            auto &type_node = _current_module->nodes.emplace_back<TypeNode>(
                ValueType::make_pointer(
                    member_type_through(peeled_subject, prop.type),
                    false
                )
            );
            binding->set_type_node(&type_node);

            _changed = true;
        }
    }

    // **exhaustiveness, and it is what makes a match worth having.** an enum's case list is closed, so
    // "every case is named" is a question with an answer - and adding a case to an enum then breaking
    // every match over it is the report a reader wants, not a silent fallthrough
    std::vector<std::string> missing;

    for (const ComplexType::EnumCase &entry : ct->enum_cases()) {
        if (!covered[entry.ordinal]) {
            missing.push_back(entry.name);
        }
    }

    // **a framework's enum may grow.** outside the framework, or in a body a program compiles in, the
    // cases named here are this version's, and a program built now runs against later ones. a `#[spi]`
    // enum does not: only programs built from the framework's source reach it, and they rebuild with
    // every version, so their matches stay exhaustive
    const Module *home = module_of(ct);
    const bool may_grow = is_resilient_enum(*ct) && !ct->template_or_self()->is_spi
        && (!home->shares_framework_with(*_current_module)
            || (_current_function != nullptr && body_is_shipped(*_current_function)));

    if (may_grow && !has_else) {
        refuse(node, node.token, fmt::format(
            "this 'match' over '{}' needs an 'else' arm. The enum is a framework's, and a later version of "
            "the framework may add a case this program has never seen.",
            subject_type.get_type_desciption()
        ));
        return;
    }

    if (!has_else && !missing.empty()) {
        std::string list = missing[0];

        for (size_t i = 1; i < missing.size(); i++) {
            list += ", " + missing[i];
        }

        refuse(node, node.token, fmt::format(
            "this 'match' does not cover every case of '{}' - {} left out. Name {}, or add an "
            "'else' arm.",
            subject_type.get_type_desciption(),
            missing.size() == 1 ? "one is" : fmt::format("{} are", missing.size()),
            list
        ));
        return;
    }

    // an `else` over a set that is already covered is dead code, and dead code in a match is usually a
    // case that was renamed. reported rather than dropped, since which of the two the author meant is
    // not this pass's to guess
    if (has_else && missing.empty() && !ct->enum_cases().empty() && !may_grow) {
        refuse(node, node.token, fmt::format(
            "this 'match' already covers every case of '{}', so its 'else' arm can never run.",
            subject_type.get_type_desciption()
        ));
        return;
    }

    // **the arms have to meet at one type**, and a `{ }` arm meets at `void`. one answer for the whole
    // form rather than one per arm: the value a match hands back is a single value, so an arm list that
    // disagreed would be a phi with two types
    // an overloaded `&name` in an arm has no type until a destination binds it. the
    // enclosing function's return type is that destination for `return match { => &add }`.
    // a leading-dot shorthand is the same question, but parse already asked when the match
    // sat at a typed slot or a return - binding every match in the function to the return
    // type would type `echo match { => .color }` as the return, which it is not
    if (_enclosing_function != nullptr) {
        const ValueType wanted = _enclosing_function->get_return_type();

        if (wanted.is_c_function()) {
            for (MatchExprNode::Arm &arm : node.arms) {
                bind_function_ref_to(arm.value, wanted, _collector, current_reach());
            }
        }
    }

    ValueType unified = ValueType::make_unknown();
    bool first = true;

    // **every arm that produces anything produces a place**, which is what makes the whole form one - a
    // match cannot hand back storage for one case and a computed value for another, the phi being of one
    // kind or the other. an arm that leaves says nothing either way, so it does not spoil this
    bool all_places = true;
    bool place_pointee_const = false;
    bool unified_from_block = false;

    for (MatchExprNode::Arm &arm : node.arms) {
        // **an arm that never comes back contributes no type**, and is skipped before the settled-type
        // question below rather than answered by it. `die('...')` is declared `: void` and never
        // returns, so without this arm the honest "this case cannot produce a value" was reported as
        // "this arm's value has no settled type", which is a sentence about an inference that never
        // happened.
        //
        // it is what makes a case whose payload is the wrong type answerable at all. `unwrap() : T&` over
        // a `result<T, E>` has an `error` arm holding an `E` and no `T` anywhere to hand back, so
        // stopping is the only thing that arm can do - and the unification has to let it, or the whole
        // form is refused for the one arm that was never going to produce anything.
        // AST::expression_never_returns is the owner, shared with AST::scope_exit_kind so a `die` written
        // as an arm's value and one written as a statement cannot disagree
        if (arm.value != nullptr && expression_never_returns(*arm.value)) {
            continue;
        }

        // a settled void call is not "no type yet": it produced nothing. asked before
        // is_undetermined_type so finalize does not say that about a call that settled. the
        // sentence is AST::no_value_reason, the same TypeChecker reports from rewrite_value_edge,
        // so the two cannot disagree and Collector dedups the pair
        if (arm.value != nullptr && expression_produces_no_value(*arm.value)) {
            ExprNode *source = produced_value_of(arm.value);
            refuse(
                node,
                location_of_expression(source != nullptr ? source : arm.value),
                no_value_reason(*arm.value)
            );
            return;
        }

        // **and the same for a `{ }` arm control never leaves the bottom of**, which is the shape a reader
        // reaches for first: `E::none => { return -1; }` beside `E::one($v) => $v`. a block arm is
        // otherwise `void` by construction, so without this the two spellings of one intention disagree -
        // the `die` above would be admitted and the `return` beside it refused with "every arm has to be
        // one", against a program that is not mixing the two shapes at all.
        //
        // scope_always_exits rather than scope_always_leaves_function, and the weaker one is right: a
        // `break` arm inside a loop does not rejoin the match either, so it has no value to contribute.
        // an arm that merely *might* leave still falls through on some path and keeps owing a type, which
        // is what makes this the same question codegen asks with block_is_terminated()
        if (arm.value == nullptr && arm.scope != nullptr && scope_always_exits(*arm.scope)) {
            continue;
        }

        // a place inside a value the arm made ends with the arm, so its address is no answer
        if (arm.value == nullptr || !is_place_expression(*arm.value) || place_is_in_a_temporary(arm.value)) {
            all_places = false;
        }

        // **read through one pointer level**, which is the auto-deref AST::PointerAdjuster performs -
        // and it has not run yet, this pass being inside the fixpoint that precedes it. so a binding
        // read answers `int32&` here and `int32` at codegen, and unifying against the unpeeled answer
        // would make `=> $v` and `=> $v * 1000` two different types for no reason a reader could see.
        //
        // AST::value_type_of is that one rule and exactly one level, so this is not compensating for
        // the adjuster - it is asking the same question the adjuster answers, at the only moment this
        // pass can ask it
        // a later shorthand takes the type the earlier arms already met at, so
        // `PixelDump::normal => PixelDump::normal, else => .color` binds the dot
        if (!first) {
            bind_shorthand_to(arm.value, unified);
        }

        const ValueType arm_type = arm.value != nullptr
            ? value_type_of(arm.value->result_type())
            : ValueType::make_void();

        // **the most-const peeled type among the place arms**, kept separately from `unified`.
        // `is_implicitly_convertible` starts by `make_mutable` on both sides, so a later `const int32`
        // converts *into* an earlier `int32` and `unified` stays mutable. wrapping that as `int32&`
        // is a mutable borrow of const storage, and reversing the arms produced `const int32&` -
        // same program, two types. the place form has to take the most const, or a const arm can
        // never produce a mutable `T&`
        if (all_places && arm.value != nullptr && arm_type.is_const()) {
            place_pointee_const = true;
        }

        if (is_undetermined_type(arm_type) && arm.value != nullptr) {
            if (_finalizing) {
                refuse(node, arm.token, "this arm's value has no settled type.");
            }

            return;
        }

        if (first) {
            unified = arm_type;
            unified_from_block = arm.value == nullptr;
            first = false;
            continue;
        }

        if (unified == arm_type) {
            continue;
        }

        // the wider of the two, through the same rule every other destination uses. a `void` beside a
        // value is not a widening in either direction, which is what makes mixing the two shapes the
        // located error it should be rather than a phi of one arm
        //
        // a conversion copies, so the match cannot phi addresses. identity-modulo-const
        // is still a place; the most-const of those arms is `place_pointee_const`
        const bool same_shape =
            ValueType::make_mutable(arm_type) == ValueType::make_mutable(unified);

        if (is_implicitly_convertible(arm_type, unified)) {
            if (!same_shape) {
                all_places = false;
            }

            continue;
        }

        if (is_implicitly_convertible(unified, arm_type)) {
            if (!same_shape) {
                all_places = false;
            }

            unified = arm_type;
            unified_from_block = arm.value == nullptr;
            continue;
        }

        refuse(node, arm.token, fmt::format(
            "the arms of this 'match' have to produce one type - this one is '{}' where an earlier one "
            "is '{}'.{}",
            arm_type.get_type_desciption(),
            unified.get_type_desciption(),
            (arm.value == nullptr || unified_from_block)
                ? " An arm written '{ ... }' produces nothing, so every arm has to be one."
                : ""
        ));

        return;
    }

    // **and if every arm named storage, so does the match** - the unification above ran on the peeled
    // types, so re-wrapping is the whole of it and the arms' agreement was decided by exactly the rule it
    // is decided by everywhere else. writing a second unification over unpeeled types would be a second
    // answer to "do these arms meet", and the one thing it would buy - telling `T&` from `T` per arm - is
    // what `all_places` already says for the form as a whole.
    //
    // **const is not peeled away.** `is_implicitly_convertible` drops it, which is right for a *value*
    // (a copy out of const storage is fine) and wrong for a *place*: wrapping a mutable `unified` as
    // `T&` after a const arm converted into it launders the const. the most-const of the place arms
    // is the pointee, so a const arm can never produce a mutable `T&`.
    //
    // a match with nothing to hand back stays `void`: `first` is still set when every arm left, and there
    // is no storage in that to name. reading this in a value position costs nothing extra - the auto-deref
    // every read of a borrow performs is what turns it back into a value, which is why the shape is
    // transparent to every existing use of a match as an expression
    if (first) {
        unified = ValueType::make_void();
    }

    if (all_places && !first) {
        if (place_pointee_const) {
            unified = ValueType::make_const(unified);
        }

        node.result = ValueType::make_pointer(unified, false);
        node.yields_a_place = true;
    }
    else {
        node.result = unified;
    }

    // an overloaded `&name` in an arm was parsed with no destination. the unified type is that
    // destination, and bind_function_ref_to is the one writer that consults one - the same moment
    // CallResolver asks for a call argument
    if (!node.yields_a_place) {
        for (MatchExprNode::Arm &arm : node.arms) {
            bind_function_ref_to(arm.value, node.result, _collector, current_reach());
        }
    }

    node.patterns_decided = true;
    _changed = true;
}

};
