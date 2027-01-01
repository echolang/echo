#include "AST/ASTFramework.h"
#include "AST/ASTFrameworkAvailability.h"
#include "AST/ASTTypeChecker.h"
#include "AST/ASTLaw.h"

#include "AST/ASTArrayLiteral.h"
#include "AST/ASTCollectionLiteral.h"
#include "AST/ASTUnassignedLocals.h"
#include "AST/ASTConstruction.h"
#include "AST/ASTEnumMap.h"
#include "AST/ASTAtomics.h"
#include "AST/ASTAbi.h"
#include "AST/ASTCFunction.h"
#include "AST/ASTExternInterface.h"
#include "AST/ASTWasm.h"
#include "AST/ASTSimd.h"
#include "AST/ASTCompleteness.h"
#include "AST/ASTVariadic.h"
#include "AST/ASTConstructForward.h"


#include "AST/ASTConstFold.h"
#include "AST/ASTOperatorOwnership.h"
#include "AST/ASTOperatorSemantics.h"

#include "AST/ASTModule.h"
#include "AST/ASTFile.h"
#include "AST/ASTReach.h"
#include "AST/ASTRegion.h"
#include "AST/ASTIssue.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/VarDeclNode.h"
#include "AST/AssignNode.h"
#include "AST/VarRefNode.h"
#include "AST/ExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"

#include "AST/WhileStatementNode.h"
#include "AST/ForStatementNode.h"
#include "AST/ReturnNode.h"
#include "AST/ReleaseNode.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTArgumentFit.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTEmbed.h"
#include "AST/ASTAttrCollect.h"
#include "AST/ASTConformance.h"
#include "AST/ASTConstness.h"
#include "AST/ASTCopy.h"
#include "AST/ASTInstantiation.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTFunctionEmission.h"
#include "AST/ASTNullability.h"
#include "AST/ASTUnwrap.h"
#include "AST/ASTAccess.h"
#include "AST/ASTZeroValue.h"
#include "AST/ASTFileRoot.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/ASTInvariantBorrow.h"
#include "AST/ASTLawModel.h"
#include "AST/LiteralValueNode.h"
#include "AST/TemporaryBindExprNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

namespace AST
{

// **does this destination admit a `null`?** the question and the answer, in one place.
//
// `check_destination_fits` exempts a null value on purpose - null answers to its own rules - and those
// rules then got spelled out again at every arrival site that cared. Three of the five were missing the
// callable case, which reached codegen as a null aggregate, and that either crashed the compiler or
// produced a value that faults when called.
//
// Answers with the reason rather than a bool, so each site can frame it for the destination it is
// a teardown, a copy or another function in the compiler's own `$` namespace: only a call the compiler
// minted reaches one, so no source named it, and its origin is its type's home rather than a declaration
static bool only_the_compiler_calls(const FunctionDeclNode &decl)
{
    return is_copy_function(&decl) || decl.func_name().starts_with('$');
}

static const char *unbound_null_sentence()
{
    return "'null' needs a destination that can be absent - a typed variable, a parameter, or a comparison";
}

static const char *null_rejection_reason(const ValueType &to)
{
    // **one question: does this destination admit absence at all?** a list of the kinds that happen
    // to reject null would mean every kind not on the list quietly accepts it - and a class is the
    // big one. `Foo $x = null;` would compile, so a class handle would be nullable whether its
    // author wanted it or not, and nothing could be relied on to hold an object
    //
    // a weak reference is admitted without carrying the flag: an empty weak is an ordinary value, and
    // `weak<T>` has no non-empty spelling to contrast with the way `ptr<T>` has `T&`
    //
    // asked of AST::destination_admits_null, which is the same call the four binding sites make. this is
    // the reject half of that rule and they are the accept half - spelled apart they drift, and a drift
    // here is either a null AST::CallResolver bound being reported as an error or one it refused reaching
    // codegen with no diagnostic at all
    if (destination_admits_null(to)) {
        return nullptr;
    }

    // a borrow is the type that promises it is never null, so seeding one with null defeats the only
    // guarantee it carries. it keeps its own
    // message because it has its own *other* spelling - `ptr<T>`, not `T&?`
    if (to.is_pointer()) {
        return "declare it as a nullable pointer instead";
    }

    // a callable's *environment* slot is nullable - that is how a non-capturing closure is represented -
    // but its function slot is not. so a `function<...>` still rejects null, and now has somewhere to send
    // the author who wanted one: `function<...>?` is a tagged pair with a real empty value
    if (to.is_callable()) {
        return "a callable has no empty value - write 'function<...>?' if it may be absent";
    }

    // and everything else, which before this could not be written at all. the message names the spelling
    // rather than only refusing, because the destination is almost always one `?` away from being right
    return "add '?' to its type if it may be absent";
}

// the destinations with no conversion to fall back on, so they have to be satisfied exactly. A
// pointer's conversions are directional - `T&` widens to `ptr<T>`, never the reverse - and a struct
// or a class has none at all.
//
// Primitive-to-primitive is deliberately *not* in here. Fitting an int32 literal into a float64 slot
// is TypeLowering::coerce_value's job, which is why this is not simply `!is_implicitly_convertible`.
//
// The struct half is what catches `Foo $x = 42;`. a hint that cannot type a literal is ignored
// in the parser, and coerce_value passes a non-primitive destination straight through
static bool demands_exact_conversion(const ValueType &type)
{
    // a callable joins the list for the same reason a pointer is on it: there is no conversion between
    // two signatures. leaving it off would let a cast be silently accepted between two callables that
    // agree on nothing, and the only thing that catches a wrong `fn` slot afterwards is a crash
    // and a weak, for the third time the same reason: there is no conversion into or out of one, so a cast
    // that claimed otherwise would be reinterpreting a handle whose object may already be gone
    return type.is_pointer() || type.has_complex_type() || type.has_signature()
        || type.is_weak();
}

// names the storage an assignment target denotes, so a const diagnostic can say what the user
// wrote rather than only what its type is. empty for the shapes that have no name of their own
static std::string place_description(const ExprNode &expr)
{
    switch (expr.get_node_type()) {
        case NodeType::n_varref:
        {
            auto &ref = static_cast<const VarRefNode &>(expr);
            return ref.is_var() ? ref.get_var().decl().name_full() : "";
        }

        case NodeType::n_member_access:
            return static_cast<const MemberAccessNode &>(expr).get_member_name().value();

        default:
            return "";
    }
}

// **can this argument reach this parameter?** one rule, AST::argument_fit.
//
// It is also what the overload matcher ranks with and what the implicit borrow is decided by, so a
// call this pass accepts is a call resolution could have chosen, and vice versa. a fourth
// hand-written copy of the same case analysis would disagree with argument_fit about the
// borrow arm, which additionally requires the argument to be a place.
//
// Numeric conversions are inserted as casts by AST::CallResolver, so a t_conversion answer is a legal
// argument here and only t_none is a real error. An undeterminable type answers t_undetermined, which
// is how "no information yet" stays out of this pass's diagnostics.
//
// `expr` is the argument as written, or null when only its type is available. Passing it admits
// t_borrow - the parameter is a borrow, this is a place, so an address would be taken. That is right
// at a call site and wrong for a cast, because a cast is not an address-of, and the two callers
// differ on exactly that
static bool arg_assignable_to(const ValueType &arg, const ExprNode *expr, const ValueType &param)
{
    return argument_fit(arg, expr, param) != ArgumentFit::t_none;
}

// the same rule asked about an implicit cast rather than an argument, named so the intent is not a
// null pointer the reader has to interpret: no expression is offered, so the borrow arm is declined,
// because a cast is not an address-of
static bool implicit_conversion_is_legal(const ValueType &from, const ValueType &to)
{
    return arg_assignable_to(from, nullptr, to);
}

TypeChecker::TypeChecker(Bundle &bundle, Compiler::CompilerOptions options) :
    _bundle(bundle),
    _collector(bundle.collector),
    _models(bundle.collector.core_types, bundle.collector.type_registry),
    _options(options)
{
}

CodeRef TypeChecker::code_ref_for(const TokenReference &token)
{
    return CodeRef{_current_module, token.make_slice()};
}

DeclarationOrigin TypeChecker::current_origin(const TokenReference &at) const
{
    // **a generic instantiation's body is asked from nowhere, deliberately.**
    //
    // a template body is source written in one module and *compiled into* whichever module instantiates it,
    // so "which module is asking" has no single answer - and the answer that looks obvious, the template's
    // own, is the one that breaks the language's own extension points. `map<K, V>` calls `hash::of($key)`
    // and `operator ==`, and for a user's key type those live in the *user's* module: judging that call
    // against `stdlib` refuses a program whose author did nothing wrong and cannot see the reason.
    //
    // an unknown origin reaches everywhere, which is the rule AST::visible_from already states for a site
    // the walk could not place - so this is that rule and not a second one
    if (_current_function != nullptr && _current_function->is_instantiated()) {
        return DeclarationOrigin {};
    }

    // a default is cloned into its caller, and names what its own module may
    if (const DeclarationOrigin origin = written_origin_of(at); origin.is_known()) {
        return origin;
    }

    // otherwise the enclosing declaration's own stamp. off the declaration rather than off the walk, so an
    // ordinary body is judged against the file it was written in whatever reached it
    if (_current_function != nullptr && _current_function->declared_in.is_known()) {
        return _current_function->declared_in;
    }

    // and at file scope there is no declaration to ask - where the walk is exactly right, a file root being
    // reachable only from the file it is
    return DeclarationOrigin { _current_module, _current_file };
}

DeclarationOrigin TypeChecker::written_origin(const TokenReference &at) const
{
    const FunctionDeclNode *fn = _current_function;

    if (fn == nullptr) {
        const DeclarationOrigin origin = written_origin_of(at);
        return origin.is_known() ? origin : DeclarationOrigin { _current_module, _current_file };
    }

    // a closure names what its enclosing ordinary function may name
    while (fn->is_closure && fn->enclosing_function != nullptr) {
        fn = fn->enclosing_function;
    }

    if (fn->is_instantiated()) {
        return DeclarationOrigin {};
    }

    if (const ComplexType *owner = enclosing_type_of(*fn)) {
        if (owner->is_instantiated()) {
            return DeclarationOrigin {};
        }
    }

    // a field's default and a static's initializer are written, in a body that is not
    if (const DeclarationOrigin origin = written_origin_of(at); origin.is_known()) {
        return origin;
    }

    if (fn->is_implicitly_generated) {
        return DeclarationOrigin {};
    }

    return fn->declared_in.is_known()
        ? fn->declared_in
        : DeclarationOrigin { _current_module, _current_file };
}

const ComplexType *TypeChecker::enclosing_type() const
{
    return _current_function != nullptr ? enclosing_type_of(*_current_function) : nullptr;
}

void TypeChecker::run()
{
    check_bundle_declarations();

    for (auto &module_ptr : _bundle.modules) {
        _current_module = module_ptr.get();
        accept_semantic_roots(*module_ptr, *this, _current_file);
        AST::check_unassigned_locals(*module_ptr, _collector);
        AST::check_enum_maps(_collector, *module_ptr);
        AST::check_framework_surface(*module_ptr, _collector);
        const bool linked_from_image = _options.codegen.provided_by_image(module_ptr->name);
        AST::check_framework_shipped_bodies(*module_ptr, _collector, linked_from_image);
        AST::check_framework_availability(*module_ptr, _bundle, _collector, linked_from_image);
    }

    AST::check_attr_collects(_collector, _bundle);
}

void TypeChecker::run_declarations()
{
    _declarations_only = true;

    check_bundle_declarations();

    for (auto &module_ptr : _bundle.modules) {
        _current_module = module_ptr.get();
        accept_semantic_roots(*module_ptr, *this, _current_file);
        AST::check_enum_maps(_collector, *module_ptr);
        AST::check_framework_surface(*module_ptr, _collector);
    }
}

void TypeChecker::check_bundle_declarations()
{
    AST::check_wasm_surface(_collector, _bundle, _options.facts.admits_wasm_surface());

    AST::check_extern_interface_declarations(_collector, _bundle);

    AST::check_extern_conformances(_collector, _bundle);

    AST::check_abi_exports(_collector, _bundle, _options.codegen.exports_abi_tables());

    const Compiler::ReservedExportNames reserved = _options.codegen.reserved_export_names();

    AST::check_exports(
        _collector,
        _bundle,
        reserved.entry,
        reserved.runtime,
        reserved.runtime_prefix,
        reserved.wasm_crt,
        _options.codegen.exports_abi_tables()
    );
}

void TypeChecker::visitFunctionDecl(FunctionDeclNode &node)
{
    // **ahead of the generic early-return below, deliberately** - the same reason check_conformances
    // sits ahead of visit_type_decl's. a template with no body is one of the shapes this reports, and
    // it has no instance for the return to hand the check to: nothing instantiates a body that is not
    // there
    check_has_implementation(node);
    check_variadic_args_position(node);
    check_construct_position(node);

    if (node.name_token.has_value()) {
        if (const FunctionDeclNode *own = operator_taken_over_by(node, _collector.functions, _collector.type_registry)) {
            _collector.collect_issue<Issue::OperatorTakenOver>(
                code_ref_for(*node.name_token),
                node.signature_description(),
                own->signature_description(),
                own->declared_in.module->name,
                is_index_operator(node)
            );
        }

        const ContainerModels &models = _models;

        if (const std::optional<std::string> refusal = invariant_address_result_refusal(node, models)) {
            _collector.collect_issue<Issue::InvariantFieldWrite>(code_ref_for(*node.name_token), *refusal);
        }
    }

    // a premise's type is its expression's, settled by the passes a declarations run skips
    if (!_declarations_only) {
        check_law_statement(node);
    }

    if (node.name_token.has_value()) {
        check_c_function_type(node.get_return_type(), node.name_token.value());
        check_incomplete_use(node.get_return_type(), node.name_token.value());
        check_void_nested(node.get_return_type(), node.name_token.value());
        check_simd_shape(node.get_return_type(), node.name_token.value());
        check_array_length(node.get_return_type(), node.name_token.value());
        if (node.is_extern()) {
            check_simd_crosses_c(node.get_return_type(), node.name_token.value());
        }
        // an interned constructor's name token is the template's, in whoever wrote it.
        // a `map<string, AssetRef>` that slipped through would otherwise blame map.eco
        if (!node.is_implicitly_generated) {
            check_bare_generic_type(node.get_return_type(), node.name_token.value());
        }

        // a generic template returns before the args are walked as VarDecls, so they
        // are asked here. a concrete body walks them through visitVarDecl instead -
        // checking both is two sentences for one parameter. an implicit constructor's
        // parameters are the fields; visitVarDecl on the property already said so
        if (node.is_generic()) {
            for (VarDeclNode *arg : node.args) {
                if (arg != nullptr && arg->has_type()) {
                    check_c_function_type(arg->type(), node.name_token.value());
                    check_incomplete_use(arg->type(), node.name_token.value());
                    check_void_as_value(arg->type(), node.name_token.value());
                    check_simd_shape(arg->type(), node.name_token.value());
                    if (node.is_extern()) {
                        check_simd_crosses_c(arg->type(), node.name_token.value());
                    }
                    // a generic type's constructor is named after the type, so the name
                    // token is `Box` in `struct Box<T>`. `constructor(Box& $other)` already
                    // has its own sentence (write `Box<T>&`); reporting here would point
                    // at the type declaration and duplicate it
                    if (!node.is_constructor()) {
                        check_bare_generic_type(arg->type(), node.name_token.value());
                    }
                }
            }
        }
    }

    // visitType is the unresolved-name check. a generic template returns before the args
    // are walked as VarDecls, so those TypeNodes are reached here; a concrete body walks
    // them through visitVarDecl as well. the return type is never a VarDecl, so it is
    // always this edge — `Nope` on `: Nope` has no instance to inherit the check from
    walk_function_signature_types(node);

    // a generic template's body legitimately mentions its type parameters; it is only
    // meaningful once cloned into a concrete instance, which is checked separately. a dormant
    // body was checked when its object was written, under a key covering its source
    if (!function_needs_typing(node)) {
        return;
    }

    FunctionDeclNode *prev = _current_function;
    _current_function = &node;

    // a body is its own region of source, so it starts outside every `unsafe` block - see the field's
    // comment. without this, a function declared inside one would carry the promise into code that
    // shows no sign of it
    const size_t prev_unsafe = _unsafe_depth;
    _unsafe_depth = 0;

    if (!_declarations_only) {
        check_parameter_defaults(node);
    }

    const bool prev_parameter = _in_parameter;
    _in_parameter = true;
    for (VarDeclNode *arg : node.args) {
        statement_edge(arg);
    }
    _in_parameter = prev_parameter;

    if (!_declarations_only) {
        statement_edge(node.body);
    }

    _unsafe_depth = prev_unsafe;
    _current_function = prev;
}

void TypeChecker::check_parameter_defaults(FunctionDeclNode &node)
{
    for (size_t i = 0; i < node.args.size(); i++) {
        VarDeclNode *arg = node.args[i];

        if (arg == nullptr || arg->init_expr == nullptr || !arg->has_type() || arg->binds_unwrapped) {
            continue;
        }

        if (collection_literal_of(arg->init_expr)) {
            continue;
        }

        check_call_argument(
            arg->init_expr,
            arg->type(),
            node.user_arg_number(i),
            &node,
            std::string(),
            arg->token_varname
        );
    }
}

void TypeChecker::visitScope(ScopeNode &node)
{
    // a declarations run reaches only file roots, and every statement there but a declaration
    // is a line of `main`
    if (_declarations_only) {
        for (size_t i = 0; i < node.children.size(); i++) {
            const NodeType type = node.children[i].type();

            if (type == NodeType::n_func_decl || type == NodeType::n_type_decl) {
                statement_edge(node.children[i].node());
            }
        }

        return;
    }

    _unsafe_depth += node.is_unsafe ? 1 : 0;

    const bool unreached_outside = _is_unreached;

    for (size_t i = 0; i < node.children.size(); i++) {
        const NodeReference child = node.children[i];
        statement_edge(child.node());
        _is_unreached = _is_unreached || (i + 1 < node.children.size() && statement_exit_kind(child) != ExitKind::t_none);
    }

    _is_unreached = unreached_outside;
    _unsafe_depth -= node.is_unsafe ? 1 : 0;
}

// **a private property is reachable from inside its own type and nowhere else.**
//
// the modifier is what turns an invariant from something a library keeps into something the compiler
// knows. `mem::buffer<T>` says exactly one value names its allocation; without this,
// `$b->data:$ = $a->data;` builds a second owner by hand, in ordinary safe code, and the claim every
// aliasing conclusion rests on is a convention.
//
// reported here rather than at the layout, because privacy is about the *site* and the layout has no
// idea where it is being read from
void TypeChecker::check_member_visibility(
    MemberAccessNode &node,
    const ComplexType &complex,
    const ComplexType::Property &property
)
{
    if (property.visibility == Visibility::t_public) {
        return;
    }

    // the *owner* axis: a `private` property. asked of the type, not of the file - a neighbour in
    // the same module still does not get in
    if (property.visibility == Visibility::t_owner) {
        if (can_reach_private_member(enclosing_type(), &complex)) {
            return;
        }

        _collector.collect_issue<Issue::PrivateMember>(
            code_ref_for(node.get_member_name()),
            property.name,
            complex.namespaced_name()
        );
        return;
    }

    // the module axis: `internal` on a member. the type's origin is the member's - a property has
    // no origin of its own, and the layout already carries what the type said
    const ComplexType *declared = complex.template_or_self();

    refuse_invisible_property(
        _collector,
        code_ref_for(node.get_member_name()),
        property.visibility,
        declared->declared_in,
        current_origin(node.get_member_name()),
        fmt::format("{}::{}", declared->namespaced_name(), property.name),
        std::nullopt
    );
}

// **asked of a settled call, on purpose.** an invisible declaration is not filtered out of the overload
// set: it competes like any other candidate and the *chosen* one is then refused by name, so a program can
// never quietly bind a different overload than the one written. what the author reads is the declaration
// they meant and why it is out of reach, not "no such function"
void TypeChecker::check_call_visibility(FunctionCallExprNode &node)
{
    FunctionDeclNode *decl = node.decl;

    if (decl == nullptr || only_the_compiler_calls(*decl)) {
        return;
    }

    // **a constructor call is the one place a type is named without being spelled in type position.**
    // `Hidden(1)` builds a value and mentions no type at all as far as Parser::parse_value_type is
    // concerned, so the three type-name sites never see it - and without this arm the whole modifier is
    // sidesteppable by leaving the declared type off the local
    //
    // asked of the *layout* rather than of a TypeDeclNode, which an instantiation has not got, and through
    // AST::enclosing_type_of, `owner_type` being null on a constructor
    if (decl->is_constructor()) {
        if (const ComplexType *built = enclosing_type_of(*decl)) {
            const ComplexType *declared = built->template_or_self();
            const DeclarationOrigin from = written_origin(node.token_function_name);

            if (!nameable_from(declared->visibility, declared->declared_in, from)) {
                // a constructor's `name_token` *is* its struct's name token - one of the two things
                // FunctionDeclNode keeps a separate `declaration_token` for - so the label lands on the
                // type declaration, which is where the modifier was written
                _collector.collect_issue<Issue::InaccessibleDeclaration>(
                    code_ref_for(node.token_function_name),
                    naming_refusal(
                        declared->visibility,
                        declared->declared_in,
                        from,
                        built->namespaced_name()
                    ),
                    declared->declared_in,
                    decl->name_token
                );

                return;
            }
        }
    }

    check_named_function_visibility(*decl, node.token_function_name);
}

void TypeChecker::check_deprecated_use(const FunctionDeclNode &decl, const TokenReference &at)
{
    if (!decl.deprecated_replacement.has_value()) {
        return;
    }

    _collector.collect_issue<Issue::DeprecatedUse>(
        code_ref_for(at),
        decl.namespaced_func_name(),
        *decl.deprecated_replacement
    );
}

void TypeChecker::check_named_function_visibility(const FunctionDeclNode &decl, const TokenReference &at)
{
    const DeclarationOrigin from = written_origin(at);

    // a member of a type is named as that type's: a program holding the type through what its framework
    // offers names its methods and cases, wherever the type was declared
    const bool member = enclosing_type_of(decl) != nullptr;
    const bool nameable = member
        ? nameable_as_member_from(decl.visibility, decl.declared_in, from)
        : nameable_from(decl.visibility, decl.declared_in, from);

    if (!nameable) {
        _collector.collect_issue<Issue::InaccessibleDeclaration>(
            code_ref_for(at),
            naming_refusal(
                decl.visibility,
                decl.declared_in,
                from,
                decl.is_law() ? law_qualified_name(decl) : decl.signature_description()
            ),
            decl.declared_in,
            std::optional<TokenReference>(decl.declaration_site_token())
        );
        return;
    }

    if (decl.visibility != Visibility::t_owner) {
        return;
    }

    // the *owner* axis: a `private` method or constructor. asked through AST::enclosing_type_of on both
    // sides rather than off `owner_type`, which is null on a constructor - the one shape that has to reach
    // its own type's privates and the reason that function exists at all
    const ComplexType *owner = enclosing_type_of(decl);

    if (can_reach_private_member(enclosing_type(), owner)) {
        return;
    }

    _collector.collect_issue<Issue::PrivateMethod>(
        code_ref_for(at),
        decl.signature_description(),
        owner != nullptr ? owner->namespaced_name() : std::string("<unknown type>")
    );
}

void TypeChecker::check_variadic_argument(FunctionCallExprNode &node)
{
    if (node.decl == nullptr || !has_variadic_tail(*node.decl, _collector.core_types)) {
        return;
    }

    const size_t tail = node.decl->args.size() - 1;

    if (node.arguments.size() != node.decl->args.size() || node.arguments[tail] == nullptr) {
        return;
    }

    ExprNode *written = node.arguments[tail];
    ArrayLiteralExprNode *pack = array_literal_of(written);

    // **the list has to be written at the call site, and this is where that is said.** it is not a
    // restriction for its own sake: a C variadic call places its arguments per the C convention
    // *there*, so their types have to be known there. a collection built at runtime could only be
    // expanded through a `va_list` builder, which is not something this compiler can write portably
    if (pack == nullptr) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_function_name),
            fmt::format(
                "'{}' takes a C variadic tail, which has to be written as a list right here - "
                "'{}(..., [$a, $b])'. A value cannot be handed over instead, because C decides where "
                "each argument goes from its type at the call site.",
                node.decl->func_name(), node.decl->func_name()
            )
        );

        return;
    }

    for (auto *element : pack->elements) {
        if (element == nullptr) {
            continue;
        }

        // asked of what the author wrote, under the promotion cast AST::CallResolver put on it - or
        // the message names `int32` for a `bool` the reader can see
        auto refusal = variadic_argument_refusal(strip_implicit_casts(element)->result_type());

        if (!refusal.has_value()) {
            continue;
        }

        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(location_of_expression(element)),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_c_function_type(const ValueType &type, const TokenReference &at)
{
    // the walk is AST::c_function_type_refusal's - this pass reports, it does not re-derive where
    // an `extern function<...>` can hide
    if (auto refusal = c_function_type_refusal(type, _collector.core_types, _c_clean_types)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_incomplete_use(const ValueType &type, const TokenReference &at)
{
    if (auto refusal = incomplete_use_refusal(type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_layout_cycle(const ValueType &type, const TokenReference &at)
{
    if (auto refusal = layout_cycle_refusal(type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_has_a_value(const ValueType &type, const TokenReference &at)
{
    if (auto refusal = no_value_refusal(type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_void_as_value(const ValueType &type, const TokenReference &at)
{
    if (auto refusal = void_as_value_refusal(type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_bare_generic_type(const ValueType &type, const TokenReference &at)
{
    if (auto refusal = bare_generic_type_refusal(type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_unresolved_type_name(const TypeNode *node)
{
    if (node == nullptr) {
        return;
    }

    if (auto refusal = unresolved_type_name_refusal(*node)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(refusal->at),
            std::move(refusal->sentence)
        );
    }
}

void TypeChecker::check_instantiation_constraints(const TypeNode &node)
{
    if (!node.type.has_complex_type() || !node.type_token.has_value()) {
        return;
    }

    const ComplexType *ct = node.type.get_complex_type();

    if (ct == nullptr || !ct->is_instantiated() || ct->template_ref == nullptr) {
        return;
    }

    const ComplexType *tmpl = ct->template_ref;

    if (tmpl->type_parameters.empty()) {
        return;
    }

    const ConstraintJudgement judged = first_constraint_violation(
        tmpl->type_parameters,
        ct->instantiation_args,
        _collector.type_registry
    );

    if (!judged.violation.has_value()) {
        return;
    }

    const size_t i = *judged.violation;
    const TypeParamDecl *param = tmpl->type_parameters[i];
    const std::string display = tmpl->name.value_or(node.type_token->value());

    _collector.collect_issue<Issue::UnsatisfiedTypeConstraint>(
        code_ref_for(node.type_token.value()),
        unsatisfied_constraint_sentence(
            param->name,
            display,
            param->constraint_spelling,
            param->constraint,
            ct->instantiation_args[i]
        )
    );
}

void TypeChecker::check_simd_shape(const ValueType &type, const TokenReference &at)
{
    const SimdShape shape = simd_shape_refusal(type);

    if (shape.kind != SimdShapeKind::t_refused) {
        return;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(at),
        shape.sentence
    );
}

void TypeChecker::check_array_length(const ValueType &type, const TokenReference &at)
{
    // the library's own mention one where a program made it, which is where it is said
    if (_current_module != nullptr && _current_module->compiler_supplied) {
        return;
    }

    if (const std::optional<ValueType> found = oversized_array_in(type, _measured_types)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            fmt::format(
                "'{}' counts half the address space or more, and nothing in a program can.",
                found->get_type_desciption()
            )
        );
    }
}

void TypeChecker::check_simd_crosses_c(const ValueType &type, const TokenReference &at)
{
    if (auto refusal = simd_crosses_c_refusal(type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_void_type_args(FunctionCallExprNode &node)
{
    if (node.decl == nullptr) {
        return;
    }

    for (const ValueType &arg : node.decl->instantiation_args) {
        check_void_as_value(arg, node.token_function_name);
        check_bare_generic_type(arg, node.token_function_name);
        check_simd_shape(arg, node.token_function_name);
    }
}

void TypeChecker::check_void_nested(const ValueType &type, const TokenReference &at)
{
    if (auto refusal = nested_void_as_value_refusal(type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            std::move(refusal.value())
        );
    }
}

void TypeChecker::check_variadic_args_position(FunctionDeclNode &node)
{
    // **one sweep over every declaration, rather than a check wherever a type gets bound.** a
    // `variadic_args` can be written as a return type, a parameter that is not the last, a parameter
    // of an ordinary Echo function - and each of those is a different parser. asking here means the
    // four sentences are written together and cannot drift
    auto refusal = variadic_args_refusal(node, _collector.core_types);

    if (!refusal.has_value() || !node.name_token.has_value()) {
        return;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(node.name_token.value()),
        std::move(refusal.value())
    );
}

void TypeChecker::check_construct_position(FunctionDeclNode &node)
{
    auto refusal = construct_refusal(node);

    if (!refusal.has_value() || !node.name_token.has_value()) {
        return;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(node.name_token.value()),
        std::move(refusal.value())
    );
}

void TypeChecker::check_has_implementation(FunctionDeclNode &node)
{
    if (node.body != nullptr || !declaration_owes_a_body(&node)) {
        return;
    }

    // an anonymous declaration has no token to report against, and a closure that reached here with
    // no body is a compiler bug rather than a source omission - ExprCodegen says so already
    if (node.is_anonymous()) {
        return;
    }

    // a constructor or a destructor is not this check's to report: the struct parser reports one at
    // the tail of its body pass, where it knows which members that walk actually reached. Two
    // diagnostics for one declaration reads worse than the narrower owner does
    if (node.is_constructor() || node.is_destructor() || node.is_init()) {
        return;
    }

    // an instance of a bodyless template inherits the omission rather than committing it - the clone
    // has nothing to copy, and the template it came from is reported above. one per call site
    // otherwise, all of them pointing at the one declaration nobody wrote a body for
    if (node.is_instantiated()) {
        return;
    }

    _collector.collect_issue<Issue::BodylessFunction>(
        code_ref_for(node.declaration_site_token()),
        fmt::format("'{}' was declared but never given a body - write one, or say where its "
                    "implementation comes from with an 'extern' block.",
            node.signature_description())
    );
}

void TypeChecker::visitReturn(ReturnNode &node)
{
    const ValueType declared = _current_function != nullptr
        ? _current_function->get_return_type()
        : entry_return_type();

    // a `: void` function is the case a bare return is for. a constructor's was
    // rewritten to `return $this` at parse, a file-scope one to `return 0`. a
    // synthesized return has no token. an expression that was already refused is
    // dropped before this pass, and the return then looks bare - that program
    // already has its diagnostic
    if (node.expr == nullptr && node.token_return.has_value()
        && _current_function != nullptr
        && !_current_function->is_constructor()
        && !_collector.has_critical_issues()) {
        if (!is_undetermined_type(declared) && !declared.is_void()) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_return.value()),
                fmt::format(
                    "'{}' returns a '{}', so name the value - a bare 'return;' hands back nothing.",
                    _current_function->func_name(),
                    declared.get_type_desciption()
                )
            );
        }
    }

    if (node.expr != nullptr && node.token_return.has_value()) {
        check_destination_fits(
            Destination::t_return,
            declared,
            *node.expr,
            node.token_return.value()
        );

        if (is_written_null(node.expr)) {
            if (const char *reason = null_rejection_reason(declared)) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.token_return.value()),
                    fmt::format("cannot return null as '{}' - {}", declared.get_type_desciption(), reason)
                );
            }
        }

        // returning the address of callee-frame storage is always wrong.
        // AST::names_callee_frame_storage owns the walk; file scope is int32 so this
        // arm does not run there
        if (declared.is_pointer() && node.expr->result_type().is_pointer()
            && _current_function != nullptr) {
            if (VarDeclNode *root = names_callee_frame_storage(node.expr, _current_function)) {
                // a minted root is a value the author never named - a `match` subject computed
                // in this frame - so the sentence cannot quote it
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.token_return.value()),
                    root->token_varname.is_minted()
                        ? std::string("cannot return a borrow into a value computed inside this call - its "
                                      "storage ends with the call. Return a copy, or match over storage the "
                                      "caller owns")
                        : fmt::format("cannot return the address of local '{}' - its storage ends with the call", root->name_full())
                );
            }
        }
    }

    // a void function's `return nothing();` is a void statement, not a consumed value.
    // the call produces no value, so rewrite_value_edge would refuse it
    //
    // omitted `: T` plants unknown; dest-typed or written `: void` plants a TypeNode. braced
    // void is nullptr. the planted node is the fact, not the `=>` token
    const bool valued_closure_return = _current_function != nullptr
        && _current_function->is_closure
        && node.expr != nullptr
        && node.token_return.has_value()
        && !expression_produces_no_value(*node.expr)
        && !is_undetermined_type(node.expr->result_type());

    if (valued_closure_return && declared.is_unknown()) {
        const std::string got = ValueType::make_mutable(node.expr->result_type()).get_type_desciption();
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_return.value()),
            fmt::format(
                "this shorthand returns a '{}', so name the type - write ': {} =>' or put it "
                "at a 'function<{}(...)>' destination",
                got, got, got
            )
        );
    }
    else if (valued_closure_return && declared.is_void()
        && _current_function->return_type != nullptr) {
        const std::string got = ValueType::make_mutable(node.expr->result_type()).get_type_desciption();
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_return.value()),
            fmt::format(
                "this shorthand returns a '{}', and its destination is 'function<void(...)>' - "
                "write ': {} =>'",
                got, got
            )
        );
    }

    if (declared.is_void() && node.expr != nullptr) {
        node.expr->accept(*this);
        statement_edges(node.unwind);
        return;
    }

    RecursiveVisitor::visitReturn(node);
}

void TypeChecker::check_law_statement(FunctionDeclNode &node)
{
    if (!node.is_law_or_proof() || !node.name_token.has_value()) {
        return;
    }

    if (const std::optional<std::string> refusal = axiom_refusal(node)) {
        _collector.collect_issue<Issue::InvalidAxiom>(
            code_ref_for(law_name_token(node)),
            law_display_name(node),
            *refusal
        );
    }

    if (!node.is_law()) {
        return;
    }

    const LawStatement statement = law_statement_of(node);

    const auto check = [&](ExprNode *part, const char *name) {
        if (part == nullptr) {
            return;
        }

        const ValueType type = part->result_type();

        if (is_undetermined_type(type) || type.is_boolean_type()) {
            return;
        }

        const TokenReference *at = source_token_of(*part);

        _collector.collect_issue<Issue::LawClaimNotBool>(
            code_ref_for(at != nullptr ? *at : law_name_token(node)),
            name,
            type.get_type_desciption()
        );
    };

    for (ExprNode *premise : statement.premises) {
        check(premise, "premise");
    }

    check(statement.claim, "claim");

    if (!law_is_invariant(node) || node.is_generic()) {
        return;
    }

    const ContainerModels &models = _models;

    if (const std::optional<InvariantBorrow> borrow = invariant_borrow(node, models)) {
        const TokenReference *at = source_token_of(*borrow->at);

        _collector.collect_issue<Issue::InvariantOverBorrow>(
            code_ref_for(at != nullptr ? *at : law_name_token(node)),
            law_display_name(node),
            borrow->field,
            borrow->type
        );
    }
}

void TypeChecker::check_law_builtin_position(FunctionCallExprNode &node)
{
    if (const std::optional<std::string> refusal = law_same_refusal(node, _current_function)) {
        _collector.collect_issue<Issue::LawSameOutsideALaw>(
            code_ref_for(node.token_function_name),
            *refusal
        );
    }

    if (const std::optional<std::string> refusal = law_defined_refusal(node, _current_function)) {
        _collector.collect_issue<Issue::LawDefinedOutsideALaw>(
            code_ref_for(node.token_function_name),
            *refusal
        );
    }

    const bool leads_a_loop = _loop_steps.contains(&node);

    if (const std::optional<std::string> refusal = law_decreases_refusal(node, _current_function, leads_a_loop)) {
        _collector.collect_issue<Issue::LawDecreasesOutsideAProof>(
            code_ref_for(node.token_function_name),
            *refusal
        );
    }

    if (const std::optional<std::string> refusal = law_invariant_refusal(node, leads_a_loop)) {
        _collector.collect_issue<Issue::LawInvariantOutsideALoop>(
            code_ref_for(node.token_function_name),
            *refusal
        );
    }
}

void TypeChecker::check_bool_condition(ExprNode *condition, const char *kind, const TokenReference &at)
{
    if (condition == nullptr) {
        return;
    }

    if (is_written_null(condition)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(at),
            "'null' needs a destination that can be absent - a typed variable, a parameter, or a comparison"
        );
        return;
    }

    const ValueType type = condition->result_type();

    if (is_undetermined_type(type) || type.is_boolean_type()) {
        return;
    }

    // a T? and a ptr<T> are the two that used to reach CreateCondBr and fail the
    // verifier. the advice is the spelling that actually tests presence; an integer
    // is the comparison the language requires instead of truthiness
    const char *advice = type.is_simd()
        ? "a vector comparison is a mask, so write simd::any or simd::all rather than branching on the vector"
        : (type.is_nullable() || type.is_pointer())
            ? "unwrap it with guard, or compare it against null, rather than branching on the value itself"
            : "compare it against something rather than branching on the value itself";

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(at),
        fmt::format(
            "{} condition has to be a 'bool', and this one is a '{}'. {}.",
            kind, type.get_type_desciption(), advice
        )
    );
}

void TypeChecker::visitIfStatement(IfStatementNode &node)
{
    if (node.condition != nullptr) {
        const TokenReference &at = node.token_if.has_value()
            ? node.token_if.value()
            : location_of_expression(node.condition);
        check_bool_condition(node.condition, "an 'if'", at);
    }

    RecursiveVisitor::visitIfStatement(node);
}

void TypeChecker::note_loop_steps(const ScopeNode &body)
{
    for (const FunctionCallExprNode *step : leading_loop_steps(body)) {
        _loop_steps.insert(step);
    }
}

void TypeChecker::visitWhileStatement(WhileStatementNode &node)
{
    if (node.condition != nullptr) {
        const TokenReference &at = node.token_while.has_value()
            ? node.token_while.value()
            : location_of_expression(node.condition);
        check_bool_condition(node.condition, "a 'while'", at);
    }

    // a `while` a `foreach` became has no keyword, and its body is not the one the author wrote
    if (node.token_while.has_value() && node.loop_scope != nullptr) {
        note_loop_steps(*node.loop_scope);
    }

    RecursiveVisitor::visitWhileStatement(node);
}

void TypeChecker::visit_for_statement(ForStatementNode &node)
{
    if (node.condition != nullptr) {
        check_bool_condition(node.condition, "a 'for'", node.token_for);
    }

    if (node.loop_scope != nullptr) {
        note_loop_steps(*node.loop_scope);
    }

    RecursiveVisitor::visit_for_statement(node);
}

void TypeChecker::visit_type_decl(TypeDeclNode &node)
{
    // **ahead of the generic early-return below, deliberately.** a conformance is checked on the
    // *template*: `struct Bag<E> : contract::iterable<E>`'s requirements mention the very `E` that Bag's own
    // methods mention, and both sides are the same TypeParamDecl *, so the exact comparison works
    // without any instantiation - and the check is then done once rather than per instance. checking it
    // behind the return would mean a generic implementor was never checked at all, since an
    // instantiation has no TypeDeclNode for this visitor to reach
    check_conformances(node);

    // construction is names, not types: which fields `init` assigns, which a constructor still
    // owes. a generic template is checked here rather than per instance, the same reason
    // check_conformances sits ahead of the return. a reused module's constructors were checked
    // when its object was written, and their bodies may be dormant
    if (_current_module != nullptr && !_declarations_only && !_current_module->object_reused) {
        AST::check_construction(node, _collector, *_current_module);
    }

    // a layout cycle is a fact about the type's fields. uses inherit this one diagnostic
    for (VarDeclNode *prop : node.properties()) {
        if (prop != nullptr && prop->has_type()) {
            check_layout_cycle(prop->type(), prop->token_varname);
        }
    }

    check_has_a_value(node.value_type(), node.declaration_site_token());

    // a generic struct template's property types legitimately mention its type parameters (the T
    // in `struct Box<T> { T $value; }`); it is only meaningful once instantiated with concrete
    // types. concrete/non-generic struct declarations are still checked. written names on those
    // properties still run through visitType — `struct Box<T> { Nope $x; }` has no instance
    if (node.is_generic()) {
        walk_type_decl_property_types(node);
        return;
    }

    // slots and `$__image` are minted; check_extern_interface_declarations
    // already asked c_function_signature_refusal of the requirements
    if (node.complex_type().is_extern_interface_kind()) {
        return;
    }

    const bool prev_props = _in_type_properties;
    _in_type_properties = true;
    RecursiveVisitor::visit_type_decl(node);
    _in_type_properties = prev_props;
}

void TypeChecker::visitType(TypeNode &node)
{
    check_unresolved_type_name(&node);
    check_instantiation_constraints(node);
    RecursiveVisitor::visitType(node);
}

void TypeChecker::check_conformances(TypeDeclNode &node)
{
    for (const ValueType &interface : node.complex_type().conformances()) {
        check_answers_interface(node, interface, node.declaration_site_token(), "'{}' says it conforms to '{}'");
    }

    // nothing reads the bodies an axiom speaks of, so an operation it promises has to be there
    if (node.law_model.has_value()) {
        check_answers_interface(node, node.law_model->interface, node.law_model->token, "This axiom reads '{}' as '{}'");
    }

    check_default_ambiguity(node);
}

void TypeChecker::check_answers_interface(
    TypeDeclNode &node,
    const ValueType &interface,
    const TokenReference &at,
    const char *claim
)
{
    const AST::ComplexType &ct = node.complex_type();
    const auto worded = [&] {
        return fmt::format(fmt::runtime(claim), node.type_name(), interface.get_type_desciption());
    };

    // **the binding is reported first, and that ordering matters.** a failed solve leaves the
    // associated type unsubstituted, so first_unmet_requirement's wanted_signature would render
    // `iterate() : Iter` - naming a type the implementor's author never wrote and cannot act on,
    // which is exactly what that signature was made substituted to avoid
    const AST::ConformanceBinding binding =
        AST::conformance_bindings(&ct, interface, _collector.type_registry);

    if (binding.failure != AST::ConformanceBinding::Failure::t_none) {
        std::string detail;

        if (binding.failure == AST::ConformanceBinding::Failure::t_ambiguous) {
            detail = fmt::format(
                "two of its members disagree about what '{}' is - one says '{}', another '{}'",
                binding.associated->name,
                binding.first.get_type_desciption(),
                binding.second.get_type_desciption()
            );
        }
        else {
            detail = fmt::format(
                "'{}' would be '{}', which does not satisfy '{}'",
                binding.associated->name,
                binding.first.get_type_desciption(),
                binding.constraint_spelling
            );
        }

        _collector.collect_issue<Issue::UnmetInterfaceRequirement>(
            code_ref_for(at),
            fmt::format("{}, but {}.", worded(), detail)
        );

        return;
    }

    auto unmet = AST::first_unmet_requirement(
        &ct,
        interface,
        _collector.type_registry,
        &_collector.functions
    );

    if (!unmet.has_value()) {
        return;
    }

    // located on the *implementor's* name, not on the requirement: the type is what has to change,
    // and the interface may well be in another file the author does not own
    //
    // an operator is worded apart from a method because it is not a member of anything: what is
    // missing is a *file scope* declaration over this type, not something the type failed to declare
    std::string detail;

    if (unmet->requirement->is_operator()) {
        detail = fmt::format(
            "no '{}' over '{}' is declared at file scope",
            unmet->requirement->func_name(), node.type_name()
        );
    }
    else if (unmet->found_signature.empty()) {
        detail = fmt::format("it declares no '{}'", unmet->requirement->func_name());
    }
    else {
        detail = fmt::format("the closest it declares is '{}'", unmet->found_signature);
    }

    _collector.collect_issue<Issue::UnmetInterfaceRequirement>(
        code_ref_for(at),
        fmt::format(
            "{} but does not satisfy '{}' - {}.",
            worded(),
            unmet->wanted_signature,
            detail
        )
    );
}

void TypeChecker::check_default_ambiguity(TypeDeclNode &node)
{
    const AST::ComplexType &ct = node.complex_type();
    std::unordered_set<std::string> asked;

    // the same split find_receiver_functions makes: no declared member, and defaults from more than one
    // interface
    for (const ValueType &conformance : ct.conformances()) {
        if (!conformance.is_interface()) {
            continue;
        }

        for (const FunctionDeclNode *requirement : AST::interface_requirements(conformance.get_complex_type())) {
            const std::string name = requirement->func_name();

            if (requirement->default_decl == nullptr || !asked.insert(name).second
                || !AST::find_member_functions(&ct, name).empty()) {
                continue;
            }

            const std::vector<FunctionDeclNode *> defaults = AST::conformance_defaults(&ct, name);
            const ComplexType *first = defaults.front()->owner_type;
            const auto other = std::ranges::find_if(defaults, [first](const FunctionDeclNode *offered) {
                return offered->owner_type != first;
            });

            if (other == defaults.end()) {
                continue;
            }

            _collector.collect_issue<Issue::AmbiguousDefault>(
                code_ref_for(node.declaration_site_token()),
                fmt::format(
                    "'{}' gets a default '{}' from both '{}' and '{}'. Declare '{}' on '{}' to say which one "
                    "it means.",
                    node.type_name(),
                    name,
                    first->name.value_or("?"),
                    (*other)->owner_type->name.value_or("?"),
                    name,
                    node.type_name()
                )
            );
        }
    }
}

// a match whose arms are all places answers their address with no `&` written around it
void TypeChecker::visit_match(MatchExprNode &node)
{
    if (node.yields_a_place && node.result.is_pointer() && !node.result.pointee().is_const() && _read_lends.count(&node) == 0) {
        check_invariant_write(&node, node.token, _context_callee);
    }

    RecursiveVisitor::visit_match(node);
}

void TypeChecker::visitMemberAccess(MemberAccessNode &node)
{
    // the access itself is what is read or written
    if (ExprNode *base = node.base_expr(); base != nullptr) {
        note_read_lend(base);
    }

    // the node answers this itself. a second copy of the switch in
    // MemberAccessNode::result_type() would drift exactly as such pairs do: neither knew
    // an index base, so a typo'd member behind `$items:$[0]->` would go unreported
    ValueType base_type = node.base_target_type();

    // does the name denote a property of the **tagged optional itself** - `__has` or `__value` - rather
    // than one the reader hoped was reachable through the absence? read by the nullable arm below.
    //
    // a *flag* nullable is deliberately not this: a `Node?` is one address, and the properties reached
    // through it are the payload's own, so `$maybe->tag` must still be refused
    bool names_own_property = false;

    // an incomplete type has a ComplexType - it is a name - and no properties. looking them up
    // would report UnknownMember and then the is_opaque arm below would report again. the lookup
    // is has_property_layout's question; is_opaque is the wording
    if (base_type.has_complex_type() && !base_type.is_opaque()) {
        ComplexType *complex = base_type.get_complex_type();
        if (complex != nullptr) {
            // one lookup for both questions - whether the name denotes a property at all, and
            // whether the one it denotes is reachable from here
            const std::string member = node.get_member_name().value();
            const ComplexType::Property *property = complex->find_property(member);

            if (property != nullptr) {
                names_own_property = base_type.is_wrapped_optional();
                check_member_visibility(node, *complex, *property);
            }
            // **an unknown member of a tagged optional is not an unknown member.** the two it has are the
            // compiler's own, so anything else the author named is a member of the *payload* - and what
            // they need to hear is that the value may not be there, which the nullable arm below says.
            // reporting both would name the member as the mistake when the absence is
            else if (!base_type.is_wrapped_optional()) {
                report_unknown_member(
                    _collector,
                    code_ref_for(node.get_member_name()),
                    member,
                    complex->name.value_or("<anonymous>"),
                    place_root_of(&node)
                );
            }
        }
    }

    // one chain, so a base earns exactly one message. weak first: the object has the member, what is
    // missing is the upgrade. is_undetermined_type passes through
    if (base_type.is_weak()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.get_member_name()),
            fmt::format(
                "'{}' cannot be read through - it does not keep its object alive, so the object may "
                "already be gone. upgrade it first with 'strong(...)', or reach through it with '?->'",
                base_type.get_type_desciption()
            )
        );
    }
    // `->` through a `T?` (not a `ptr<T>`: that auto-derefs). a property of the optional itself
    // (`__has`, `__value`) is a field of the layout, not a reach through it
    else if (base_type.is_nullable() && !base_type.is_pointer() && !names_own_property) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.get_member_name()),
            fmt::format(
                "'{}' may not be there, so '->' cannot reach through it - use '?->' to skip when it is "
                "absent, '??' to supply a replacement, or 'guard' to bind it once and read it plainly",
                base_type.get_type_desciption()
            )
        );
    }
    else if (base_type.is_opaque()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.get_member_name()),
            fmt::format(
                "'{}' is an incomplete type, so it has no members - a C handle is named only as "
                "'ptr<{}>'",
                base_type.get_type_desciption(), base_type.get_type_desciption()
            )
        );
    }
    else if (!is_undetermined_type(base_type) && !base_type.has_property_layout()
        && !base_type.is_interface()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.get_member_name()),
            fmt::format(
                "'{}' has no members - only a struct or a class has properties to reach with '->'",
                base_type.get_type_desciption()
            )
        );
    }

    // **a base with no storage is not this pass's question**. a member is reached from an
    // address, and a value nobody stored has none. both halves have an answer, and both live
    // where the answer is rather than where the shape is visible:
    //
    //  - a *borrow*-returning call already **is** the address, so it is simply lowered (A13a, the arm in
    //    LValueCodegen::gen_place)
    //  - a *value*-returning call is given storage by AST::OwnershipPass, which is the only pass that can
    //    both create the temporary and say who destroys it (A13b) - and the three positions that cannot
    //    be made safe, an address, a borrow and a write, are refused *there*, each naming what would
    //    have gone wrong. keeping a vaguer copy here reported every one of them twice
    RecursiveVisitor::visitMemberAccess(node);
}

void TypeChecker::visit_instanceof_expr(InstanceOfExprNode &node)
{
    const ValueType operand_type = node.operand->result_type();

    // "structs do not have any runtime meta data ... you can also not perform any runtime reflection
    // checks on them" (CONCEPT.md). the question is not merely false for a struct, it is unanswerable:
    // there is no block and no identity word, so the value never carried an answer. a *class* operand
    // against a struct type is a different matter and folds to false, which is why only the left side
    // is checked here
    // an **interface** operand carries one too: it holds a class handle, and that block's typeinfo word is
    // the same answer a class-typed operand's is. so an erased value can be asked both which interface it
    // answers and which concrete class is inside it - the downcast test. a struct is still the refusal,
    // and still for CONCEPT.md's reason
    if (!operand_type.is_class() && !operand_type.is_interface()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_instanceof),
            fmt::format(
                "'instanceof' needs a class or an interface on the left - a '{}' carries no runtime type "
                "to check",
                operand_type.get_type_desciption()
            )
        );
    }

    // a declared type of any kind. a class is the exact-identity question, an interface the conformance
    // one, and a struct folds to false - has_complex_type() is already the predicate for "a declared
    // type", so admitting interfaces needed nothing but this wording. a name that never resolved is
    // visitType's Unknown type; saying it is not a struct would bury that
    if ((node.queried == nullptr
            || !unresolved_type_name_refusal(*node.queried).has_value())
        && !node.queried_type.has_complex_type()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_instanceof),
            fmt::format(
                "'instanceof' needs a struct, a class or an interface on the right, not '{}'",
                node.queried_type.get_type_desciption()
            )
        );
    }

    RecursiveVisitor::visit_instanceof_expr(node);
}

void TypeChecker::visit_strong_expr(StrongExprNode &node)
{
    const ValueType raw = node.operand->result_type();
    const ValueType operand_type = value_result_type(*node.operand, raw);

    // reported here rather than in the parser for the reason every type question in this compiler is: at
    // parse time the operand may be a bare type parameter, an unsettled call, or an element access whose
    // contract a later monomorphizer round attaches. by the time this pass runs every type is answered
    //
    // is_undetermined_type still passes through, because a call that never resolved has an
    // UnknownFunction already and does not need a second diagnostic on top of it
    if (!operand_type.is_weak() && !is_undetermined_type(raw) && !is_undetermined_type(operand_type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token),
            fmt::format(
                "'strong' needs a weak reference, not '{}' - there is nothing to upgrade, and a value "
                "that owns its object is already as strong as it gets",
                raw.get_type_desciption()
            )
        );
    }

    RecursiveVisitor::visit_strong_expr(node);
}

// **the three nullability forms, asked a second time.** both halves of what makes them sound were
// decided in the parser and nowhere else, and inside a template the operand is a bare `T` that
// AST::is_certainly_present correctly answers "later" for - so a form over a `T` that substituted to a
// non-nullable was never checked at all, and a guard that could never fail compiled silently (B27).
//
// the parser keeps its check: it fires for non-generic code, where the diagnostic is best located and
// where waiting for this pass would be a worse message. what is shared is the *wording*, through
// AST::certainly_present_refusal - two askers per form is exactly how three strings become six
void TypeChecker::check_optional_operand(
    OptionalForm form,
    const ExprNode *operand,
    const TokenReference &at
)
{
    if (operand == nullptr) {
        return;
    }

    // is_undetermined_type passes through inside the refusal itself, for the reason it does everywhere
    // else in this file: a call that never resolved already has its own issue. the form tests the
    // value a read yields, so a `T?&` binding is the optional
    const std::string refusal = certainly_present_refusal(form, value_result_type(*operand));

    if (!refusal.empty()) {
        _collector.collect_issue<Issue::GenericError>(code_ref_for(at), refusal);
    }
}

void TypeChecker::visit_guard(GuardNode &node)
{
    // the tested value - `tested()`, the one reader. do not re-derive the decl-vs-subject ternary.
    //
    // **on the `T?` form only, and `presence_test` is what says which form this is.** with one set the
    // type answered the presence question itself, and AST::GuardLowering has written the protocol's
    // `deref(unwrap())` onto the binding when there is one - which answers V and is emphatically not
    // nullable, so asking here would refuse a correct program for being certainly present. the
    // statement form on the T? path still has no presence_test, so it is checked here too
    if (node.presence_test == nullptr) {
        ExprNode *tested = node.tested();
        const ValueType subject = tested != nullptr
            ? tested->result_type()
            : ValueType::make_unknown();

        // the T? form, including a `T` that substituted to a nullable. a settled non-nullable
        // with no presence_test is a protocol subject lowering already refused - do not add the
        // nullable sentence on top
        if (tested == nullptr || subject.is_nullable() || is_undetermined_type(subject)) {
            check_optional_operand(OptionalForm::t_guard, tested, node.token);
        }

        // the parser asked this too, and could not answer it of a payload that still named a parameter
        if (node.decl != nullptr && node.decl->has_type() && subject.is_nullable() && !is_undetermined_type(node.decl->type())) {
            const ValueType payload = unwrapped_type_of(subject);
            const ValueType written = ValueType::make_mutable(node.decl->type());
            const std::string mismatch = guard_payload_refusal(written, payload, subject);

            // a wider number holds it, which a payload read this late was always let have
            const bool widens = payload.is_primitive() && written.is_primitive() && common_numeric_type(payload, written) == written;

            if (!mismatch.empty() && !widens) {
                _collector.collect_issue<Issue::GenericError>(code_ref_for(node.decl->token_varname), mismatch);
            }
        }
    }

    RecursiveVisitor::visit_guard(node);
}

void TypeChecker::visit_null_coalesce(NullCoalesceExprNode &node)
{
    if (is_written_null(node.lhs)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token),
            unbound_null_sentence()
        );
    }

    check_optional_operand(OptionalForm::t_null_coalesce, node.lhs, node.token);

    if (node.lhs != nullptr && node.rhs != nullptr && !expression_never_returns(*node.rhs)) {
        // the join, not the left's payload: `$a ?? $b` over two `string?`s is still
        // absent, and NullCoalesceExprNode::result_type already says so. requiring the
        // unwrapped left made a chain of two optionals a conversion of `string?` to
        // `string`
        check_destination_fits(Destination::t_declaration, node.result_type(), *node.rhs, node.token);
    }

    RecursiveVisitor::visit_null_coalesce(node);
}

void TypeChecker::visit_optional_chain(OptionalChainExprNode &node)
{
    check_optional_operand(OptionalForm::t_optional_chain, node.base, node.token);
    _chains[node.chain_base] = node.base;

    // the continuation is the original expression, the same standing TemporaryBind's body has.
    // `$a?->save();` is a void *statement*; if this chain is a value, rewrite_value_edge already
    // asked about the chain (expression_produces_no_value peels it). a leftover `[unknown]` marker
    // is codegen's ICE: this pass never throws
    value_edge(node.base);
    if (node.continuation != nullptr) {
        node.continuation->accept(*this);
    }

    statement_edges(node.ended_if_absent);
}

// an `&` of something that still has no storage. OwnershipPass reseats every legitimate temporary
// borrow first, so reaching here with a non-place means argument_fit ranked t_borrow_temporary and
// the ownership pass declined. skip when the compile already failed: a refusal leaves the `&` as written
void TypeChecker::visit_addr_of_expr(AddrOfExprNode &node)
{
    note_read_lend(node.operand);

    // **the same predicate AST::OwnershipPass mints slots from, not a second spelling of it.** a guard
    // rail that re-derives the rule it polices stops policing it the moment either copy grows an arm,
    // which is precisely the divergence this arm exists to catch
    //
    // a default is given its slots in each copy of it, never where it is declared. and what nothing reaches
    // is given none
    if (!_is_unreached && borrow_operand_needs_storage(*node.operand) && !_in_parameter && !_in_type_properties && !_collector.has_critical_issues()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(location_of_expression(node.operand)),
            fmt::format(
                "'{}' has no storage to take the address of, and nothing gave it any. This is a compiler "
                "bug - AST::argument_fit and AST::OwnershipPass disagree about this operand",
                node.operand->result_type().get_type_desciption()
            )
        );
    }

    // **every implicit promotion arrives here**, which is why there are two call sites and not six.
    // the explicit `T&($p:$)` is a cast; `&$p:$[0]`, the borrow a call argument gets, a receiver's
    // auto-borrow and a `return &...` are all this node, minted by the parser or by CallResolver
    //
    // `mem::init` and `mem::take` are exempt, and it is not a convenience: they are the two seams that
    // deliberately name storage nothing is accounting for, and a promotion promises the storage holds
    // a valid `T` - which for the slot `mem::init` is about to fill is *false at the moment it would
    // be made*. AST::is_unaccounted_storage is the same boundary said from the other side
    //
    // asked of AST::builtin_owns_raw_storage and not of `is_builtin()`: `dprint`, `mem::ref_count` and
    // `mem::weak_count` are builtins taking an ordinary `T&`, and exempting those let `dprint($p:$[0])`
    // mint a trusted borrow out of a raw address with nothing asked of the author
    const bool callee_owns_raw_storage = _context_callee != nullptr
        && _context_callee->is_builtin()
        && builtin_owns_raw_storage(builtin_kind_for(_context_callee->builtin.value()));

    if (!callee_owns_raw_storage) {
        // **the call's token when there is one.** a *synthesized* borrow - a receiver's auto-borrow,
        // the one CallResolver wraps an argument in - has no token of its own, and its operand's
        // varref carries the *declaration's*, so a diagnostic pointed there lands on a line that has
        // nothing to do with the promotion. `$p->bump()` reported at `ptr<Counter> $p = &$c;`
        const TokenReference &at =
            _context_token != nullptr ? *_context_token : location_of_expression(node.operand);

        check_unsafe_promotion(node.result_type(), node.operand, at);
    }

    // a borrow that may be written through is a write to whatever it lends
    if (const ValueType lent = node.result_type(); lent.is_pointer() && !lent.pointee().is_const() && _read_lends.count(&node) == 0) {
        // a container's field is written, if at all, by that container's own operations, which keep its promises
        const FunctionDeclNode *lent_to = !lent.is_nullable() ? _context_callee : nullptr;

        check_invariant_write(node.operand, _context_token != nullptr ? *_context_token : location_of_expression(node.operand), lent_to);
    }

    RecursiveVisitor::visit_addr_of_expr(node);
}

namespace
{
    struct UnsafeScopeFinder : RecursiveVisitor
    {
        bool found = false;

        void visitScope(ScopeNode &node) override
        {
            found = found || node.is_unsafe;
            RecursiveVisitor::visitScope(node);
        }
    };
}

// a generic body may set a pointee's `const` aside inside `unsafe`, promising its storage keeps every
// promise a `T` makes: at a `T` that is itself `const`, that promise is a write to storage declared const
void TypeChecker::check_const_type_argument(FunctionCallExprNode &node)
{
    const FunctionDeclNode *tmpl = node.decl->template_ref;

    if (tmpl == nullptr || in_unsafe() || node.decl->instantiation_args.size() != tmpl->type_parameters.size()) {
        return;
    }

    // a template with no body writes through its borrow in code the compiler emits: a builtin that writes,
    // or anything it cannot read
    const bool bodyless = tmpl->body == nullptr;

    if (bodyless && tmpl->is_builtin() && !builtin_writes_through(builtin_kind_for(tmpl->builtin.value()))) {
        return;
    }

    for (const VarDeclNode *param : tmpl->args) {
        if (param == nullptr || !param->has_type() || !param->type().is_pointer()) {
            continue;
        }

        const ValueType pointee = param->type().pointee();

        if (pointee.is_const() || !pointee.is_type_param()) {
            continue;
        }

        const auto at = std::find(tmpl->type_parameters.begin(), tmpl->type_parameters.end(), pointee.get_type_param());

        if (at == tmpl->type_parameters.end()) {
            continue;
        }

        const ValueType &bound = node.decl->instantiation_args[static_cast<size_t>(at - tmpl->type_parameters.begin())];

        if (!bound.is_const()) {
            continue;
        }

        UnsafeScopeFinder finder;

        if (!bodyless) {
            tmpl->body->accept(finder);
        }

        if (bodyless || finder.found) {
            _collector.collect_issue<Issue::UnsafePointerCast>(
                code_ref_for(node.token_function_name),
                ValueType::make_pointer(bound, true).get_type_desciption(),
                ValueType::make_pointer(ValueType::make_mutable(bound), true).get_type_desciption(),
                const_pointee_dropped()
            );
        }

        return;
    }
}

namespace
{
    // does a value of this type make a promise about its own storage: an invariant, or a container's length
    bool storage_keeps_a_promise(const ValueType &type, const ContainerModels &models, size_t depth)
    {
        if (depth > 16 || !type.is_struct() || type.get_complex_type() == nullptr) {
            return false;
        }

        const ComplexType *complex = type.get_complex_type();

        if (!type_invariants(*complex).empty() || models.model_of(complex) != ContainerModel::t_none) {
            return true;
        }

        for (size_t i = 0; i < complex->property_count(); i++) {
            if (storage_keeps_a_promise(complex->get_property_type(i), models, depth + 1)) {
                return true;
            }
        }

        return false;
    }
}

// C writes whatever it likes through a pointer it is handed: a value that keeps a promise about its
// storage is lent there only inside `unsafe`, as a cast that lets the program write it would be
void TypeChecker::check_extern_pointer_argument(FunctionCallExprNode &node)
{
    if (!node.decl->is_extern() || in_unsafe()) {
        return;
    }

    const ContainerModels &models = _models;

    for (size_t i = 0; i < node.arguments.size() && i < node.decl->args.size(); i++) {
        const VarDeclNode *param = node.decl->args[i];

        if (param == nullptr || !param->has_type() || !param->type().is_pointer() || param->type().pointee().is_const()) {
            continue;
        }

        ExprNode *argument = strip_implicit_casts(node.arguments[i]);

        // a written cast to another pointer is the address it was made from
        while (argument != nullptr && argument->get_node_type() == NodeType::n_type_cast) {
            ExprNode *made_from = static_cast<TypeCastNode &>(*argument).expr;

            if (made_from == nullptr || !argument->result_type().is_pointer() || !made_from->result_type().is_pointer()) {
                break;
            }

            argument = strip_implicit_casts(made_from);
        }

        if (argument == nullptr) {
            continue;
        }

        // an address held in a local, or cast to the pointer the function takes: what it points at
        if (argument->get_node_type() != NodeType::n_expr_addrof) {
            const ValueType lent = argument->result_type();

            if (lent.is_pointer() && storage_keeps_a_promise(AST::value_type_of(lent), models, 0)) {
                _collector.collect_issue<Issue::UnsafeExternWrite>(
                    code_ref_for(node.token_function_name),
                    AST::value_type_of(lent).get_type_desciption()
                );
            }

            continue;
        }

        // the whole object the address is taken inside, since C may write past the part named
        ExprNode *root = static_cast<AddrOfExprNode *>(argument)->operand;
        ValueType held = AST::value_type_of(root->result_type());

        while (root != nullptr) {
            root = strip_implicit_casts(root);
            held = AST::value_type_of(root->result_type());

            if (root->get_node_type() == NodeType::n_member_access) {
                root = static_cast<MemberAccessNode &>(*root).base_expr();
                continue;
            }

            if (root->get_node_type() == NodeType::n_expr_deref) {
                root = static_cast<DerefExprNode *>(root)->operand;
                continue;
            }

            if (storage_keeps_a_promise(held, models, 0)) {
                _collector.collect_issue<Issue::UnsafeExternWrite>(code_ref_for(node.token_function_name), held.get_type_desciption());
            }

            break;
        }
    }
}

void TypeChecker::check_unsafe_call(const FunctionDeclNode &decl, const TokenReference &at, bool is_reference)
{
    const FunctionDeclNode *written = decl.template_or_self();

    if (!written->is_unsafe || in_unsafe()) {
        return;
    }

    const ComplexType *owner = written->owner_type;

    _collector.collect_issue<Issue::UnsafeCall>(
        code_ref_for(at),
        owner != nullptr
            ? owner->template_or_self()->namespaced_name() + "::" + written->func_name()
            : written->namespaced_func_name(),
        is_reference
    );
}

// a `plain` parameter admits a struct whose invariant any bytes may break, which only a checked run knows of
void TypeChecker::check_plain_arguments(FunctionCallExprNode &node)
{
    const FunctionDeclNode *written = node.decl->template_or_self();

    if (written == node.decl || in_unsafe()) {
        return;
    }

    const auto names_plain = [](const std::vector<ValueType> &atoms) {
        return std::ranges::any_of(atoms, [](const ValueType &atom) { return atom.is_plain_kind_constraint(); });
    };

    const std::vector<ValueType> &bound = node.decl->instantiation_args;

    for (size_t i = 0; i < bound.size() && i < written->type_parameters.size(); i++) {
        const bool asked = names_plain(written->type_parameters[i]->constraint)
            || std::ranges::any_of(written->where_clauses, [&](const FunctionDeclNode::WhereClause &clause) {
                return clause.index == i && names_plain(clause.atoms);
            });

        const FunctionDeclNode *law = asked ? invariant_any_bytes_break(bound[i]) : nullptr;

        if (law != nullptr && written_outside_the_standard_library(node)) {
            _collector.collect_issue<Issue::InvariantOfAnyBytes>(
                code_ref_for(node.token_function_name),
                written->has_receiver() ? written->func_name() : written->namespaced_func_name(),
                bound[i].get_type_desciption(),
                law_display_name(*law)
            );

            return;
        }
    }
}

namespace
{
    // no address and no length: the empty container, with nothing in it to take on trust
    bool builds_nothing(const FunctionCallExprNode &node)
    {
        return !node.arguments.empty() && std::ranges::all_of(node.arguments, [](ExprNode *argument) {
            const ExprNode *written = strip_implicit_casts(argument);

            if (written != nullptr && written->get_node_type() == NodeType::n_null) {
                return true;
            }

            const ConstFoldResult value = const_fold(argument);
            return value.is_folded() && value.type.is_integer_type() && value.bits == 0;
        });
    }
}

// the field-wise constructor of a modelled container takes a length and an address on trust, which is a
// write of both: what `check_container_field_write` refuses one field at a time
void TypeChecker::check_container_construction(FunctionCallExprNode &node)
{
    const FunctionDeclNode *decl = node.decl;

    if (!decl->is_implicitly_generated || !decl->is_constructor() || in_unsafe() || !written_outside_the_standard_library(node)) {
        return;
    }

    const ValueType built = decl->get_return_type();

    if (!built.is_struct() || AST::is_copy_constructor(decl, built)) {
        return;
    }

    const ContainerModels &models = _models;

    if (models.model_of(built.get_complex_type()) != ContainerModel::t_none && !builds_nothing(node)) {
        _collector.collect_issue<Issue::ContainerBuiltFromFields>(code_ref_for(node.token_function_name), built.get_type_desciption());
    }
}

void TypeChecker::check_invariant_write(ExprNode *place, const TokenReference &at, const FunctionDeclNode *lent_to)
{
    // a whole variable is a field of nothing, and most of what is lent
    if (const ExprNode *whole = strip_implicit_casts(place); whole != nullptr && whole->get_node_type() == NodeType::n_varref) {
        return;
    }

    note_written_elements(place);

    if (const std::optional<std::string> refusal = invariant_write_refusal(place, _current_function, _chains)) {
        _collector.collect_issue<Issue::InvariantFieldWrite>(code_ref_for(at), *refusal);
    }

    check_container_field_write(place, at, lent_to);
}

// a container's length is a promise its operations keep, about storage nobody else accounts for: a slice
// stretched past its array reads and writes past it, and a law reads every container below half the
// address space. the standard library's own code, and the compiler's, keep it
bool TypeChecker::written_outside_the_standard_library(const Node &node) const
{
    if (const DeclarationOrigin origin = written_origin_of(node); origin.is_known()) {
        return !origin.module->compiler_supplied;
    }

    const FunctionDeclNode *fn = _current_function;

    while (fn != nullptr && fn->is_closure && fn->enclosing_function != nullptr) {
        fn = fn->enclosing_function;
    }

    while (fn != nullptr && fn->template_ref != nullptr) {
        fn = fn->template_ref;
    }

    // what the compiler wrote keeps the promises it was written for
    if (fn != nullptr && fn->is_implicitly_generated) {
        return false;
    }

    const Module *module = fn != nullptr && fn->declared_in.module != nullptr ? fn->declared_in.module : _current_module;

    return module != nullptr && !module->compiler_supplied;
}

void TypeChecker::check_container_field_write(ExprNode *place, const TokenReference &at, const FunctionDeclNode *lent_to)
{
    if (in_unsafe() || !written_outside_the_standard_library(*place)) {
        return;
    }

    const ContainerModels &models = _models;

    std::vector<ExprNode *> pending{ place };

    while (!pending.empty()) {
        ExprNode *at_place = pending.back();
        pending.pop_back();

        if (at_place->get_node_type() == NodeType::n_member_access) {
            auto &member = static_cast<MemberAccessNode &>(*at_place);
            const ValueType owner = member.base_target_type();

            if (owner.is_struct() && models.model_of(owner.get_complex_type()) != ContainerModel::t_none) {
                // lent to a builtin that only reads it, or to one of the container's own operations, which keep its promises
                if (lent_to != nullptr && lent_to->is_builtin() && !builtin_writes_through(builtin_kind_for(lent_to->builtin.value()))) {
                    return;
                }

                const ComplexType *own = lent_to != nullptr && lent_to->declared_in.module != nullptr
                    && lent_to->declared_in.module->compiler_supplied && !lent_to->is_builtin()
                    ? models.modelled_owner(*lent_to)
                    : nullptr;

                if (own != nullptr && own->template_or_self() == owner.get_complex_type()->template_or_self()) {
                    return;
                }

                _collector.collect_issue<Issue::ContainerFieldWrite>(
                    code_ref_for(at),
                    member.get_member_name().value(),
                    owner.get_type_desciption()
                );
                return;
            }
        }

        const auto outer = place_opened_on(*at_place, _chains).value_or(std::vector<ExprNode *>{});
        pending.insert(pending.end(), outer.begin(), outer.end());
    }
}

// `ref_count<T>(T& $handle)` infers T from anything, so overload resolution admits `ref_count($aStruct)`
// and nothing below it says no. reported here for the reason check_abort_message's rule is: the only
// other reader is ExprCodegen, which throws an *internal compiler error* with no source location, and
// that is not the user's mistake to read
//
// `weak_count` has the same signature and the same hole, so it is checked here rather than beside itself:
// the two read two words of one header and there is one thing wrong you can do to either
void TypeChecker::check_ref_count_argument(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()) {
        return;
    }

    const BuiltinKind kind = builtin_kind_for(node.decl->builtin.value());

    if (kind != BuiltinKind::t_ref_count && kind != BuiltinKind::t_weak_count) {
        return;
    }

    const char *name = kind == BuiltinKind::t_weak_count ? "weak_count" : "ref_count";

    if (node.arguments.empty() || node.arguments[0] == nullptr) {
        return;
    }

    // the parameter is `T&`, so the argument arrives as the address of the slot holding the handle -
    // one load short of the handle itself, which is what codegen reads through. that indirection is the
    // point: taking the handle by value would retain it and answer one too high every time
    const ValueType argument_type = node.arguments[0]->result_type();
    const ValueType handle_type = value_type_of(argument_type);

    // an argument still generic is not this pass's to judge - the monomorphizer reports an
    // uninstantiated call itself, and a bare type parameter here means nothing was decided yet
    if (is_undetermined_type(handle_type) || handle_type.is_type_param()) {
        return;
    }

    if (!handle_type.is_class()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_function_name),
            fmt::format("'{}' needs a class handle, not '{}' - only a class carries a "
                "reference count",
                name, handle_type.get_type_desciption())
        );
    }
}

// `dprint<T>(T& $value)` renders whatever it is handed, so there is exactly one thing wrong you can do to
// it - and it is reachable. `argument_fit` treats void as t_undetermined, which is *neutral* rather than a
// mismatch, so `dprint(some_void_call())` resolves with T = void and reaches codegen, where the failure is
// an internal compiler error with no source location. that is check_ref_count_argument's reason, verbatim
//
// nothing else is refused. a still-generic T returns early exactly as its neighbour above does, because
// the monomorphizer already reports an uninstantiated call and a second diagnostic on top of it is noise;
// and every other type has a rendering, which is the whole point of the builtin
void TypeChecker::check_unsafe_builtin(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin() || _unsafe_depth > 0) {
        return;
    }

    const BuiltinKind kind = builtin_kind_for(node.decl->builtin.value());

    if (kind == BuiltinKind::t_assume) {
        _collector.collect_issue<Issue::AssumeRequiresUnsafe>(
            code_ref_for(node.token_function_name),
            "'assume' recovers a class handle from erasure, which is a promise the type system cannot "
            "check"
        );
        return;
    }

    if (kind == BuiltinKind::t_abi_bind_unchecked) {
        _collector.collect_issue<Issue::BindUncheckedRequiresUnsafe>(
            code_ref_for(node.token_function_name),
            "'bind_unchecked' seats function pointers from a library image, which is a promise the "
            "type system cannot check"
        );
    }
}

void TypeChecker::check_abi_slot_symbol(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()
        || builtin_kind_for(node.decl->builtin.value()) != BuiltinKind::t_abi_slot_symbol) {
        return;
    }

    if (node.arguments.size() != 1 || node.arguments[0] == nullptr) {
        return;
    }

    if (node.decl->instantiation_args.size() != 1) {
        return;
    }

    const ComplexType *ct = node.decl->instantiation_args[0].get_complex_type();

    if (ct == nullptr || !ct->is_extern_interface_kind()) {
        return;
    }

    const ConstFoldResult index = const_fold(node.arguments[0]);

    if (!index.is_folded()) {
        return;
    }

    const uint64_t n = extern_interface_requirements(*ct).size();

    if (index.bits >= n) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_function_name),
            fmt::format(
                "'abi::slot_symbol' index {} is out of range for '{}' ({} slot{})",
                index.bits,
                ct->namespaced_name(),
                n,
                n == 1 ? "" : "s"
            )
        );
    }
}

ExprNode *TypeChecker::rewrite_value_edge(ExprNode *expr)
{
    // a cloned parameter default was already checked at the declaration, at the callee's
    // origin. walking it here would judge `internal` names at the caller's module
    if (expr != nullptr && expr->from_parameter_default) {
        return expr;
    }

    ExprNode *walked = RecursiveVisitor::rewrite_value_edge(expr);
    check_value_is_produced(walked);
    return walked;
}

void TypeChecker::visit_temporary_bind(TemporaryBindExprNode &node)
{
    for (auto *temp : node.temporaries) {
        statement_edge(temp);
    }

    statement_edges(node.statements);

    // the body is the original expression. if this bind is a statement, the body is a statement
    // (`get()->write($t);`); if this bind is a value, rewrite_value_edge already asked about the
    // bind (expression_produces_no_value peels it). descending with accept keeps nested value
    // edges checked without treating the body node itself as a consumed value
    if (node.body != nullptr) {
        node.body->accept(*this);
    }

    statement_edges(node.teardown);
}

void TypeChecker::check_value_is_produced(ExprNode *expr)
{
    if (expr == nullptr || expr == _asked_defined || !expression_produces_no_value(*expr)) {
        return;
    }

    ExprNode *source = produced_value_of(expr);
    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(location_of_expression(source != nullptr ? source : expr)),
        no_value_reason(*expr)
    );
}

// `mem::take` / `mem::init` only over is_unaccounted_storage. taking from a local double-frees;
// initializing one leaks what was already there
void TypeChecker::check_raw_storage_argument(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()) {
        return;
    }

    const BuiltinKind kind = builtin_kind_for(node.decl->builtin.value());

    if (!builtin_owns_raw_storage(kind)) {
        return;
    }

    if (node.arguments.empty() || node.arguments[0] == nullptr) {
        return;
    }

    // the parameter is `T&`, so AST::CallResolver wrapped the place in the `&` this looks through - one
    // level out from the value itself, exactly as ref_count's and dprint's arguments are
    if (AST::is_unaccounted_address(*node.arguments[0])) {
        return;
    }

    // a still-generic body is not this pass's to judge: the monomorphizer reports an uninstantiated call
    // itself, and an unsettled operand here means nothing was decided yet. the same early out
    // check_ref_count_argument takes, for the same reason
    const ValueType place = value_type_of(node.arguments[0]->result_type());

    if (is_undetermined_type(place) || place.is_type_param()) {
        return;
    }

    // a slot a function handed back as a borrow is still counted by whatever it borrowed from.
    // the sentence differs from the one below because the remedy does: the owner's own removal, not `mv`
    const ExprNode *written = strip_implicit_casts(node.arguments[0]);

    if (written != nullptr && written->get_node_type() == NodeType::n_expr_call) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_function_name),
            fmt::format(
                "'{}' cannot reach a slot a function handed back as a borrow: whatever it borrowed from still "
                "owns that value and will tear it down, so {} it here would {}. Use the owner's own method - "
                "'pop', 'remove', 'mem::buffer::take' or 'mem::buffer::put'.",
                kind == BuiltinKind::t_take ? "mem::take" : "mem::init",
                kind == BuiltinKind::t_take ? "emptying" : "filling",
                kind == BuiltinKind::t_take ? "destroy it twice" : "leak what is there"
            )
        );

        return;
    }

    if (kind == BuiltinKind::t_take) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_function_name),
            "'mem::take' can only empty storage reached through a pointer, such as an element of a buffer "
            "you allocated. This source is a variable, a borrow of one, a property or a temporary, and the "
            "scope or the value holding it already owes it a teardown - so taking it here would destroy it "
            "twice. Write 'mv' to hand a variable over."
        );

        return;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(node.token_function_name),
        "'mem::init' can only fill storage reached through a pointer, such as an element of a buffer you "
        "allocated. This destination is a variable, a borrow of one, a property or a temporary, and "
        "something already owes whatever it holds a teardown - so initializing it here would leak that "
        "value. Write an ordinary '=', which ends the old value before storing the new one."
    );
}

// `mem::atomic::` is a word RMW and nothing else. reported here for check_ref_count_argument's
// reason: ExprCodegen would throw a location-less ICE the moment LLVM refused an atomic on a
// struct. AST::atomic_operand_refusal owns the sentence; this is the one ask
void TypeChecker::check_atomic_operand(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()) {
        return;
    }

    const BuiltinKind kind = builtin_kind_for(node.decl->builtin.value());

    if (!is_atomic_builtin(kind) || kind == BuiltinKind::t_atomic_fence) {
        return;
    }

    if (node.decl->instantiation_args.size() != 1) {
        return;
    }

    const ValueType &subject = node.decl->instantiation_args[0];

    if (is_undetermined_type(subject) || subject.is_type_param()) {
        return;
    }

    const auto refusal = atomic_operand_refusal(subject, kind);

    if (!refusal.has_value()) {
        return;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(node.token_function_name),
        *refusal
    );
}

void TypeChecker::check_simd_operand(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()) {
        return;
    }

    const BuiltinKind kind = builtin_kind_for(node.decl->builtin.value());

    if (!is_simd_builtin(kind)) {
        return;
    }

    const auto refusal = simd_operand_refusal(kind, node.decl->instantiation_args);

    if (!refusal.has_value()) {
        return;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(node.token_function_name),
        *refusal
    );
}

void TypeChecker::check_layout_query(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()) {
        return;
    }

    const BuiltinKind kind = builtin_kind_for(node.decl->builtin.value());

    // size_of / align_of fold against the type argument. typed `mem::alloc<T>` is an Echo
    // generic whose body calls size_of, so the size_of call is what this reports once T is bound.
    // t_pending waits; t_incomplete is never. "the target is not in yet" is
    // AST::builtin_foldability's t_needs_layout, not this enum
    if (kind != BuiltinKind::t_size_of && kind != BuiltinKind::t_align_of) {
        return;
    }

    if (node.decl->instantiation_args.size() != 1) {
        return;
    }

    const ValueType &subject = node.decl->instantiation_args[0];

    if (type_completeness(subject) != TypeCompleteness::t_incomplete) {
        return;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(node.token_function_name),
        fmt::format(
            "'{}' cannot be answered for incomplete type '{}' - an incomplete type has no size",
            node.decl->builtin.value(), subject.get_type_desciption()
        )
    );
}

// **the only builtin that can be unavailable**, and the only reason this pass reads the compiler options
// at all. `mem::live_allocations()` reads a counter the allocation seam maintains, and the seam only
// maintains one when --track-allocations asked it to - so without the flag the load would answer 0.
//
// which is the one wrong answer that cannot be told apart from the right one: a person adds
// `assert(mem::live_allocations() == 0)` to prove a program is balanced, and gets a passing assertion that
// proves nothing. A refusal here is not pedantry, it is the difference between a leak check and a
// decoration
//
// here rather than in ExprCodegen, where the builtin is lowered, because codegen's only failure is
// InternalCompilerException: it names the enclosing function and no line. This pass has the call's own
// token, so the message can point at the call and name the flag that fixes it
void TypeChecker::check_allocation_tracking(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()
        || builtin_kind_for(node.decl->builtin.value()) != BuiltinKind::t_live_allocations) {
        return;
    }

    if (_options.tracking_allocations()) {
        return;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(node.token_function_name),
        "'live_allocations' has nothing to read without allocation tracking - compile with "
        "'--track-allocations' (or '--explain memory', which implies it)"
    );
}

void TypeChecker::check_abort_message(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()) {
        return;
    }

    // which argument the message is, and whether it must be a literal, come from AST:: - shared
    // with the ExprCodegen site that folds it. spelled here as well, the two could check one
    // argument and fold another, and a message that is not a literal folds to *nothing* rather
    // than to an error
    const BuiltinKind kind = builtin_kind_for(node.decl->builtin.value());

    if (!builtin_message_must_be_literal(kind)) {
        return;
    }

    const auto index = builtin_message_index(kind);

    if (!index.has_value() || node.arguments.size() <= *index) {
        return;
    }

    ExprNode *message = node.arguments[*index];

    // an argument whose *type* is already wrong has been reported - directly by the per-argument
    // walk above, or by visitTypeCast when the resolver wrapped it to make it fit. saying it is
    // also not a literal is two diagnostics for one mistake, and the shape is the less useful one.
    //
    // asked of the expression the user *wrote*, through the same strip is_written_null uses: a
    // legal cast around a perfectly good literal must not read as "not a literal"
    const ExprNode *written = strip_implicit_casts(message);
    if (written == nullptr) {
        return;
    }

    if (*index < node.decl->args.size() && node.decl->args[*index]->has_type()
        && !arg_assignable_to(written->result_type(), message, node.decl->args[*index]->type())) {
        return;
    }

    // the message is folded into a constant at the call site, together with the source location -
    // that is what makes these builtins rather than library functions, and it is why the text has
    // to be readable at compile time
    if (!literal_string_value(message).has_value()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_function_name),
            fmt::format("the message of '{}' must be a string literal - it is folded into the "
                "binary along with the source location, so it has to be known at compile time",
                node.decl->func_name())
        );
    }
}

void TypeChecker::check_framework_available(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin() || builtin_kind_for(node.decl->builtin.value()) != BuiltinKind::t_framework_available
        || node.arguments.size() != 2) {
        return;
    }

    static constexpr const char *k_what[] = { "framework", "version" };

    for (size_t i = 0; i < 2; ++i) {
        ExprNode *argument = node.arguments[i];
        const ExprNode *written = strip_implicit_casts(argument);

        // a wrong type is the argument walk's diagnostic
        if (written == nullptr
            || (i < node.decl->args.size() && node.decl->args[i]->has_type()
                && !arg_assignable_to(written->result_type(), argument, node.decl->args[i]->type()))) {
            return;
        }

        if (!literal_string_value(argument).has_value()) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(location_of_expression(argument)),
                fmt::format(
                    "the {} 'available' asks about must be a string literal: which image cell it reads, and "
                    "what an enclosing 'if' guarantees, are decided at compile time",
                    k_what[i]
                )
            );
            return;
        }
    }

    const auto asked = framework_availability_asked(node);

    if (!asked.has_value()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(location_of_expression(node.arguments[1])),
            fmt::format(
                "'{}' is not a framework version: write '1', '0.4' or '1.2.3'",
                literal_string_value(node.arguments[1]).value_or("")
            )
        );
        return;
    }

    const bool known = std::any_of(_bundle.modules.begin(), _bundle.modules.end(), [&](const auto &module) {
        return module->framework == asked->first;
    });

    if (!known) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(location_of_expression(node.arguments[0])),
            fmt::format(
                "'{}' is no framework this program compiles in or links, so there is no version to ask "
                "about: name the module declaring the framework target",
                asked->first
            )
        );
    }
}

void TypeChecker::check_embed_argument(FunctionCallExprNode &node)
{
    if (!node.decl->is_builtin()) {
        return;
    }

    const BuiltinKind kind = builtin_kind_for(node.decl->builtin.value());

    if (!is_embed_builtin(kind)) {
        return;
    }

    const EmbedPlan plan = embed_plan_for(node, &_collector);

    if (plan.status == EmbedStatus::t_pending) {
        return;
    }

    if (plan.status == EmbedStatus::t_refused) {
        const TokenReference &at = (node.arguments.empty() || node.arguments[0] == nullptr)
            ? node.token_function_name
            : location_of_expression(node.arguments[0]);

        _collector.collect_issue<Issue::CannotEmbed>(code_ref_for(at), plan.refusal);
        return;
    }

    if (plan.resource != nullptr && _current_module != nullptr) {
        _current_module->note_embedded_path(plan.resource->resolved);
    }
}

void TypeChecker::check_attr_of_call(FunctionCallExprNode &node)
{
    AttrPlan *plan = attr_plan_for(node, _collector);
    if (plan == nullptr) {
        return;
    }

    if (plan->status == AttrPlanStatus::t_refused) {
        const TokenReference &at = plan->at.has_value() ? plan->at.value() : node.token_function_name;
        _collector.collect_issue<Issue::CannotCollectAttribute>(code_ref_for(at), plan->refusal);
    }
}

// a `const` value may only be handed to a method that promised to read it. the promise is the
// receiver's own type - `const Foo&` at args[0] - so the *fit* already refuses this, and what is
// left is which of the two diagnostics the reader gets: the conversion's, which names a pointee they
// never wrote, or this one, which names the method and the modifier that would fix it
//
// AST::CallResolver declines to wrap such a receiver in a cast for exactly this reason, so nothing
// else has already spoken by the time this runs
bool TypeChecker::check_receiver_const(FunctionCallExprNode &node)
{
    // the node's own halves only - what makes a *declaration* refusable is const_receiver_refusal's,
    // and re-derived here it would be a third site that knows what a method is
    if (node.decl == nullptr || node.arguments.empty() || node.arguments[0] == nullptr) {
        return false;
    }

    const std::string refusal =
        const_receiver_refusal(*node.decl, node.arguments[0]->result_type());

    if (refusal.empty()) {
        return false;
    }

    _collector.collect_issue<Issue::ConstViolation>(
        code_ref_for(node.token_function_name),
        refusal
    );

    return true;
}

void TypeChecker::check_call_argument(
    ExprNode *argument,
    const ValueType &param_type,
    size_t arg_number,
    const FunctionDeclNode *callee,
    const std::string &indirect_name,
    const TokenReference &at
)
{
    if (argument != nullptr && expression_produces_no_value(*argument)) {
        return;
    }

    const bool callee_is_operator = callee != nullptr && callee->is_operator();

    // **built where a refusal is written and not before.** an operator's spelling is recovered from its
    // decorated name, so asking every argument of every operator call in the program for it allocates
    // twice over for a string that only a diagnostic reads
    const auto callee_name = [&]() -> std::string {
        if (callee == nullptr) {
            return indirect_name;
        }

        return callee_is_operator ? callee->operator_spelling() : callee->func_name();
    };

    // the declaration site already refuses to seed a non-nullable parameter with null - the call site
    // has to refuse too, or the promise only holds for locals. this was a segfault the moment the
    // callee read through it
    if (is_written_null(argument)) {
        if (const char *reason = null_rejection_reason(param_type)) {
            // an operator says it in its own words, for visitTypeCast's reason: every operator shares the
            // root namespace, so naming the losing candidate's parameter type here tells the author about
            // a type no file of theirs mentions. `$p == null` on a struct would otherwise be answered with
            // a sentence about 'const string&'
            //
            // silent while the operand rule has already answered: visitFunctionCallExpr wrote the
            // sentence that says what to do ("it is always there, write 'P?'"), and this one would be
            // a second, vaguer report of the same mistake
            if (callee_is_operator) {
                if (!_context_operands_refused) {
                    _collector.collect_issue<Issue::GenericError>(
                        code_ref_for(at),
                        null_operand_refusal(callee_name())
                    );
                }
            }
            else {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(at),
                    fmt::format("argument {} of '{}' is '{}', which cannot be null - {}", arg_number, callee_name(), param_type.get_type_desciption(), reason)
                );
            }
        }
        return;
    }

    // a mismatched argument that the parser/monomorphizer could not reconcile with an implicit cast is
    // caught here directly (e.g. two distinct struct types). one that *was* wrapped in an implicit cast
    // is validated in visitTypeCast instead, where the illegal conversion actually lives
    //
    // the argument as written is passed, so this scores it exactly as the matcher did
    const ValueType arg_type = argument->result_type();

    // an interface parameter is an arrival site like any other, so the storable question is asked here
    // too - and ahead of the fit below for the same reason: a struct argument *conforms*, and the vaguer
    // "does not accept" would say nothing about why storing it is what fails
    if (check_interface_erasure(param_type, *argument, at)) {
        return;
    }

    if (!arg_assignable_to(arg_type, argument, param_type)) {
        _collector.collect_issue<Issue::ArgumentTypeMismatch>(
            code_ref_for(at),
            fmt::format(
                "Argument {} of '{}' expects type '{}' but got '{}'",
                arg_number,
                callee_name(),
                param_type.get_type_desciption(),
                arg_type.get_type_desciption()
            )
        );
    }
}

void TypeChecker::check_specification_call(const FunctionDeclNode &callee, const TokenReference &at)
{
    if (const std::optional<std::string> refusal = specification_call_refusal(callee, _current_function, _law_step_depth > 0)) {
        _collector.collect_issue<Issue::SpecificationCalledByProgram>(code_ref_for(at), *refusal);
    }
}

void TypeChecker::visitFunctionCallExpr(FunctionCallExprNode &node)
{
    // **what is wrong with an operator's operands, worked out once for the whole call.** the two
    // readers below - the null refusal in check_call_argument and the conversion refusal in
    // visitTypeCast - each see one argument, and both of these rules are about the pair. computed
    // here and only *read* where a refusal is already being written, so a call that resolves cleanly
    // can never be refused by it: a user-declared `operator (ptr<int32> $a) == (int32 $b)` is a
    // perfectly good declaration that the address rule would otherwise reject at every use
    const bool prev_operands_refused = _context_operands_refused;
    _context_operands_refused = false;

    if (node.decl != nullptr && node.decl->is_builtin()) {
        check_law_builtin_position(node);
    }

    check_array_length(node.result_type(), node.token_function_name);

    // a receiver is lent as the place it is, and a const method writes nothing through it
    if (node.decl != nullptr) {
        for (size_t i = 0; i < node.arguments.size() && i < node.decl->args.size(); i++) {
            if (is_const_borrow(node.decl->parameter_type(i))) {
                note_read_lend(node.arguments[i]);
            }
        }
    }

    if (node.decl != nullptr && node.decl->is_operator() && node.arguments.size() == 2
        && node.arguments[0] != nullptr && node.arguments[1] != nullptr) {
        // **the operands as the author wrote them**, under the casts the resolver put there to reach
        // the candidate it chose. without the strip the message names the *parameter's* type, which is
        // the whole thing this is here to stop saying
        const auto refusal = binary_operand_refusal(
            _collector.operators.get_operator(node.decl->operator_spelling()),
            adjusted_operand(strip_implicit_casts(node.arguments[0])),
            adjusted_operand(strip_implicit_casts(node.arguments[1]))
        );

        // reported **here**, once, rather than by the two readers below: they see one argument each, so
        // a refusal about the pair would be written twice - once by the null rule and once by the
        // conversion. they stay silent while the flag is set, and their own wordings are the fallback
        if (refusal.has_value()) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_function_name),
                *refusal
            );

            _context_operands_refused = true;
        }
    }

    // **outside the generic gate below**, unlike its two neighbours: a call the monomorphizer could
    // not instantiate still has a `decl` (the template), and these questions do not need a concrete
    // instance. `dprint(nothing())` is not here — rewrite_value_edge walks every argument, including
    // the AddrOf dprint's T& plants as a place edge, and does not go through this decl-is-set gate
    if (node.decl != nullptr) {
        check_unsafe_builtin(node);
        check_abi_slot_symbol(node);

        // outside the gate too, and for a plainer reason than its neighbour's: the question is whether
        // the *builtin* may be called at all, which does not depend on a single argument being resolved
        check_allocation_tracking(node);

        // and outside it for the plainest reason of the three: who may call a declaration is a property of
        // the declaration, so it is the same answer for a template and for every instance of it - the
        // monomorphizer having copied the flag along with everything else
        check_call_visibility(node);
        check_const_type_argument(node);
        check_extern_pointer_argument(node);
        check_container_construction(node);
        check_unsafe_call(*node.decl, node.token_function_name, false);
        check_plain_arguments(node);
        check_deprecated_use(*node.decl, node.token_function_name);
        check_specification_call(*node.decl, node.token_function_name);

        if (node.decl->is_builtin()
            && builtin_kind_for(node.decl->builtin.value()) == BuiltinKind::t_source_caller
            && (_current_function == nullptr || !_current_function->tracks_caller)) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_function_name),
                fmt::format(
                    "'{}' is only available in a function marked '#[caller]'.",
                    node.decl->namespaced_func_name()
                )
            );
        }
    }

    // generic templates are resolved to concrete instances by the monomorphizer; only a
    // resolved, non-generic callee has stable parameter types to check against
    // what `law::defined` is asked of may answer nothing: it is read for whether it stops, never for a value
    const bool asks_defined = builtin_kind_of(node.decl) == BuiltinKind::t_law_defined;

    if (node.decl && !node.decl->is_generic() && !asks_defined) {
        const auto &params = node.decl->args;

        // the receiver's const-ness first, and taking argument 0 out of the loop when it reported -
        // the generic "expects type 'Box&' but got 'const Box&'" is true and says nothing about the
        // one edit that fixes it
        const bool receiver_reported = check_receiver_const(node);

        // every argument is checked, the receiver included - `$p->m()` on a null pointer is exactly
        // the case the borrow guard below exists for - but the *number* a diagnostic reports is the
        // one the reader can count to, which is what user_arg_number answers
        if (node.arguments.size() == params.size()) {
            for (size_t i = 0; i < params.size(); i++) {
                if (!node.arguments[i] || !params[i]->has_type()) {
                    continue;
                }

                if (i == 0 && receiver_reported) {
                    continue;
                }

                // **the variadic tail is check_variadic_argument's**, and only its. nothing is
                // implicitly convertible to `variadic_args` and nothing ever will be, so the generic
                // "expects 'variadic_args' but got 'int32'" is true and says nothing about the one
                // edit that fixes it - the same split check_receiver_const is taken out of the loop for
                if (is_variadic_args(params[i]->type(), _collector.core_types)) {
                    continue;
                }

                check_call_argument(
                    node.arguments[i],
                    params[i]->type(),
                    node.decl->user_arg_number(i),
                    node.decl,
                    std::string(),
                    node.token_function_name
                );
            }
        }

        check_abort_message(node);
        check_embed_argument(node);
        check_framework_available(node);
        check_attr_of_call(node);
        check_ref_count_argument(node);
        check_raw_storage_argument(node);
        check_atomic_operand(node);
        check_simd_operand(node);
        check_layout_query(node);
        check_void_type_args(node);
        check_variadic_argument(node);
    }

    // walk arguments with this call's name token as the location context, so an illegal implicit
    // cast inserted around an argument is reported at the call site. echo runs after that walk:
    // a refused operator conversion marks the call failed, and result_type is then unknown
    const TokenReference *prev = _context_token;
    const FunctionDeclNode *prev_callee = _context_callee;
    FunctionCallExprNode *prev_call = _context_call;

    _context_token = &node.token_function_name;

    // the callee travels with the token, so visitTypeCast can tell an operator's argument from an
    // ordinary one - see _context_callee. null is legitimate: an unresolved call is a normal
    // intermediate state, and there is nothing to name in the operator's words if nothing was chosen
    _context_callee = node.decl;
    _context_call = &node;

    // what a `law::` step is handed never runs past what a debug build checks of an invariant
    const std::optional<BuiltinKind> builtin = builtin_kind_of(node.decl);
    const bool law_step = builtin == BuiltinKind::t_law_invariant || builtin == BuiltinKind::t_law_shows
        || builtin == BuiltinKind::t_law_decreases;

    const ExprNode *prev_asked_defined = _asked_defined;
    _asked_defined = asks_defined && node.arguments.size() == 1 ? node.arguments[0] : nullptr;

    _law_step_depth += law_step ? 1 : 0;
    RecursiveVisitor::visitFunctionCallExpr(node);
    _law_step_depth -= law_step ? 1 : 0;
    _asked_defined = prev_asked_defined;

    // echo is a decl-less builtin, and its codegen has a printf conversion for every primitive and
    // nothing else. reported here so each gap is a located diagnostic instead of the uncaught codegen
    // throw it would otherwise be. AST::is_print_call owns the recognition, including the "has a declaration,
    // so the ordinary argument checks above apply instead" half of it
    //
    // two shapes are worth naming. an *address*, because after the adjustment pass a pointer here
    // really is an address rather than a not-yet-dereferenced read, so printing one is almost always
    // a missing read. and a *named type*, struct or class, for which there is no rendering to pick at
    // all, and giving them one is still open
    if (is_print_call(node)) {
        for (auto *arg : node.arguments) {
            if (arg == nullptr) {
                continue;
            }

            if (is_written_null(arg)) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(location_of_expression(arg)),
                    unbound_null_sentence()
                );
                continue;
            }

            // **a tagged optional over a primitive prints its payload**, whether or not it is there - the
            // peel `echo` has always performed. asked of AST::echo_printed_type_of, which is also
            // what the printers emit through: this arm decides what is *accepted* and that table
            // what is *emitted*, so a second spelling of the condition is a program accepted here
            // and thrown at by the other half
            if (expression_produces_no_value(*arg)) {
                continue;
            }

            const ValueType type = echo_printed_type_of(arg->result_type());

            if (is_undetermined_type(type)) {
                continue;
            }

            // the one complex type `echo` prints, so it is admitted ahead of the blanket refusal below.
            // ExprCodegen::gen_echo_string is the other half of this rule and the two have to agree, or
            // a program is either rejected for something that works or lowered by a path that throws
            if (_collector.core_types.is_string_like(type)) {
                continue;
            }

            if (type.is_pointer()) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.token_function_name),
                    fmt::format("cannot echo an address of type '{}' - echo prints values", type.get_type_desciption())
                );
            }
            else if (type.has_complex_type()) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.token_function_name),
                    fmt::format("'echo' has no way to print a '{}' - print its members instead", type.get_type_desciption())
                );
            }
            else if (type.has_signature()) {
                // reported here for the reason the two above are: ExprCodegen has no printf conversion
                // for it and throws an *internal compiler error*, which is not the user's mistake to read
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.token_function_name),
                    fmt::format("'echo' has no way to print a '{}' - call it and print the result", type.get_type_desciption())
                );
            }
            else if (!type.is_primitive() || type.is_void()) {
                // simd, weak, inline array, void: kinds the arms above do not cover and
                // printf_conversion_for has no row for. a primitive that is not void is the table
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.token_function_name),
                    fmt::format("'echo' has no way to print a '{}'", type.get_type_desciption())
                );
            }
        }
    }

    _context_token = prev;
    _context_callee = prev_callee;
    _context_call = prev_call;
    _context_operands_refused = prev_operands_refused;
}

void TypeChecker::visit_indirect_call_expr(IndirectCallExprNode &node)
{
    const ValueType callee_type = node.callee_type();

    // the call's token while walking arguments, so an UnsafePromotion on a synthesized
    // AddrOf(Deref($p)) - t_borrow_through - lands at `$fn($p)` rather than on the pointer's
    // declaration. the same `_context_token` visitFunctionCallExpr already sets
    const TokenReference *prev = _context_token;
    _context_token = &node.token;

    // the callee's *signature* is the parameter list here - there is no declaration to walk.
    // arity is this walk's, whether the signature was known at parse or arrived later (a
    // foreach binding, an index). a determined non-callable is the parser's; one that settles
    // as non-callable after a pending callee lands here. undetermined stays silent: a generic
    // body, or another diagnostic already owns the miss
    if (callee_type.has_signature()) {
        const auto &signature = callee_type.signature();
        const std::string callee_name = callee_type.get_type_desciption();

        if (node.arguments.size() != signature.parameter_types.size()) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token),
                fmt::format(
                    "'{}' takes {} argument(s), but {} were given.",
                    callee_name,
                    signature.parameter_types.size(),
                    node.arguments.size()
                )
            );
        }
        else {
            // the callee is named by its *type* - there is no declaration to take a name from. built
            // once: a callable's description recurses through its return and every parameter
            for (size_t i = 0; i < node.arguments.size(); i++) {
                if (node.arguments[i] == nullptr) {
                    continue;
                }

                // an indirect call has no implicit parameter, so the position a reader counts to is the
                // index
                // no declaration: an indirect call is through a callable value, which is never an
                // operator and has no name of its own beyond the one the call site wrote
                check_call_argument(
                    node.arguments[i],
                    signature.parameter_types[i],
                    i + 1,
                    nullptr,
                    callee_name,
                    node.token
                );
            }
        }
    }
    else if (!is_undetermined_type(callee_type)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token),
            fmt::format(
                "'{}' is a '{}', which cannot be called.",
                node.token.value(), callee_type.get_type_desciption()
            )
        );
    }

    RecursiveVisitor::visit_indirect_call_expr(node);

    _context_token = prev;
}

void TypeChecker::visitTypeCast(TypeCastNode &node)
{
    // the explicit path below walks the operand itself and returns, so written_to would
    // never reach visitType without this. implicit casts have none
    type_edge(node.written_to);

    // the parser/monomorphizer inserts implicit casts to reconcile types; if such a cast is not a
    // legal conversion (e.g. a struct where a primitive is expected) it would otherwise surface as
    // a context-free "Unsupported type cast" deep in codegen. report it here, located
    if (node.is_implcit && node.expr && _context_token) {
        ValueType from = node.expr->result_type();

        // an interface target is asked the *storable* question first. an implicit cast to one is how a
        // widening reaches an argument position, so this is the arrival site for a call - and a
        // conforming struct would otherwise be reported as "cannot implicitly convert", which is true and
        // says nothing about the reason
        if (check_interface_erasure(node.cast_to, *node.expr, *_context_token)) {
            RecursiveVisitor::visitTypeCast(node);
            return;
        }

        if (!implicit_conversion_is_legal(from, node.cast_to)) {
            // **an operator says it in its own words.** every `operator` declaration in the program
            // shares the root namespace, so a program carries every operator's overload set whether it
            // uses the types or not. Naming the losing candidate's parameter type here would tell the
            // author about a type no file of theirs mentions - one `operator ==` for `string` in the
            // standard library otherwise degrades `==` for every struct in every program to "cannot
            // convert 'P' to 'const string&'".
            //
            // The operand types are what the author actually wrote, so they are what the message
            // carries. "no overload of it accepts" rather than "is not supported", because a
            // declaration does exist and saying otherwise would be a lie the author cannot act on.
            //
            // And silent where AST::binary_operand_refusal already answered about the *pair* of
            // operands. visitFunctionCallExpr reported that one, it carries the advice, and this would
            // be the same mistake said again more vaguely. This stays the wording for the refusals that
            // really are about one argument not fitting a parameter
            if (_context_callee != nullptr && _context_callee->is_operator()) {
                if (!_context_operands_refused) {
                    _collector.collect_issue<Issue::InvalidTypeConversion>(
                        code_ref_for(*_context_token),
                        fmt::format(
                            "no overload of operator '{}' accepts a '{}' here - declare one for it, or "
                            "convert the operand first.",
                            _context_callee->operator_spelling(), from.get_type_desciption()
                        )
                    );
                }

                if (_context_call != nullptr) {
                    _context_call->settlement = CallSettlement::t_failed;
                }
            }
            else {
                _collector.collect_issue<Issue::InvalidTypeConversion>(
                    code_ref_for(*_context_token),
                    fmt::format("cannot implicitly convert '{}' to '{}'", from.get_type_desciption(), node.cast_to.get_type_desciption())
                );
            }
        }
    }

    // an *implicit* cast never promotes: nothing the compiler inserts turns raw storage into a
    // trusted borrow on its own, and reporting against one would blame the author for a node they
    // did not write. the implicit borrow at an argument position is an AddrOf, and it is checked there
    if (!node.is_implcit && node.expr != nullptr
        && narrowing_promotes_raw_storage(node.expr->result_type(), node.cast_to)) {
        report_unsafe_promotion(node.cast_to, location_of_expression(node.expr));
    }

    if (!node.is_implcit && node.expr != nullptr
        && function_pointer_promotes_raw_storage(node.expr->result_type(), node.cast_to)) {
        report_unsafe_function_pointer(
            node.expr->result_type(),
            node.cast_to,
            location_of_expression(node.expr)
        );
    }

    // a written `$x as T` / `T(...)` that drops pointee const on a borrow. `read T&`
    // rewrites to `const T&`, so this is const's question. OwnershipPass plants the same
    // TypeCastNode shape (implicit=false, no written_to) to strip const for teardown; that is
    // not a conversion the author wrote
    bool const_refused = false;

    if (!node.is_implcit && node.written_to != nullptr && node.expr != nullptr
        && node.cast_to.is_pointer() && !node.cast_to.pointee().is_const()) {
        const ValueType from = node.expr->result_type();
        if (from.is_pointer() && !from.is_nullable() && from.pointee().is_const()) {
            const_refused = true;
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(location_of_expression(&node)),
                fmt::format(
                    "cannot convert '{}' to '{}' - that drops the pointee's const",
                    from.get_type_desciption(),
                    node.cast_to.get_type_desciption()
                )
            );
        }
    }

    // a raw address of another type, or of a const one made writable: what is written through it is
    // outside what the types promise
    if (!node.is_implcit && node.written_to != nullptr && node.expr != nullptr && !const_refused && !in_unsafe()) {
        if (const std::optional<std::string> refusal = pointer_cast_refusal(node.expr->result_type(), node.cast_to)) {
            _collector.collect_issue<Issue::UnsafePointerCast>(
                code_ref_for(location_of_expression(&node)),
                node.expr->result_type().get_type_desciption(),
                node.cast_to.get_type_desciption(),
                *refusal
            );
        }
    }

    // CastResolution reports every written-cast refusal and sets plan_decided. a generic
    // body this walk does not enter. !plan_decided here is a missed rewrite, not a second
    // classification
    if (!node.is_implcit && node.expr != nullptr && !node.plan_decided) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(location_of_expression(&node)),
            "internal: a written cast was not classified"
        );
    }

    // an explicit `as` owns a void operand through CastResolution. value-edging it would be a
    // second report of the same mistake, worded worse. implicit casts peel in
    // expression_produces_no_value, so the TypeCast's own value_edge already asked
    if (!node.is_implcit && node.expr != nullptr) {
        node.expr->accept(*this);
        return;
    }

    RecursiveVisitor::visitTypeCast(node);
}

// **forming a trusted borrow out of raw storage is the operation `unsafe` marks.**
//
// Deliberately *not* pointer casting. `ptr<uint32>(&$f)` only computes another raw address: reads and
// writes through a `ptr<T>` carry no type tag, so the optimizer stays conservative around all of them
// and nothing has been promised.
//
// What licenses a promise is the step that turns a raw address into a `T&`. From there the type is the
// contract, every later access carries that family, and it keeps carrying it through however many
// function boundaries the borrow travels.
//
// So this fires on every way a borrow can be minted, not only the explicit cast - the address of a raw
// element, the implicit borrow a call argument gets, a receiver's auto-borrow, a `return &...`. All of
// them arrive here as one of the two nodes below, which is why there are two call sites and not six.
//
// A `#[echoc::builtin:]` callee is exempt. `mem::init` and `mem::take` are the two seams that deliberately
// name storage the compiler is not accounting for, and requiring them to manufacture an ordinary
// readable `T&` over uninitialized bytes would be asking for a promise that is *false* at the moment
// it is made
void TypeChecker::check_unsafe_promotion(
    const ValueType &to,
    ExprNode *operand,
    const TokenReference &at
)
{
    if (operand == nullptr || !borrow_promotes_raw_storage(to, operand)) {
        return;
    }

    report_unsafe_promotion(to, at);
}

void TypeChecker::report_unsafe_promotion(const ValueType &to, const TokenReference &at)
{
    if (in_unsafe()) {
        return;
    }

    _collector.collect_issue<Issue::UnsafePromotion>(
        code_ref_for(at),
        to.get_type_desciption()
    );
}

void TypeChecker::report_unsafe_function_pointer(
    const ValueType &from,
    const ValueType &to,
    const TokenReference &at
)
{
    if (in_unsafe()) {
        return;
    }

    _collector.collect_issue<Issue::UnsafeFunctionPointerCast>(
        code_ref_for(at),
        from.get_type_desciption(),
        to.get_type_desciption()
    );
}

void TypeChecker::visitBinaryExpr(BinaryExprNode &node)
{
    // codegen (gen_binary_expr) lowers operators only over numeric and a narrow bool set; it
    // supports no operator on struct/class operands, where it would otherwise fall through to a
    // context-free codegen throw. flag exactly that unambiguous case here, located at the operator
    // undeterminable operands (unknown/void/type-param) are left to other diagnostics, and the rarer
    // per-branch primitive gaps (e.g. `%` on two bools) are left to the enriched codegen throw
    // rather than re-encoding codegen's full operator matrix and risking false positives
    if (node.lhs && node.rhs && node.op_node) {
        // **the operands as every rule below wants them**, read once: the type a value-position read
        // yields, plus whether the user wrote `null` there. `adjusted_operand` rather than
        // `parse_time_operand` because this pass runs after PointerAdjuster, where every deref is
        // already a node and result_type() is the truth - the asymmetry those two named constructors
        // exist for. asking result_type() again per rule also re-walks the operand subtree each time
        const OperandFacts lhs_facts = adjusted_operand(node.lhs);
        const OperandFacts rhs_facts = adjusted_operand(node.rhs);

        const ValueType &lhs = lhs_facts.type;
        const ValueType &rhs = rhs_facts.type;

        // a void-producing operand is rewrite_value_edge's question. reporting an unsupported
        // operator here as well would be two sentences for one call
        const bool operand_produces_no_value =
            expression_produces_no_value(*node.lhs)
            || expression_produces_no_value(*node.rhs);

        if (lhs_facts.is_null && rhs_facts.is_null) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.op_node->token_literal),
                unbound_null_sentence()
            );
        }

        // **what is wrong with the operands**, asked of AST::binary_operand_refusal rather than
        // decided here. the same two rules have to be reachable from an operator *call*, which is what
        // a use site becomes as soon as anybody in the program declares an infix form of the symbol -
        // see that function
        if (!operand_produces_no_value) {
            if (auto refusal = binary_operand_refusal(node.op_node->op, lhs_facts, rhs_facts)) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.op_node->token_literal),
                    *refusal
                );
            }
        }

        // **a shift count the compiler can see, checked here as well as in the folder.** at or above the
        // operand's width the emitted `shl`/`lshr`/`ashr` is poison, and the value that reaches it is
        // poison whether or not anybody asked for the expression to be folded - so `const(1 << 32)` being
        // a located error while the plain `1 << 32` beside it compiled to a number nobody chose was one
        // fact with one diagnostic and one silence. AST::shift_count_refusal is the shared sentence.
        //
        // asked of AST::const_fold rather than of a literal, so `1 << (16 * 2)` is caught too, and only
        // when it answers: a count that is not a constant is a runtime value this cannot speak about, and
        // a refused one is somebody else's diagnostic. The fixpoint has converged by the time this pass
        // runs, so `t_pending` here is already "no round will answer it"
        if (node.op_node->op != nullptr && node.op_node->op->is_shift()) {
            const ConstFoldResult count = const_fold(node.rhs);

            if (count.is_folded()) {
                if (auto refusal = shift_count_refusal(lhs, count.bits)) {
                    _collector.collect_issue<Issue::GenericError>(
                        code_ref_for(node.op_node->token_literal),
                        *refusal
                    );
                }
            }
        }

        if (node.op_node->op != nullptr
            && (node.op_node->op->type == Token::Type::t_op_div
                || node.op_node->op->type == Token::Type::t_op_mod)) {
            const ConstFoldResult divisor = const_fold(node.rhs);
            if (divisor.is_folded()) {
                if (auto refusal = division_by_zero_refusal(divisor.bits)) {
                    _collector.collect_issue<Issue::GenericError>(
                        code_ref_for(node.op_node->token_literal),
                        *refusal
                    );
                }
            }
        }

        // **the one predicate**, AST::binary_has_builtin_meaning, which the parser reads to decide
        // whether to look for a declared `operator` and this reads to report that none was found. it
        // a second spelling here, with the parser asking the same question its own way, is exactly
        // how the two would come to different answers - one of them silently
        //
        // an undeterminable operand needs no guard here: has_complex_type() is false for unknown
        // and a bare type parameter, so the predicate already answers "there is a meaning" for them
        // and leaves the diagnostic to whichever pass actually knows what went wrong. a determined
        // void operand is rewrite_value_edge's
        if (!operand_produces_no_value
            && !binary_has_builtin_meaning(node.op_node->op, lhs_facts, rhs_facts)) {

            // **a declared operator that did not fire** is a different thing to say, and the only
            // place it can be said. the parser decides from the operand types it can see, so inside a
            // generic body it saw `T`, took the built-in path, and this node is the substituted clone -
            // a use site that looks like it should have worked
            const bool declared_but_unreached = node.op_node->op->has_fixity(OpFixity::t_infix);

            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.op_node->token_literal),
                declared_but_unreached
                    ? fmt::format(
                        "operator '{}' is declared for '{}' and '{}', but an operator applied to a "
                        "type parameter is not resolved yet - the operand types are only known after "
                        "substitution. Write a named function and call that instead.",
                        node.op_node->op->spelling,
                        lhs.get_type_desciption(),
                        rhs.get_type_desciption()
                    )
                    : binary_unsupported_operands(node.op_node->op, lhs_facts, rhs_facts)
            );
        }
    }

    RecursiveVisitor::visitBinaryExpr(node);
}

// there was no unary arm here at all, so `-$point` fell through to a context-free codegen throw with
// no location and nothing for the user to act on. the same predicate answers it, and the same
// "an operand that says nothing is somebody else's diagnostic" rule applies
void TypeChecker::visitUnaryExpr(UnaryExprNode &node)
{
    if (node.expr != nullptr) {
        if (is_written_null(node.expr)) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_operator),
                unbound_null_sentence()
            );
        }

        const Operator *op = _collector.operators.get_operator(node.token_operator);
        const OperandFacts operand = adjusted_operand(node.expr);

        if (!unary_has_builtin_meaning(op, operand)) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_operator),
                fmt::format("operator '{}' is not supported on an operand of type '{}'", node.token_operator.value(), operand.type.get_type_desciption())
            );
        }
    }

    RecursiveVisitor::visitUnaryExpr(node);
}

void TypeChecker::visit_index_expr(IndexExprNode &node)
{
    // a pointer index needs a stride. a container's element_call does not - the container
    // declared the operator. asked of the peeled base, which is AST::indexed_base_type's
    if (node.element_call == nullptr && node.base != nullptr) {
        if (auto refusal = incomplete_stride_refusal(node.indexed_base_type())) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_bracket),
                *refusal
            );
        }
    }

    // an element nothing writes: the container lent for its place is not written either
    if (const FunctionCallExprNode *read = element_read_of(node); read != nullptr && _written_elements.count(read) == 0) {
        note_read_lend(read->arguments.front());
    }

    RecursiveVisitor::visit_index_expr(node);
}

void TypeChecker::visit_deref_expr(DerefExprNode &node)
{
    note_read_lend(node.operand);

    // PointerAdjuster does not insert a deref over an incomplete pointee. one that still
    // reaches here is a compiler bug or a written form that has no spelling - either way
    // the user gets a located sentence rather than a zero-size load
    if (node.operand != nullptr) {
        const ValueType type = node.operand->result_type();

        if (type.is_pointer()
            && type_completeness(type.pointee()) == TypeCompleteness::t_incomplete) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(location_of_expression(node.operand)),
                fmt::format(
                    "cannot read through '{}' - '{}' is an incomplete type and has no value",
                    type.get_type_desciption(), type.pointee().get_type_desciption()
                )
            );
        }
    }

    RecursiveVisitor::visit_deref_expr(node);
}

FunctionCallExprNode *TypeChecker::element_read_of(const IndexExprNode &expr) const
{
    FunctionCallExprNode *call = expr.element_call;

    // the standard library's own, whose bracket answers a place and writes nothing
    if (call == nullptr || call->decl == nullptr || call->arguments.size() != 2 || call->decl->declared_in.module == nullptr
        || !call->decl->declared_in.module->compiler_supplied || call->decl->func_name() != index_operator_name()) {
        return nullptr;
    }

    return call;
}

void TypeChecker::note_read_lend(ExprNode *place)
{
    ExprNode *lent = strip_implicit_casts(place);

    // the two forms that lend, and so the two that are asked about
    if (lent != nullptr && (lent->get_node_type() == NodeType::n_expr_addrof || lent->get_node_type() == NodeType::n_expr_match)) {
        _read_lends.insert(lent);
    }
}

void TypeChecker::note_written_elements(ExprNode *place)
{
    std::vector<ExprNode *> pending{ place };

    while (!pending.empty()) {
        ExprNode *at = pending.back();
        pending.pop_back();

        if (at->get_node_type() == NodeType::n_expr_index) {
            if (FunctionCallExprNode *call = element_read_of(static_cast<IndexExprNode &>(*at))) {
                _written_elements.insert(call);
            }
        }

        const auto outer = place_opened_on(*at, _chains).value_or(std::vector<ExprNode *>{});
        pending.insert(pending.end(), outer.begin(), outer.end());
    }
}

// `const` is a promise about the storage an assignment reaches, and after the adjustment pass the
// target's shape says which level that is: a deref means the write goes *through* a pointer, so the
// pointee's const decides it, while any other place names the slot itself. the parser cannot make
// this call - writing through and re-seating are the same token sequence until the adjuster has
// inserted the deref
void TypeChecker::check_const_target(AssignNode &node)
{
    ExprNode &target = *node.target;

    if (target.get_node_type() == NodeType::n_expr_deref) {
        const ValueType pointer_type = static_cast<DerefExprNode &>(target).operand->result_type();

        if (pointer_type.is_pointer() && pointer_type.pointee().is_const()) {
            _collector.collect_issue<Issue::ConstViolation>(
                code_ref_for(node.token_assign),
                fmt::format("cannot write through '{}' - its pointee is const", pointer_type.get_type_desciption())
            );
        }

        return;
    }

    // an initialization is the one write a const *slot* legitimately gets, and the one re-seat a const
    // *pointer* legitimately gets - both of which are decided below. what it is never entitled to is
    // the write-*through* above: a `ptr<const T>` property means the pointee is not this constructor's
    // to write, however fresh the slot holding the pointer is. so the exemption starts here rather
    // than at the call site, which would skip this function whole
    //
    // the flag is the whole question, and this exemption is why it has to stay that way: anything folded in
    // here becomes a way to launder a `const` away. a container that seats an element on demand declares an
    // element-*write* operator, which is a call and not an assignment - so a `const` container is refused
    // where the write is decided, in AST::OperatorRewriter::resolve_index_write, and nothing reaches here
    if (node.is_initialization) {
        return;
    }

    if (!is_place_expression(target)) {
        return;
    }

    const ValueType storage = target.result_type();
    if (!storage.is_const()) {
        return;
    }

    // a const *pointer* still permits the write-through above - what it forbids is re-seating, and
    // `$p:$` is the only spelling that reaches the slot, so arriving here with a pointer means that
    if (storage.is_pointer()) {
        _collector.collect_issue<Issue::ConstViolation>(
            code_ref_for(node.token_assign),
            fmt::format("cannot re-seat '{}' - the pointer is const, only its pointee may be written", storage.get_type_desciption())
        );
        return;
    }

    const std::string name = place_description(target);
    _collector.collect_issue<Issue::ConstViolation>(
        code_ref_for(node.token_assign),
        name.empty()
            ? fmt::format("cannot assign to const storage of type '{}'", storage.get_type_desciption())
            : fmt::format("cannot assign to '{}' - it is declared const", name)
    );
}

// the shapes that conform but cannot be *stored* - a struct, an interface with an operator requirement
// or an associated type. answered by AST::interface_erasure_refusal, the one owner of the question, and
// reported here at every arrival site: codegen's widening has no table to fall back on, so an unreported
// one is an internal error rather than a diagnostic
//
// true when it reported, so a caller stops rather than adding a second, vaguer message about the same
// value. that is why this is checked *before* argument_fit: `Square` conforms perfectly well, and
// "cannot implicitly convert" would say nothing about why storing it is the problem
bool TypeChecker::check_interface_erasure(const ValueType &to, const ExprNode &value, const TokenReference &at)
{
    if (!to.is_interface()) {
        return false;
    }

    const std::string refusal = AST::interface_erasure_refusal(value.result_type(), to);

    if (refusal.empty()) {
        return false;
    }

    _collector.collect_issue<Issue::InvalidTypeConversion>(code_ref_for(at), refusal);
    return true;
}

void TypeChecker::check_destination_fits(Destination dest, const ValueType &to, const ExprNode &value, const TokenReference &at)
{
    if (expression_produces_no_value(value) || match_never_answers(value)) {
        return;
    }

    const ValueType from = value.result_type();

    // scoped to the destinations that have no conversion to fall back on: that is the surface where
    // a mismatch is a real error rather than a widening. `T&` widens to `ptr<T>` freely while the
    // narrowing back asserts non-nullness and needs the explicit cast, and a struct slot takes
    // nothing but that struct. null answers to its own rules.
    //
    // a `&name` that is unfinished or already refused answers to visit_function_ref_expr (or
    // the parser's spelling refusal). a bound legal one still has to fit, so `&add1` at
    // `extern function<float64(float64)>` is this check. waving every undetermined type
    // through here let an untyped array literal reach a property as if it fitted
    const FunctionRefExprNode *ref = function_ref_of(&value);
    const bool function_ref_is_elsewhere =
        ref != nullptr
        && (!ref->resolved
            || ref->decl == nullptr
            || c_function_ref_refusal(*ref->decl).has_value());

    if (is_undetermined_type(to) || is_undetermined_type(from)
        || function_ref_is_elsewhere
        || is_written_null(&value)
        || (!demands_exact_conversion(to) && !demands_exact_conversion(from))
        || is_implicitly_convertible(from, to)) {
        return;
    }

    // **an interface destination takes a class that conforms.** asked through AST::argument_fit, which is
    // already the one answer to "does this value reach that type" and where the widening's rank lives -
    // so a declaration, an assignment and a return accept exactly what an argument position does
    //
    // asked of the *payload* when the destination is a tagged optional and the value is not itself one:
    // `Drawable? $d = Circle(4)` is two widenings, and an optional accepts whatever its payload accepts.
    // one peel here rather than an arm per question, and through AST::arrival_destination_of so it is the
    // same peel AST::argument_fit and AST::OwnershipPass make
    const ValueType destination = arrival_destination_of(from, to);

    if (destination.is_interface()) {
        if (check_interface_erasure(destination, value, at)) {
            return;
        }

        if (arg_assignable_to(arrival_source_of(from, to), &value, destination)) {
            return;
        }
    }

    // the hints are properties of the type pair rather than of the destination, so they are
    // phrased once here
    std::string hint;
    if (to.is_c_function() && from.is_callable()) {
        hint = " - a C function pointer has no environment, so name the function and pass '&name'";
    }
    else if (!to.is_pointer() && from.is_pointer() && dest == Destination::t_assignment) {
        hint = " - to change where a pointer points, assign to ':$'";
    }
    // only when the value is an address too: the cast the hint asks for narrows a nullable
    // pointer to a borrow, and there is nothing to narrow if the value is not one
    else if (from.is_pointer() && to.is_pointer() && !to.is_nullable()) {
        hint = " - write the cast explicitly to assert it is not null";
    }

    std::string message;
    switch (dest) {
        case Destination::t_declaration:
            message = fmt::format("cannot implicitly convert '{}' to '{}'{}", from.get_type_desciption(), to.get_type_desciption(), hint);
            break;

        case Destination::t_assignment:
            message = fmt::format("cannot assign '{}' to '{}'{}", from.get_type_desciption(), to.get_type_desciption(), hint);
            break;

        case Destination::t_return:
            message = fmt::format("cannot return '{}' from a function declared '{}'{}", from.get_type_desciption(), to.get_type_desciption(), hint);
            break;
    }

    _collector.collect_issue<Issue::InvalidTypeConversion>(code_ref_for(at), message);
}

void TypeChecker::visit_assign(AssignNode &node)
{
    // a static's own initializer, left to write through the borrow it was to seat
    if (node.is_initialization && node.target != nullptr && node.target->get_node_type() == NodeType::n_expr_deref) {
        const ExprNode *under = static_cast<const DerefExprNode *>(node.target)->operand;

        if (under->get_node_type() == NodeType::n_expr_static_property && static_cast<const StaticPropertyExprNode *>(under)->seats) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_assign),
                fmt::format(
                    "A static '{}' starts as the address of what it names, and this initializer is a value - write "
                    "'&' and a variable or a static, or call a function that answers a borrow.",
                    under->result_type().get_type_desciption()
                )
            );
            return;
        }
    }

    if (node.target != nullptr) {
        check_const_target(node);
        check_invariant_write(node.target, node.token_assign);
    }

    // the value has to fit the storage the target names, checked wherever a conversion cannot be
    // synthesized for it (demands_exact_conversion)
    //
    // this is what rejects `$p = &$b`: after the adjustment pass the target is a deref of $p,
    // so the storage is an int32 while the value is an int32& - assigning an address into the
    // pointee's slot. re-seating is spelled `$p:$ = &$b`, whose target *is* the slot
    // (re-seating is `$p:$ = &$b`)
    if (node.target && node.value_expr) {
        const ValueType target_type = node.target->result_type();

        // check_destination_fits waves a null value through, so the rule for one is asked here
        if (is_written_null(node.value_expr)) {
            if (is_undetermined_type(target_type)) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.token_assign),
                    unbound_null_sentence()
                );
            } else if (const char *reason = null_rejection_reason(target_type)) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(node.token_assign),
                    fmt::format("cannot assign null to '{}' - {}", target_type.get_type_desciption(), reason)
                );
            }
        }

        check_destination_fits(Destination::t_assignment, target_type, *node.value_expr, node.token_assign);
    }

    RecursiveVisitor::visit_assign(node);
}

void TypeChecker::visit_function_ref_expr(FunctionRefExprNode &node)
{
    if (!node.resolved) {
        const auto candidates = function_ref_candidates(node, _collector, Reach::of_body(_current_function, _current_module));

        std::string named;
        for (size_t i = 0; i < candidates.size(); i++) {
            named += (i > 0 ? ", " : "") + candidates[i]->signature_description();
        }

        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(node.token_amp),
            candidates.empty()
                ? fmt::format(
                    "'&{}' names no function.",
                    node.token_name.value()
                )
                : fmt::format(
                    "'&{}' is ambiguous without a destination - could be {}. Give it a type, or "
                    "pass it where a 'function<...>' or 'extern function<...>' is expected.",
                    node.token_name.value(), named
                )
        );
    }
    else if (node.decl != nullptr) {
        if (auto refusal = c_function_ref_refusal(*node.decl)) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_amp),
                fmt::format(
                    "cannot take the address of '{}' - {}",
                    node.token_name.value(),
                    refusal.value()
                )
            );
        }
        else {
            check_named_function_visibility(*node.decl, node.token_name);
            check_deprecated_use(*node.decl, node.token_name);
            check_unsafe_call(*node.decl, node.token_name, true);
            check_specification_call(*node.decl, node.token_name);
        }
    }

    RecursiveVisitor::visit_function_ref_expr(node);
}

void TypeChecker::visitVarDecl(VarDeclNode &node)
{
    if (node.has_type()) {
        check_c_function_type(node.type(), node.token_varname);
        check_incomplete_use(node.type(), node.token_varname);
        check_simd_shape(node.type(), node.token_varname);
        check_array_length(node.type(), node.token_varname);
        if (_current_function != nullptr && _current_function->is_extern()) {
            check_simd_crosses_c(node.type(), node.token_varname);
        }
        // the type name, when the author wrote one: `Box $b` should point at Box, not at $b.
        // a minted type node has no token, so the variable is the fallback, matching void
        const TokenReference &type_at =
            node.type_node()->type_token.has_value()
                ? node.type_node()->type_token.value()
                : node.token_varname;
        // an implicit constructor's parameters are the fields; the property already said so.
        // minted tokens would not collapse a second sentence
        // `law::defined` is asked of a call that may answer nothing, and is never run
        const bool asks_defined = builtin_kind_of(_current_function) == BuiltinKind::t_law_defined;

        if (!(_current_function != nullptr
                && _current_function->is_implicitly_generated
                && _current_function->is_constructor())
            && !asks_defined) {
            check_void_as_value(node.type(), node.token_varname);
            check_bare_generic_type(node.type(), type_at);
        }
    }

    if (node.has_type() && contains_type_param(node.type())
        && !(_current_function != nullptr && _current_function->is_interface_requirement())) {
        _collector.collect_issue<Issue::UnresolvedTypeParameter>(
            code_ref_for(node.token_varname),
            fmt::format(
                "The type of variable '{}' could not be resolved to a concrete type "
                "(unresolved generic type parameter)",
                node.name()
            )
        );
    }

    // the declared type is the declaration; a default or an initializer is an expression
    if (_declarations_only) {
        type_edge(node.optional_type_node());
        return;
    }

    // a guard's binding is deliberately one level less nullable than its initializer - the statement
    // around it is what makes that sound, by only reaching the declaration on the path where the value
    // was there. so the ordinary fit rule is skipped rather than relaxed: relaxing it would let *every*
    // declaration drop a `?`, which is exactly what this whole phase exists to prevent
    //
    // what still gets checked is the payload, in Parser::parse_guard: a declared type that does not match
    // what is inside the nullable is refused there, where the two are both in hand
    if (node.init_expr && node.has_type() && !node.binds_unwrapped) {
        // a collection literal has no type of its own - result_type() is unknown by design - so
        // the ordinary conversion check would refuse `array<int32> $a = [1, 2]` as unknown → array.
        // a parameter default is cloned into the call and expanded there; bind the destination
        // so that clone already knows what to build. a declaration / assignment is expanded in
        // place by AST::OperatorRewriter before this pass, so those never reach here as literals
        if (collection_literal_of(node.init_expr)) {
            bind_collection_literal_to(node.init_expr, node.type(), _collector);
        } else if (!_in_parameter
            && !unresolved_type_name_refusal(*node.type_node()).has_value()) {
            // the name is the sentence; a conversion to '[unknown]' would bury it
            check_destination_fits(
                Destination::t_declaration,
                node.type(),
                *node.init_expr,
                node.token_varname
            );
        }
    }

    // user locals only. a parameter arrives with a value, a property is construction's,
    // a static is OwnershipPass::ensure_static_init.
    // file-scope statements become locals of `main` and `_current_function`
    // is still null here
    if (!_in_parameter
        && !_in_type_properties
        && (_current_function == nullptr || !_current_function->has_synthesized_body())) {
        if (auto refusal = extern_interface_uninitialized_refusal(node)) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_varname),
                *refusal
            );
        }
    }

    if (node.has_type() && is_written_null(node.init_expr)) {
        if (is_undetermined_type(node.type())) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_varname),
                unbound_null_sentence()
            );
        } else if (const char *reason = null_rejection_reason(node.type())) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(node.token_varname),
                fmt::format("'{}' cannot be null - {}", node.type().get_type_desciption(), reason)
            );
        }
    }

    // locate any implicit cast in the initializer at the declared variable
    const TokenReference *prev = _context_token;
    _context_token = &node.token_varname;
    RecursiveVisitor::visitVarDecl(node);
    _context_token = prev;
}

};  // namespace AST
