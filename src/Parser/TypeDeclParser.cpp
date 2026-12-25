#include "Parser/TypeDeclParser.h"
#include "Parser/LawDeclParser.h"
#include "Parser/TypeAliasParser.h"
#include "Parser/ConstDeclParser.h"
#include "Parser/EnumDeclParser.h"
#include "Parser/EnumMapParser.h"
#include "Parser/ExtensionParser.h"
#include "Parser/ExternInterfaceParser.h"
#include "Parser/OperatorDeclParser.h"

#include "AST/ASTAttributes.h"
#include "AST/ASTClone.h"
#include "AST/ASTConformance.h"
#include "AST/ASTIssue.h"
#include "AST/ASTConstructor.h"
#include "AST/ASTCoreTypes.h"
#include "AST/ASTDeclarationOrigin.h"
#include "AST/ASTDetach.h"
#include "AST/ASTFunctionRegistry.h"
#include "AST/ASTMemberLookup.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ReturnNode.h"
#include "Parser/AttributeParser.h"
#include "Parser/FuncDeclParser.h"
#include "Parser/VarDeclParser.h"
#include "Parser/ScopeParser.h"
#include "Parser/SymbolParser.h"
#include "Parser/TypeParser.h"
#include "Parser/VisibilityParser.h"

#include <fmt/core.h>
#include <vector>

// the node a previous pass already registered for this declaration site, or null when the running
// pass is the first to reach it. arguments are rebuilt into a local vector and assigned as a unit
// - see FunctionDeclNode::replace_args - so ranking never sees a cleared list
//
// a module is parsed in several passes over identical token indices, so the declaration *site* is
// exact - and unlike the name, which every overload of a set shares, it identifies one declaration
// the arguments are rebuilt against the running pass's context rather than kept, because the body's
// reads have to bind to declarations from the same pass
static AST::FunctionDeclNode *reconciled_member_decl(Parser::Payload &payload, const TokenReference &site_token)
{
    AST::FunctionDeclNode *decl = payload.collector.functions.find_by_declaration_site(site_token);

    return decl;
}

bool Parser::publish_type_symbol(Parser::Payload &payload, AST::Namespace &ns, AST::TypeDeclNode &node)
{
    if (node.type_name() == "simd" && node.name_token.has_value()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(node.name_token.value()),
            "'simd' is a type constructor, so it cannot be the name of a declared type"
        );
        // still published, so pass 1 and pass 2 agree about the declaration site
    }

    auto *existing = payload.collector.namespaces.find_symbol(node.type_name(), ns);

    if (existing != nullptr) {
        if (!existing->node.has_type<AST::TypeDeclNode>()) {
            return false;
        }

        auto *existing_type = existing->node.get_ptr<AST::TypeDeclNode>();

        // the same declaration reached by a later pass, which is the ordinary case: passes walk
        // identical token indices, so the site is what says "this one again" rather than "a second one"
        if (existing_type == &node) {
            return true;
        }

        // a *different* type holds the name. the duplicate is left symbol-less deliberately: both later
        // passes then find the first node, and parse_typedecl reports the redeclaration at the
        // duplicate's own name token, which is also where the body-skip recovery lives
        if (existing_type != nullptr) {
            return false;
        }
    }

    ns.push_symbol(std::make_unique<AST::Symbol>(&node));

    return true;
}

// `type Iter : contract::iterator<V>;` in an interface body - an associated type: one the *implementor* chooses
// and the interface only constrains.
//
// four refusals, each declining to publish, so ComplexType::associated_types() only ever holds entries
// AST::conformance_bindings can actually solve. the cursor is consumed to the `;` on every path, so the
// rest of the body is still read
static void parse_associated_type(
    Parser::Payload &payload,
    AST::TypeDeclNode &struct_node,
    bool declares_associated_types,
    bool collect_members
)
{
    auto &cursor = payload.cursor;

    const auto keyword = cursor.current();
    cursor.skip(); // `type`

    const auto name_token = cursor.current();
    cursor.skip();

    // consumes to the end of the declaration, whatever happened above it
    auto finish = [&]() {
        cursor.skip_until({ Token::Type::t_semicolon });
        if (cursor.is_type(Token::Type::t_semicolon)) {
            cursor.skip();
        }
    };

    // one lambda rather than the gate and the `finish()` re-typed at every arm, which is what keeps the
    // four consistent - parse_typedecl below makes the same move for the same reason.
    //
    // **the pass gate is inside it**, and it is not optional: registration reconciles on the declaration
    // site rather than re-appending, so every one of these runs three times and only the body pass has a
    // complete enough picture to be believed
    auto refuse = [&](const TokenReference &at, std::string message) {
        if (collect_members) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(at),
                std::move(message)
            );
        }

        finish();
    };

    // **only an interface declares one.** a struct *binds* an associated type its conformance declared;
    // it does not introduce one, and there would be nothing to constrain the binding against
    if (!declares_associated_types) {
        refuse(keyword, fmt::format(
            "only an 'interface' declares an associated type, and '{}' is not one. an implementor "
            "binds one by declaring the member that answers the requirement mentioning it.",
            struct_node.type_name()
        ));
        return;
    }

    AST::ComplexType &owner = struct_node.complex_type();

    // **declared before the requirements.** a position rule rather than a use-before-declare detection:
    // caught afterwards it would surface as parse_type's "unknown type 'Iter'", which points at the
    // wrong line and names the wrong problem
    //
    // **asked only in the pass that can answer it** - not merely reported there, which is what makes it
    // the one arm whose condition carries the gate rather than leaving it to `refuse`: registration
    // reconciles on the declaration site rather than re-appending, so in the body pass the method list
    // is already full and the question itself would misfire on every well-formed interface
    if (collect_members && !owner.methods().empty()) {
        refuse(keyword, fmt::format(
            "'{}' has to be declared before '{}''s requirements - a requirement's signature may "
            "mention it, so it has to be a name by the time one is read.",
            name_token.value(), struct_node.type_name()
        ));
        return;
    }

    // a collision with one of the interface's own type parameters. name resolution takes the first
    // match, so the later one would simply be unreachable - the same reason the type-parameter list
    // refuses a repeat within itself
    for (const auto *param : owner.type_parameters) {
        if (param->name == name_token.value()) {
            refuse(name_token, fmt::format(
                "'{}' is already a type parameter of '{}', so the associated type of that name could "
                "never be named.",
                name_token.value(), struct_node.type_name()
            ));
            return;
        }
    }

    // **reused across passes, never minted twice.** equality on a type parameter is TypeParamDecl*
    // identity, so a second declaration would make pass 2's `Iter` compare unequal to pass 3's and every
    // conformance would report unmet against two identical-looking types. declare_params does the same
    // for the same reason
    AST::TypeParamDecl *decl = owner.find_associated_type(name_token.value());

    if (decl != nullptr && collect_members) {
        refuse(name_token, fmt::format("'{}' is already an associated type of '{}'.", name_token.value(), struct_node.type_name()));
        return;
    }

    Parser::ParsedTypeParam parsed{ name_token, {}, "" };

    if (!Parser::parse_constraint_atoms(payload, parsed, payload.pass != Parser::Pass::t_type_names)) {
        // parse_constraint_atoms has reported
        finish();
        return;
    }

    // **unconstrained is refused.** a type parameter's argument is chosen by a caller who knows the
    // concrete type; an associated type is read by a generic body that knows only the constraint, so an
    // unconstrained one promises nothing at all and constraint_admits would accept anything. this is the
    // reversible direction - loosening later is source-compatible, tightening is not
    if (parsed.constraint.empty()) {
        refuse(name_token, fmt::format(
            "the associated type '{}' needs a constraint - write 'type {} : SomeInterface;'. a body "
            "reading it knows only what the constraint promises, so an unconstrained one would promise "
            "nothing.",
            name_token.value(), name_token.value()
        ));
        return;
    }

    if (decl == nullptr) {
        // the ordinal is passed as 0 and meant to be: ComplexType::add_associated_type is its sole
        // minter, and it continues past the type parameters *and* the associated types already there -
        // a second expression here would only be a worse guess at the same number
        decl = payload.collector.type_params.declare(name_token.value(), 0, name_token);
        owner.add_associated_type(decl);
    }

    // refreshed on every pass, exactly as declare_params refreshes a type parameter's: the type-name
    // pass walks the atoms without resolving them, so the constraint is only real from pass 2 on
    decl->constraint = std::move(parsed.constraint);
    decl->constraint_spelling = std::move(parsed.constraint_spelling);

    if (!cursor.is_type(Token::Type::t_semicolon)) {
        payload.collect_unexpected_token(Token::Type::t_semicolon);
    }

    finish();
}

// reads `: Drawable, contract::iterable<E>` and publishes what it resolves onto the type, modelled on
// publish_implicit_conversion: each refusal declines to *publish*, so ComplexType::conformances() only
// ever holds valid, deduplicated interface types and no reader has to re-filter
//
// the cursor is restored to where it was, so the caller's own walk is unaffected - the clause was
// already skipped past to find the opening brace, and this re-reads it once the type's own parameters
// are in scope
static void parse_conformance_clause(
    Parser::Payload &payload,
    AST::TypeDeclNode &struct_node,
    const Parser::Cursor::Snapshot &clause_start,
    const TokenReference &colon_token
)
{
    auto &cursor = payload.cursor;
    const auto resume = cursor.snapshot();
    cursor.restore(clause_start);

    cursor.skip(); // the colon

    AST::ComplexType &owner = struct_node.complex_type();

    // an interface conforming to an interface is interface *inheritance*, and it is refused rather
    // than half-supported: a requirement set that is the union of others needs the requirements
    // flattened into the vtable in a stable order, which is a layout decision nothing else here makes
    // yet.
    //
    // asked *before* the loop, not inside it: it is a fact about the owner, so it cannot change per
    // entry - tested per entry, `interface A : B, C` reported the same sentence twice, which is what
    // the "reported once, at the clause" this is written for means. nothing is published either way,
    // so there is no second entry worth reading
    if (owner.is_interface_kind() || owner.is_extern_interface_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(colon_token),
            fmt::format(
                "'{}' is an {}, and cannot conform to another one - "
                "declare the requirements it needs directly.",
                struct_node.type_name(),
                AST::type_kind_keyword(owner.kind)
            )
        );

        cursor.restore(resume);
        return;
    }

    while (!cursor.is_done() && !cursor.is_type(Token::Type::t_open_brace)) {
        const TokenReference entry_token = cursor.current();
        AST::TypeNode *entry = Parser::parse_type(payload);

        if (entry == nullptr) {
            // parse_type has reported; skip to the next entry rather than spinning on one bad token
            cursor.skip_until({ Token::Type::t_comma, Token::Type::t_open_brace });
            if (cursor.is_type(Token::Type::t_comma)) {
                cursor.skip();
            }
            continue;
        }

        const AST::ValueType conformance = entry->type;

        if (conformance.has_complex_type()
            && conformance.get_complex_type()->is_extern_interface_kind()) {
            if (owner.kind != AST::ComplexTypeKind::t_struct) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(entry_token),
                    fmt::format(
                        "'{}' cannot conform to the extern interface '{}' - only a `struct` can.",
                        struct_node.type_name(), conformance.get_type_desciption()
                    )
                );
            }
            else {
                bool duplicate = false;
                for (const AST::ValueType &existing : owner.extern_conformances()) {
                    if (existing == conformance) {
                        duplicate = true;
                        break;
                    }
                }

                if (duplicate) {
                    payload.collector.collect_issue<AST::Issue::GenericError>(
                        payload.context.code_ref(entry_token),
                        fmt::format(
                            "'{}' already answers '{}'.",
                            struct_node.type_name(), conformance.get_type_desciption()
                        )
                    );
                }
                else {
                    owner.add_extern_conformance(conformance);
                }
            }

            if (cursor.is_type(Token::Type::t_comma)) {
                cursor.skip();
                continue;
            }

            break;
        }

        // **an enum reads its backing type out of this same clause**, rather than out of a grammar of
        // its own. the two are told apart by what the entry names - an interface is always a declared
        // type, a backing is always a primitive or `string` - so `enum X : int32` and
        // `enum X : contract::describable` and both at once are one walk with one refusal each.
        //
        // asked ahead of the is_interface() test below so a backing does not first read as a
        // conformance that is not an interface, which would be the right refusal for the wrong thing
        if (owner.is_enum_kind() && !conformance.is_interface()) {
            const std::string refusal =
                Parser::enum_backing_refusal(conformance, payload.collector.core_types);

            if (!refusal.empty()) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(entry_token),
                    refusal
                );
                owner.enum_backing_refused = true;
            }
            else if (owner.enum_backing.has_value()) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(entry_token),
                    fmt::format(
                        "'{}' is already backed by '{}' - an enum has one backing type.",
                        struct_node.type_name(), owner.enum_backing->get_type_desciption()
                    )
                );
            }
            else {
                owner.enum_backing = conformance;
            }

            if (cursor.is_type(Token::Type::t_comma)) {
                cursor.skip();
                continue;
            }

            break;
        }

        if (!conformance.is_interface()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(entry_token),
                fmt::format(
                    "'{}' is not an interface, so '{}' cannot conform to it. Only an `interface` may "
                    "appear after ':'.",
                    conformance.get_type_desciption(), struct_node.type_name()
                )
            );
        }
        else {
            // the duplicate check is what makes the published list a set, which is what lets
            // AST::conforms_to be a membership test and the runtime table a plain array - and it is
            // asked *through* conforms_to, so "does this type already conform" has one answer here and
            // at every use site. spelled as a std::find it was a second one, which inheritance would
            // have made diverge the moment the list stopped being flat
            if (AST::conforms_to(&owner, conformance)) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(entry_token),
                    fmt::format(
                        "'{}' already conforms to '{}'.",
                        struct_node.type_name(), conformance.get_type_desciption()
                    )
                );
            }
            else {
                owner.add_conformance(conformance);
            }
        }

        if (cursor.is_type(Token::Type::t_comma)) {
            cursor.skip();
            continue;
        }

        break;
    }

    cursor.restore(resume);
}

// opens a member body, and answers whether there is one to parse here. false means the caller is done
// with this member: either the brace is missing and has been reported, or this is the declaration pass,
// which takes the signature and skips the body whole
//
// the one place that decides where a member body begins, shared by the constructor and destructor arms
// so a change to the recovery or to which pass reads a body cannot reach only one of them
static std::optional<TokenReference> enter_member_body(Parser::Payload &payload, AST::FunctionDeclNode *decl)
{
    if (!payload.expect_token(Token::Type::t_open_brace)) {
        return std::nullopt;
    }

    // answers with the brace rather than a bare yes, because the caller has to hand it to parse_scope:
    // it is the identity of this body block's lexical namespace, and the declaration pass below keys the
    // same block on the same token
    const TokenReference brace = payload.cursor.current();

    if (payload.pass == Parser::Pass::t_declarations) {
        // walked rather than skipped, so a declaration written inside a member body joins its overload
        // set before any call to it is parsed - the body pass is a single linear walk, and a free call
        // that cannot be resolved is reported and *discarded* right there, with nothing left for the
        // fixpoint to retry. a member body would otherwise be the one place a forward reference to a
        // block-local helper failed
        //
        // the same frames the body pass opens, for the same reason parse_funcdecl's descent opens them:
        // the two passes have to read a nested declaration identically, and the receiver reaches this
        // body as an ordinary parameter - so a `function` written in here is a free function, not
        // another member of the owner
        AST::FunctionBodyScope body_scope(payload.context, decl);

        Parser::parse_declaration_surface(payload, brace);
        return std::nullopt;
    }

    payload.cursor.skip(); // skip "{"

    return brace;
}

// closes a member body: the brace, and the scope enter_member_body's caller pushed. reported and left
// unconsumed when the brace is missing, which is what lets the enclosing struct walk recover
static void leave_member_body(Parser::Payload &payload)
{
    if (payload.expect_token(Token::Type::t_close_brace)) {
        payload.cursor.skip(); // skip "}"
    }

    payload.context.pop_scope();
}

// the attributes written ahead of a constructor or a destructor: drained onto the declaration they
// were written for, then handed to the one owner of every marker that has something to say about a
// member. without the drain, an attribute sits on the scope's stack until whatever declaration
// comes next picks it up
//
// both halves are the shared ones - Parser::drain_attributes and Parser::publish_declaration_markers,
// the same two parse_funcdecl calls around its own registration - so no rule about an attribute is
// spelled here
static void publish_member_attributes(
    Parser::Payload &payload,
    AST::FunctionDeclNode *decl,
    AST::TypeDeclNode *struct_node,
    const TokenReference &nametoken
)
{
    Parser::drain_attributes(payload, decl->attributes, AST::AttributeSite::t_function);
    Parser::publish_declaration_markers(payload, decl, struct_node, nametoken);
}

// recognises the copy constructor among a struct's constructors, and reports the two ways of getting
// it wrong. called from parse_constructor as soon as the signature is complete
//
// recognition rather than declaration: `constructor(Foo& $other)` already parses, registers and
// resolves - `Foo($a)` calls it today - so all this does is publish *which* of a type's constructors
// the copy is, for AST::OwnershipPass to reach by type when it inserts an implicit one. that is also
// why the declaration stays in the overload set, unlike a destructor's: the explicit call and the
// implicit copy have to be the same declaration or there are two ways to copy a value
//
// the synthesized field-wise constructor cannot be mistaken for one and needs no flag saying so,
// because it never comes through here. worth being deliberate about: for
// `struct Odd { Odd& $other; }` the two are signature-identical, and the field-wise one copies a
// borrow rather than duplicating anything
static void publish_copy_constructor(
    Parser::Payload &payload,
    AST::TypeDeclNode *struct_node,
    const AST::ValueType &self_value_type,
    AST::FunctionDeclNode *ctor_decl,
    const TokenReference &ctor_token
)
{
    if (AST::is_copy_constructor(ctor_decl, self_value_type)) {
        AST::FunctionDeclNode *existing = struct_node->complex_type().copy_constructor();

        // asked of the *slot* and compared by identity, so the body pass arriving at the node the
        // declaration pass registered is not a redeclaration - register_function's declaration-site
        // claim is what tells those two apart. the same shape parse_destructor uses below
        if (existing == nullptr || existing == ctor_decl) {
            struct_node->complex_type().set_copy_constructor(ctor_decl);
            return;
        }

        // a type has one copy. DuplicateFunctionSignature already covers the identically-shaped
        // second one (types and labels). this arm is the rest: `Foo&` beside `const Foo&`, or two
        // copies that differ only by a label - they are not overloads of anything, and nothing
        // would decide which of them an implicit copy meant
        //
        // and deliberately no skip_declaration_body/return, unlike the destructor's duplicate below.
        // report_bodyless at the end of parse_typedecl iterates *every* constructor, so a body-less
        // one would earn a second, confusing diagnostic; the destructor escapes that because
        // report_bodyless asks only its slot
        if (!AST::signatures_match(existing, ctor_decl)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(ctor_token),
                fmt::format("'{}' already has a copy constructor.", struct_node->type_name())
            );
        }

        return;
    }

    // `Box& $o` inside `struct Box<T>` is *not* the copy constructor and is almost certainly meant to
    // be one. an unqualified name resolves to the template, which is not a type any value has, so the
    // parameter cannot be the borrow of `Box<T>` and the recognition above rightly declines it
    // reported here because the alternative is silence: nothing else would fire until an implicit copy
    // is rejected somewhere else entirely, naming a type the author believes they wrote a copy for
    if (!self_value_type.has_property_layout() || ctor_decl->args.size() != 1) {
        return;
    }

    const AST::ComplexType *self_ct = self_value_type.get_complex_type();
    const AST::ValueType param = ctor_decl->parameter_type(0);

    if (self_ct->template_ref == nullptr || !param.is_pointer() || param.is_nullable()) {
        return;
    }

    if (!param.pointee().has_property_layout() || param.pointee().get_complex_type() != self_ct->template_ref) {
        return;
    }

    payload.collector.collect_issue<AST::Issue::GenericError>(
        payload.context.code_ref(ctor_decl->args[0]->token_varname),
        fmt::format(
            "'{}' names the template rather than a type, so this is not a copy constructor for '{}'. "
            "Write '{}&' to declare one.",
            struct_node->type_name(),
            self_value_type.get_type_desciption(),
            self_value_type.get_type_desciption()
        )
    );
}

// a `constructor(...)` written in a struct body. registered in the declaration pass and given its
// body in the body pass, exactly as parse_funcdecl handles a function: the two passes reconcile on
// the declaration site, and the arguments are rebuilt against whichever pass is running so the
// body's reads bind to declarations from the same pass
static void parse_constructor(
    Parser::Payload &payload,
    AST::TypeDeclNode *struct_node,
    const AST::ValueType &self_value_type,
    Parser::VisibilityPrefix visibility
)
{
    auto &cursor = payload.cursor;
    const std::string doc = Parser::take_pending_doc(payload);
    auto name_token = struct_node->name_token.value();

    // this declaration's site: its own `constructor` keyword, not the struct's name token, which
    // every constructor of the struct shares. see FunctionDeclNode::declaration_site_token()
    auto ctor_token = cursor.current();

    cursor.skip(); // skip "constructor"

    // a constructor has no type parameters of its own. `Box<int32>(5)` names the type; a value
    // is built from the arguments. consume a written `<...>` so the rest of the signature parses
    if (cursor.is_type(Token::Type::t_open_angle)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(cursor.current()),
            "a constructor has no type parameters of its own. the type's are named at the call "
            "('Box<int32>(...)') and a value is built from the arguments"
        );
        (void)Parser::parse_type_param_list(payload);
    }

    if (!payload.expect_token(Token::Type::t_open_paren)) {
        return;
    }

    cursor.skip(); // skip "("

    AST::FunctionDeclNode *ctor_decl = reconciled_member_decl(payload, ctor_token);

    if (ctor_decl == nullptr) {
        ctor_decl = &payload.context.emplace_node<AST::FunctionDeclNode>(name_token, ctor_token);
        ctor_decl->member_kind = AST::MemberKind::t_constructor;
        struct_node->add_constructor(ctor_decl);
    }

    // once the node exists, so an attribute is read against the declaration it was written for -
    // member_kind above is the whole of what publish_implicit_conversion needs to refuse it
    publish_member_attributes(payload, ctor_decl, struct_node, ctor_token);
    ctor_decl->doc_comment = doc;

    // the struct's own namespace: `Foo(...)` has to resolve wherever the type name does, which for a
    // block-local struct is that block and nowhere else
    ctor_decl->ast_namespace = payload.context.current_namespace;

    // **`private constructor(...)` is the owner axis, exactly as on a method**, and it needs no arm of its
    // own anywhere below: a constructor is a FunctionDeclNode whose call site is an ordinary
    // FunctionCallExprNode, so the one check on a settled call already covers it. what it *does* need is
    // AST::enclosing_type_of on both sides of that check rather than `owner_type`, a constructor carrying
    // a null owner - which is the whole reason that function exists
    ctor_decl->visibility = visibility.value;
    ctor_decl->declared_in = AST::origin_at(payload.context);

    // the struct's parameters inherited. install_type_parameters shares the struct's T rather than
    // copying it, so one substitution binds the T the return type Foo<T> mentions. parsed is empty:
    // a constructor has no own parameters, and the inherited ones were already resolved on the type
    AST::TypeParamScope type_param_scope = Parser::install_type_parameters(payload, *ctor_decl, {}, struct_node->type_parameters());

    // the return type is the one thing *not* rebuilt per pass: it is the struct's interned self type,
    // so the second pass would only emplace a node equal to the one already here
    if (ctor_decl->return_type == nullptr) {
        ctor_decl->return_type = &payload.context.emplace_node<AST::TypeNode>(self_value_type);
    }

    // ctor argument + body scope
    auto &ctor_scope = payload.context.emplace_node<AST::ScopeNode>();

    std::vector<AST::VarDeclNode *> rebuilt;
    if (!parse_parameter_list(
        payload,
        rebuilt,
        ctor_scope,
        name_token,
        Parser::ParameterListOptions { .kind = Parser::ParameterListKind::t_constructor }
    )) {
        ctor_decl->replace_args(std::move(rebuilt));
        return;
    }

    ctor_decl->replace_args(std::move(rebuilt));

    // the signature is complete, so this is the earliest point the declaration can join its overload
    // set. registering in both passes is intentional and cheap: the declaration pass makes the
    // constructor visible to a `Foo(...)` written above it or in another file - which is the whole
    // reason it happens here rather than in the body pass - and the body pass finds its own
    // declaration site already claimed and carries on with the same node
    //
    // reported at the `constructor` keyword rather than at the struct's name, so two constructors of
    // one struct do not both point at the same place
    payload.collector.functions.register_function(
        payload.collector,
        payload.context.code_ref(ctor_token),
        ctor_decl
    );

    // after the registration, not instead of it: a copy constructor is a name a call site may spell,
    // so it joins the overload set exactly as any other constructor does and the slot only records
    // which one it is. both passes reach this and both compute the same answer, since the parameter
    // list above was rebuilt identically
    publish_copy_constructor(payload, struct_node, self_value_type, ctor_decl, ctor_token);

    AST::publish_constructor_promotions(
        payload.context.module,
        *struct_node,
        *ctor_decl,
        payload.collector
    );

    const auto ctor_brace = enter_member_body(payload, ctor_decl);
    if (!ctor_brace.has_value()) {
        return;
    }

    // predeclare "$this" so member access works in the body. a body-local of *value* type, unlike a
    // method's `$this`, which is a borrow parameter - a constructor hands back a new instance
    auto &this_vardecl = AST::declare_constructor_this(
        payload.context.module,
        *ctor_decl->return_type,
        name_token
    );
    this_vardecl.declaring_function = ctor_decl;

    // the parameters' frame is where this constructor ends: a name resolved past it belongs to
    // another function's storage - see ScopeNode::lookup_variable
    ctor_scope.is_function_boundary = true;

    // pushed under the body, so a parameter read in the body resolves through the scope's parent
    payload.context.push_scope(ctor_scope);

    {
        // same as a function body: a `return` inside the ctor fits the ctor's return type
        AST::ReturnTypeScope return_scope(payload.context, ctor_decl->return_type);

        // `$this` is a body-local here, so the body is no longer inside a struct declaration - a
        // `function` written in it is a scoped free function, exactly as in a method body
        AST::FunctionBodyScope body_scope(payload.context, ctor_decl);

        // and `$this` is fresh storage for as long as this body lasts, so a write to one of its
        // fields is that field's first write - see Context::ctor_this_ptr. *after* the frame above,
        // which clears it: this body has one, the declarations nested in it do not
        AST::ConstructorScope ctor_this_scope(payload.context, &this_vardecl);

        // the body opens with an implicit `Foo $this;`, exactly as the synthesized constructor
        // below does. handed to parse_scope rather than appended once the body is parsed for one reason
        // this site owns and one it does not: a statement in the body reads `$this` by name and a name is
        // resolved as it is parsed - and it also has to precede the statements that write through it,
        // which is AST::declare_constructor_this's rule rather than this parser's
        ctor_decl->body = &parse_scope(payload, ctor_brace, { &this_vardecl });
    }

    leave_member_body(payload);

    // and the implicit `return $this` that ends it, on the same terms as the two synthesized
    // constructors - see AST::close_constructor_body, which owns when one is owed. property defaults
    // are prepended later, once every constructor of this type has a body - AST::prepend_property_defaults
    AST::close_constructor_body(payload.context.module, *ctor_decl, this_vardecl);

    payload.context.declaration_scope().add_funcdecl(*ctor_decl);
}

// a `destructor()` written in a struct body. shaped like a *method*, not like a constructor: the
// receiver is the borrow `Foo&` so the body mutates the caller's storage, the return type is void,
// and it registers on the type rather than in a namespace overload set - which is also what keeps a
// `destructor` out of every diagnostic about a name nobody declared
//
// the two-pass reconciliation is the constructor's, keyed on the `destructor` keyword token. that
// token is both the declaration site *and* the name token, so `func_name()` is "destructor" and the
// mangled name reads `_MBuffer_destructorZ...` - unambiguous because `destructor` is a keyword and
// no user member can be spelled it
//
// nobody ever writes a call to one. it is reached only by the drop calls AST::OwnershipPass inserts,
// which look it up through AST::find_destructor
static void parse_destructor(
    Parser::Payload &payload,
    AST::TypeDeclNode *struct_node,
    AST::TypeNode *self_type_node
)
{
    auto &cursor = payload.cursor;
    const std::string doc = Parser::take_pending_doc(payload);

    auto dtor_token = cursor.current();

    cursor.skip(); // skip "destructor"

    if (!payload.expect_token(Token::Type::t_open_paren)) {
        return;
    }

    cursor.skip(); // skip "("

    AST::FunctionDeclNode *dtor_decl = reconciled_member_decl(payload, dtor_token);

    if (dtor_decl == nullptr) {
        dtor_decl = &payload.context.emplace_node<AST::FunctionDeclNode>(dtor_token);
        dtor_decl->member_kind = AST::MemberKind::t_destructor;
    }

    // the `destructor` keyword is both the declaration site and the name token, so it is what a
    // refused attribute locates against too
    publish_member_attributes(payload, dtor_decl, struct_node, dtor_token);
    dtor_decl->doc_comment = doc;

    dtor_decl->ast_namespace = payload.context.current_namespace;
    dtor_decl->owner_type = &struct_node->complex_type();

    // shares the struct's parameter declarations rather than declaring its own, exactly as a method
    // does: the receiver's type is the struct's self-application `Foo<T>&`, so a substitution built
    // from this list has to bind the very same T that type mentions. every one of them is inherited -
    // a destructor has no type parameters of its own to spell, and no call site to spell them at
    dtor_decl->type_parameters = struct_node->type_parameters();
    dtor_decl->inherited_type_param_count = dtor_decl->type_parameters.size();

    // returns nothing, and there is no `: type` to read - built once, since a second pass would only
    // emplace a node equal to the one already here
    if (dtor_decl->return_type == nullptr) {
        dtor_decl->return_type = &payload.context.emplace_node<AST::TypeNode>(AST::ValueType::make_void());
    }

    // receiver + body scope
    auto &dtor_scope = payload.context.emplace_node<AST::ScopeNode>();

    std::vector<AST::VarDeclNode *> rebuilt;
    Parser::push_receiver_param(payload, rebuilt, dtor_scope, self_type_node, dtor_token);

    // parsed rather than required-empty so a parameter list gets a located error naming what is
    // wrong, instead of "unexpected token" at whatever the first parameter happens to start with
    // the receiver is already in `rebuilt`, so anything beyond it is the user's
    if (!parse_parameter_list(payload, rebuilt, dtor_scope, dtor_token)) {
        dtor_decl->replace_args(std::move(rebuilt));
        return;
    }

    const size_t implicit = dtor_decl->implicit_arg_count();

    if (rebuilt.size() > implicit) {
        payload.collector.collect_issue<AST::Issue::DestructorHasParameters>(
            payload.context.code_ref(dtor_token),
            fmt::format("A destructor takes no parameters - '{}' declares {}.", struct_node->type_name(), rebuilt.size() - implicit)
        );

        // the extra parameters are dropped rather than carried: nothing ever passes an argument to a
        // destructor, so a signature that declares one would fail at the drop site instead of here
        rebuilt.resize(implicit);
    }

    dtor_decl->replace_args(std::move(rebuilt));

    // a declared return type is rejected outright rather than checked against void. `destructor() :
    // void` reads as though the colon were meaningful, and it never is
    if (cursor.is_type(Token::Type::t_colon)) {
        payload.collector.collect_issue<AST::Issue::DestructorHasReturnType>(
            payload.context.code_ref(dtor_token),
            "A destructor returns nothing - drop the ': type'."
        );
        cursor.skip(); // the colon
        if (can_parse_type(payload)) {
            parse_type(payload);
        }
    }

    // a struct has at most one. asked before registering, and asked of the *slot* rather than of the
    // pass, so the body pass coming back around to the declaration pass's node is not a redeclaration -
    // register_destructor's declaration-site claim is what tells those two apart. reported at the
    // second `destructor` keyword, so the two do not both point at the same place
    AST::FunctionDeclNode *existing = struct_node->complex_type().destructor();

    if (existing != nullptr && existing != dtor_decl) {
        payload.collector.collect_issue<AST::Issue::DuplicateDestructor>(
            payload.context.code_ref(dtor_token),
            fmt::format("'{}' already has a destructor.", struct_node->type_name())
        );

        Parser::skip_declaration_body(payload);
        return;
    }

    // registering in both passes is intentional: the declaration pass makes the destructor reachable
    // by a drop site anywhere in the program, and the body pass finds its own site already claimed
    payload.collector.functions.register_destructor(
        payload.collector,
        payload.context.code_ref(dtor_token),
        dtor_decl,
        struct_node->complex_type()
    );

    const auto dtor_brace = enter_member_body(payload, dtor_decl);
    if (!dtor_brace.has_value()) {
        return;
    }

    // the receiver's frame is where this destructor ends - see ScopeNode::lookup_variable
    dtor_scope.is_function_boundary = true;

    // pushed so the receiver resolves through the scope's parent, as in a method body
    payload.context.push_scope(dtor_scope);

    {
        AST::ReturnTypeScope return_scope(payload.context, dtor_decl->return_type);

        // the receiver reaches the body as an ordinary parameter, so the body is no longer inside a
        // struct declaration - same reason parse_funcdecl clears it
        AST::FunctionBodyScope body_scope(payload.context, dtor_decl);

        dtor_decl->body = &parse_scope(payload, dtor_brace);
    }

    leave_member_body(payload);

    // codegen emits a body only for the declarations in the file root's children
    payload.context.declaration_scope().add_funcdecl(*dtor_decl);
}

// `init { }` in a type body. a method with receiver `T&`, no extra parameters, not in any
// overload set. the name token is the unspellable `$init` so a user method named `init` is a
// different symbol. two-pass reconciliation is the destructor's, keyed on the `init` identifier
static void parse_init(
    Parser::Payload &payload,
    AST::TypeDeclNode *struct_node,
    AST::TypeNode *self_type_node
)
{
    auto &cursor = payload.cursor;
    const std::string doc = Parser::take_pending_doc(payload);
    const TokenReference init_token = cursor.current();

    cursor.skip(); // skip "init"

    if (cursor.is_type(Token::Type::t_open_paren)) {
        payload.collector.collect_issue<AST::Issue::InitHasParameterList>(
            payload.context.code_ref(cursor.current()),
            "init takes no parameter list - write 'init { ... }'."
        );
        cursor.skip();
        cursor.skip_until({ Token::Type::t_close_paren, Token::Type::t_open_brace });
        if (cursor.is_type(Token::Type::t_close_paren)) {
            cursor.skip();
        }
    }

    if (cursor.is_type(Token::Type::t_colon)) {
        payload.collector.collect_issue<AST::Issue::InitHasReturnType>(
            payload.context.code_ref(cursor.current()),
            "init returns nothing - drop the ': type'."
        );
        cursor.skip();
        if (can_parse_type(payload)) {
            parse_type(payload);
        }
    }

    AST::FunctionDeclNode *init_decl = reconciled_member_decl(payload, init_token);

    if (init_decl == nullptr) {
        auto name_token = payload.context.make_virtual_token(
            "$init",
            Token::Type::t_identifier,
            init_token
        );
        init_decl = &payload.context.emplace_node<AST::FunctionDeclNode>(name_token, init_token);
        init_decl->member_kind = AST::MemberKind::t_init;
    }

    publish_member_attributes(payload, init_decl, struct_node, init_token);
    init_decl->doc_comment = doc;

    init_decl->declared_in = AST::origin_at(payload.context);
    init_decl->ast_namespace = payload.context.current_namespace;
    init_decl->owner_type = &struct_node->complex_type();
    init_decl->type_parameters = struct_node->type_parameters();
    init_decl->inherited_type_param_count = init_decl->type_parameters.size();

    if (init_decl->return_type == nullptr) {
        init_decl->return_type = &payload.context.emplace_node<AST::TypeNode>(AST::ValueType::make_void());
    }

    auto &init_scope = payload.context.emplace_node<AST::ScopeNode>();
    std::vector<AST::VarDeclNode *> rebuilt;
    Parser::push_receiver_param(payload, rebuilt, init_scope, self_type_node, init_token);
    init_decl->replace_args(std::move(rebuilt));

    AST::FunctionDeclNode *existing = struct_node->complex_type().type_init();

    if (existing != nullptr && existing != init_decl) {
        payload.collector.collect_issue<AST::Issue::DuplicateInit>(
            payload.context.code_ref(init_token),
            fmt::format("'{}' already has an init.", struct_node->type_name())
        );
        Parser::skip_declaration_body(payload);
        return;
    }

    payload.collector.functions.register_type_init(
        payload.collector,
        payload.context.code_ref(init_token),
        init_decl,
        struct_node->complex_type()
    );

    const auto init_brace = enter_member_body(payload, init_decl);
    if (!init_brace.has_value()) {
        return;
    }

    init_scope.is_function_boundary = true;
    payload.context.push_scope(init_scope);

    {
        AST::ReturnTypeScope return_scope(payload.context, init_decl->return_type);
        AST::FunctionBodyScope body_scope(payload.context, init_decl);
        // so `$this->hash =` is that field's initialization, including of a `const` property
        AST::ConstructorScope ctor_this_scope(payload.context, init_decl->args[0]);

        init_decl->body = &parse_scope(payload, init_brace);
    }

    leave_member_body(payload);

    payload.context.declaration_scope().add_funcdecl(*init_decl);
}

// `#[echoc::core: string]` - the stdlib telling the compiler which declared type this is. bound in both the
// declaration and the body pass; re-binding the same node is how the two reconcile, and a *different*
// node is a second declaration of one core type, which is reported.
//
// its own function, with guard clauses, rather than four nested levels inside parse_typedecl: reading
// an attribute off a declaration is not parsing a type body, and the sibling readers in FuncDeclParser
// are already shaped this way
static void bind_core_type_attribute(Parser::Payload &payload, AST::TypeDeclNode *struct_node)
{
    const std::string core_name(AST::compiler_attribute::core);
    auto *core_attr = struct_node->attributes.get_first(core_name);
    if (core_attr == nullptr) {
        return;
    }

    // a **name**, not a string: the set AST::core_type_kind_for accepts is closed, and a closed
    // vocabulary is spelled bare wherever it appears inside a `#[...]`
    Parser::read_attribute_value(payload, core_attr, core_name, [&](AST::AttributeReader &reader, const AST::AttributeValue &written) {
        std::optional<std::string> value = reader.name(written);

        if (!value.has_value()) {
            return value;
        }

        std::optional<AST::CoreTypeKind> kind = AST::core_type_kind_for(value.value());

        if (!kind.has_value()) {
            reader.refuse(written.span, fmt::format("Unknown core type '{}'.", value.value()));
            return value;
        }

        if (auto *bound = payload.collector.core_types.declaration(kind.value());
            bound != nullptr && bound != struct_node) {
            reader.refuse(written.span, fmt::format(
                "The core type '{}' is already declared as '{}'.",
                value.value(), bound->namespaced_type_name()
            ));
            return value;
        }

        payload.collector.core_types.bind(kind.value(), struct_node);
        return value;
    });
}

// `#[unique]` - exactly one value may name this type's storage, so it is moved and never copied.
//
// shaped like bind_core_type_attribute above, and refusing at the *declaration* for the reason
// Parser::publish_implicit_conversion refuses seven shapes there: the flag only ever holds a claim
// that means something, so nothing downstream needs an arm for a claim that does not
static void bind_unique_attribute(Parser::Payload &payload, AST::TypeDeclNode *struct_node)
{
    auto *unique_attr = struct_node->attributes.get_first("unique");
    if (unique_attr == nullptr) {
        return;
    }

    auto &complex = struct_node->complex_type();

    // an incomplete type has no storage Echo accounts for, so there is nothing for one value to own
    if (complex.is_opaque_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(unique_attr->attribute_tokens),
            "'#[unique]' cannot be written on an incomplete type. An incomplete type has no "
            "storage Echo accounts for, so there is nothing for one value to own."
        );
        return;
    }

    // a class is already exactly one object however many handles name it, and a copy of a handle is
    // one more reference rather than one more object - so there is nothing here for uniqueness to
    // add, and a refusal to copy would refuse the retain that makes classes work at all
    if (complex.is_class_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(unique_attr->attribute_tokens),
            "'#[unique]' cannot be written on a class. A class is already one object, and copying a "
            "handle to it is one more reference rather than a second object."
        );
        return;
    }

    // an Echo interface stores nothing; an extern interface is a bound table of
    // C pointers, not storage one value can own exclusively
    if (complex.is_extern_interface_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(unique_attr->attribute_tokens),
            "'#[unique]' cannot be written on an extern interface. An extern interface is a bound "
            "table of C function pointers, not storage one value can own exclusively."
        );
        return;
    }

    if (complex.is_interface_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(unique_attr->attribute_tokens),
            "'#[unique]' cannot be written on an interface. An interface declares requirements and "
            "stores nothing, so there is no storage for one value to own."
        );
        return;
    }

    complex.is_unique = true;
}

// `#[atomic]` - this class's reference count is an atomic RMW, so a handle may be retained and
// released on more than one thread. the contents are not covered
//
// shaped like bind_unique_attribute above, and refusing at the *declaration* for the same
// reason: the flag only ever holds a claim that means something
static void bind_atomic_attribute(Parser::Payload &payload, AST::TypeDeclNode *struct_node)
{
    auto *atomic_attr = struct_node->attributes.get_first("atomic");
    if (atomic_attr == nullptr) {
        return;
    }

    auto &complex = struct_node->complex_type();

    // an incomplete type has no reference count - it is a name, not an object
    if (complex.is_opaque_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(atomic_attr->attribute_tokens),
            "'#[atomic]' cannot be written on an incomplete type. An incomplete type has no "
            "reference count."
        );
        return;
    }

    if (complex.is_extern_interface_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(atomic_attr->attribute_tokens),
            "'#[atomic]' cannot be written on an extern interface. An extern interface is a bound "
            "table of C function pointers, so there is no reference count to make atomic."
        );
        return;
    }

    // an interface declares requirements and has no layout, so there is no count to make atomic
    if (complex.is_interface_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(atomic_attr->attribute_tokens),
            "'#[atomic]' cannot be written on an interface. An interface declares requirements "
            "and has no layout, so there is no count to make atomic."
        );
        return;
    }

    // a struct (or an enum) has no reference count - it is copied, and each copy is one thread's own
    if (!complex.is_class_kind()) {
        const char *keyword = AST::type_kind_keyword(complex.kind);
        const char *article = complex.is_enum_kind() ? "an" : "a";
        const char *Article = complex.is_enum_kind() ? "An" : "A";

        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(atomic_attr->attribute_tokens),
            fmt::format(
                "'#[atomic]' cannot be written on {} {}. {} {} has no reference count - it is "
                "copied, and each copy is one thread's own.",
                article, keyword, Article, keyword
            )
        );
        return;
    }

    complex.is_atomic = true;
}

bool Parser::refuse_type_in_generic_body(Payload &payload, const TokenReference &name_token)
{
    // a `struct` written inside a `{ }` block where a type parameter is visible is refused, the
    // third case of the rule parse_funcdecl already applies to a nested `function` and
    // parse_closure to a closure - same predicate, same reason: `T` resolves through the
    // type-param scope stack and would make this declaration depend on a substitution nothing
    // hands it. A type is the case where that would be *silent* rather than a link error,
    // because there is nowhere for the substituted layout to come from:
    // TypeRegistry::get_or_create_instantiation interns one ComplexType per (template, args)
    // and this declaration is no template, so a monomorphizer clone that minted a second layout
    // of its own would be one type wearing two - struct equality is ComplexType* identity
    if (payload.context.current_namespace == nullptr
        || !payload.context.current_namespace->is_lexical()
        || !payload.context.has_visible_type_params()) {
        return false;
    }

    payload.collector.collect_issue<AST::Issue::GenericError>(
        payload.context.code_ref(name_token),
        fmt::format(
            "'{}' cannot be declared inside a generic function's body - it has no access to the "
            "enclosing type parameters. Declare it at file scope instead.",
            name_token.value()
        )
    );
    return true;
}

// `#[frozen]`: this type's layout is promised to every program built against it. a struct, a class or
// an enum: the three whose layout a program could bake in
static void bind_frozen_attribute(Parser::Payload &payload, AST::TypeDeclNode *node)
{
    auto *frozen_attr = node->attributes.get_first("frozen");
    if (frozen_attr == nullptr) {
        return;
    }

    auto &complex = node->complex_type();

    if (complex.is_interface_kind() || complex.is_extern_interface_kind() || complex.is_opaque_kind()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(frozen_attr->attribute_tokens),
            fmt::format(
                "'#[frozen]' cannot be written on this {}. It promises a layout, and only a struct, a class "
                "or an enum has one a program could rely on.",
                AST::type_kind_keyword(complex.kind)
            )
        );
        return;
    }

    complex.is_frozen = true;
}

static void bind_spi_attribute(AST::TypeDeclNode *node)
{
    if (node->attributes.get_first("spi") != nullptr) {
        node->complex_type().is_spi = true;
    }
}

static void bind_available_attribute(Parser::Payload &payload, AST::TypeDeclNode *node)
{
    if (auto *available_attr = node->attributes.get_first("available")) {
        if (std::optional<AST::FrameworkVersion> since = Parser::read_available_attribute(payload, available_attr)) {
            node->complex_type().available_since = std::move(*since);
        }
    }
}

void Parser::bind_type_decl_attributes(Payload &payload, AST::TypeDeclNode &node)
{
    bind_core_type_attribute(payload, &node);
    bind_unique_attribute(payload, &node);
    bind_atomic_attribute(payload, &node);
    bind_frozen_attribute(payload, &node);
    bind_spi_attribute(&node);
    bind_available_attribute(payload, &node);
}

AST::TypeDeclNode *Parser::parse_typedecl(Payload &payload)
{
    auto &cursor = payload.cursor;
    const std::string doc = Parser::take_pending_doc(payload);
    const bool declarations_only = payload.pass == Pass::t_declarations;

    if (!starts_typedecl(cursor)) {
        payload.collect_unexpected_token(Token::Type::t_struct);
        cursor.try_skip_to_next_statement();
        return nullptr;
    }

    const AST::ComplexTypeKind kind = consume_typedecl_keyword(cursor);

    if (!payload.expect_token(Token::Type::t_identifier)) {
        return nullptr;
    }

    // fetch the struct name and skip it
    auto name_token = cursor.current();
    cursor.skip();

    // optional generic type parameters: struct Foo<T, U> { ... }
    std::vector<ParsedTypeParam> parsed_type_params = parse_type_param_list(payload);

    if (kind == AST::ComplexTypeKind::t_extern_interface && !parsed_type_params.empty()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(name_token),
            fmt::format(
                "'{}' is an extern interface, so it cannot have type parameters.",
                name_token.value()
            )
        );
        parsed_type_params.clear();
    }

    // the conformance clause - `struct Point : Comparable<Point>, Hashable`. read here so the cursor is
    // right in every pass, and *resolved* only in the two later ones: an interface may be declared
    // further down or in another file, and a conformance may be a generic application, which needs the
    // type grammar. the type-name pass walks these tokens through its own loop and never gets here
    //
    // the tokens are read before the type parameters are declared below, so they are re-read after the
    // TypeParamScope is open - `: contract::iterable<E>` mentions this type's own E
    const std::optional<TokenReference> conformance_token =
        cursor.is_type(Token::Type::t_colon) ? std::optional(cursor.current()) : std::nullopt;
    const auto conformance_snapshot = cursor.snapshot();

    if (conformance_token.has_value()) {
        cursor.skip_until({ Token::Type::t_open_brace });
    }

    // next token needs to be an open brace
    if (!payload.expect_token(Token::Type::t_open_brace)) {
        return nullptr;
    }

    cursor.skip(); // skip the open brace

    // the struct this declaration is written inside, if any - which is what makes it a *member* type.
    // the same field that makes a `function` in this position a method, asked one line differently, so
    // the two can never disagree about where the walk is. a `struct` in a *method* body reads null
    // here - AST::FunctionBodyScope clears the receiver - so it is a block-local type of that body and
    // not a member of the enclosing struct, which is what the lexical namespace below then scopes it to
    AST::TypeDeclNode *owner_node = payload.context.self_struct_ptr;

    // asked here, before MemberTypeScope is opened and before the node is found or created, so the
    // refusal mutates nothing on the way out. it cannot double-report with the generic *owner* refusal
    // below: a member type's namespace comes from MemberTypeScope, which is a written namespace and so
    // never lexical. Parser::refuse_type_in_generic_body is the sentence, shared with an incomplete
    // type written in the same place
    if (Parser::refuse_type_in_generic_body(payload, name_token)) {
        // the attributes staged ahead of this declaration are still owed a drain - an undrained one
        // attaches itself to whatever declaration comes next, which is the bug the drain below records
        Parser::discard_attributes(payload);

        // the open brace is already consumed, and this is brace-depth aware and eats the closing one,
        // so the cursor lands exactly where the normal close-brace exit leaves it
        cursor.skip_till_end_of_scope();
        return nullptr;
    }

    // a nested type's *declarations* - its constructors and methods - belong to a namespace named after
    // the owner, so `A::Inner(1)` resolves and a bare `Inner(1)` does not. opened before the node is
    // namespaced below, and held for the whole body, so everything the walk registers lands there.
    // optional because the guard is only owed when there is an owner, and it is not movable
    std::optional<AST::MemberTypeScope> member_type_scope;
    if (owner_node != nullptr) {
        member_type_scope.emplace(payload.context, payload.collector.namespaces, owner_node->complex_type());
    }

    // try to find the predeclared struct node. a nested type is in no namespace, so it is reached
    // through its owner instead - parse_type_names put it there, over every file, before this pass
    AST::TypeDeclNode *struct_node = nullptr;

    if (owner_node != nullptr) {
        struct_node = owner_node->complex_type().find_member_type_decl(name_token.value());
    }
    // the *exact* namespace this declaration is written in, never an outward walk: a `struct P` in a
    // block where a file-scope `P` exists shadows it rather than redeclaring it, exactly as two written
    // namespaces may each hold a `Foo`
    else if (auto *structsymbol = payload.collector.namespaces.find_symbol(
        name_token.value(),
        *payload.context.current_namespace
    )) {
        if (structsymbol->node.has_type<AST::TypeAliasDeclNode>()) {
            payload.collector.collect_issue<AST::Issue::TypeRedeclaration>(
                payload.context.code_ref(name_token),
                name_token.value(),
                structsymbol->declaration_token().value()
            );
            cursor.skip_till_end_of_scope();
            return nullptr;
        }

        // we found a name matching symbol
        struct_node = structsymbol->node.get_ptr<AST::TypeDeclNode>();
    }

    // a name-matching symbol declared at some *other* token is a second `struct Foo` in one
    // namespace, not this pass reconciling with the declaration the symbol was made from - that case
    // matches the site. everything below here mutates the node the other declaration owns: its type
    // parameters, add_typedecl, the member walk, and a synthesized constructor that add_funcdecl
    // would push into the file root a second time (codegen then emits two bodies onto one
    // llvm::Function). so this has to return before any of it. the body is skipped rather than
    // parsed-and-discarded the way a second pass over the same struct discards it, because parsing it
    // would register its methods and constructors onto the first struct under their own
    // declaration-site keys
    if (struct_node != nullptr && !struct_node->is_declared_at(name_token)) {
        payload.collector.collect_issue<AST::Issue::TypeRedeclaration>(
            payload.context.code_ref(name_token),
            struct_node->type_name(),
            struct_node->declaration_site_token()
        );

        // the open brace is already consumed, and this is brace-depth aware and eats the closing one,
        // so the cursor lands exactly where the normal close-brace exit leaves it
        cursor.skip_till_end_of_scope();
        return nullptr;
    }

    // still no struct we create it
    if (!struct_node) {
        struct_node = &payload.context.emplace_node<AST::TypeDeclNode>(name_token, kind);

        // parse_type_names normally got here first, over every file, which is what makes a nested type
        // nameable from anywhere in its owner. reaching this with an owner means it did not - a struct
        // nested two levels deep, say - so register it now rather than leaving a type only this pass
        // can see
        if (owner_node != nullptr) {
            owner_node->complex_type().add_member_type(name_token.value(), struct_node);
        }
    }

    // create the struct node
    struct_node->set_namespace(payload.context.current_namespace);

    // **the declaration publishes its own name**, rather than relying on parse_type_names having done
    // it. at file scope that pass got here first and this is the same node under the same name, so this
    // is a no-op; a type written in a block is one it deliberately leaves alone, because only this pass
    // knows the block's lexical namespace. not gated on which of the two it is: one unconditional call
    // is a rule with one owner, where "unless the earlier pass did it" is two rules that can drift
    //
    // a nested type is in no namespace - it is reached through its owner - so it publishes nothing
    if (owner_node == nullptr) {
        Parser::publish_type_symbol(payload, *payload.context.current_namespace, *struct_node);
    }

    // the attributes written ahead of the declaration, through the same drain a function uses - an
    // undrained attribute attaches itself to whatever declaration comes next, and this site is the
    // half of the bug that would pick up a method's `#[implicit]`
    Parser::drain_attributes(payload, struct_node->attributes, AST::AttributeSite::t_type);
    struct_node->doc_comment = doc;

    Parser::bind_type_decl_attributes(payload, *struct_node);

    if (owner_node != nullptr) {
        // part of the nested type's identity - see ComplexType::owner_type. set here rather than at
        // the two registration sites so it cannot be forgotten at one of them
        struct_node->complex_type().owner_type = &owner_node->complex_type();

        // a nested type of a *generic* owner would need one layout per instantiation the moment it
        // mentions the owner's `T`, and TypeRegistry::get_or_create_instantiation has no template to
        // mint one from - the nested declaration is not itself generic. the
        // template_or_self redirect hands every instantiation the template's single nested type, which
        // is the right answer only while that cannot happen - so refuse the whole case rather than
        // ship one that miscompiles as soon as the type is actually useful
        if (owner_node->is_generic()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(name_token),
                fmt::format(
                    "'{}' is declared inside the generic type '{}', which is not supported yet - "
                    "declare it alongside its owner instead.",
                    name_token.value(), owner_node->type_name()
                )
            );
        }
    }

    // declare the generic type parameters (idempotent across the parse passes) and, when the struct
    // is generic, make them resolvable while parsing its property types. `T : Cmp<T>` names T,
    // which the scope this opens is what makes resolvable. the conformance clause below re-reads
    // for the same reason; this is that re-read for the parameter list
    AST::TypeParamScope type_param_scope = Parser::install_type_parameters(payload, struct_node->complex_type(), parsed_type_params);

    // only the first pass to walk this body keeps what it parsed - see TypeDeclNode's
    // members_collected(). the second walks the same code, rather than skipping to each member's end,
    // for two reasons: the two cannot then disagree about where a member ends, and re-reading a
    // property type calls TypeRegistry::get_or_create_instantiation again, which is what *refreshes*
    // a generic application interned during the declaration pass before its template had properties
    // (the stale-instance path in get_or_create_instantiation). the re-read's own VarDeclNode is
    // discarded; the refresh is a side effect on the registry, which is global
    //
    // hoisted above the body walk because the conformance clause is kept under the very same rule: it
    // is written once and both later passes read it, so appending twice would double the list
    const bool collect_members = !struct_node->members_collected();

    // the conformance clause, now that this type's own parameters resolve - `struct Bag<E> :
    // contract::iterable<E>` names E
    if (conformance_token.has_value() && collect_members) {
        parse_conformance_clause(payload, *struct_node, conformance_snapshot, conformance_token.value());
    }

    // **`__tag` is appended here and nowhere else**, which is what makes it property 0: after the
    // clause, because an integer backing decides its type, and before the member loop, because every
    // payload property a case appends has to land behind it. gated on collect_members with the
    // conformances above and for their reason - the body pass walks this same code
    if (struct_node->complex_type().is_enum_kind() && collect_members) {
        Parser::declare_enum_tag(payload, struct_node);
    }

    // the struct as seen from inside its own body: the plain struct for a non-generic one, or the
    // self-application Foo<T...> for a generic one. giving a constructor generic type parameters +
    // this return type lets the monomorphizer instantiate it alongside Foo<int>, and a method's
    // receiver is the borrow of the same thing - so the substitution a call site builds binds the
    // very T that both mention
    AST::ValueType self_value_type = struct_node->value_type();
    if (struct_node->is_generic()) {
        auto *template_ct = self_value_type.get_complex_type();
        std::vector<AST::ValueType> self_args;
        for (const auto *param : template_ct->type_parameters) {
            self_args.push_back(AST::ValueType::make_type_param(param));
        }
        // make_complex, not make_struct: the instance carries the template's storage class, so a
        // generic *class* self-applies to a class type rather than tripping make_struct's assert
        self_value_type = AST::ValueType::make_complex(
            payload.collector.type_registry.get_or_create_instantiation(template_ct, self_args)
        );
    }

    // the receiver type every method of this struct shares: the non-nullable borrow `Foo&`. a
    // borrow rather than a value so a method reads and writes the caller's storage, and so the
    // receiver reaches the callee as an address the way any other borrow parameter does
    auto &self_type_node = payload.context.emplace_node<AST::TypeNode>(
        AST::ValueType::make_pointer(self_value_type, false)
    );

    // and the one a `const function` shares: `const Foo&`, the const on the *pointee*, which is
    // what makes a method that only reads reachable from a const value. built here beside the
    // mutable one so both are minted once per body and every method of the struct shares whichever
    // it asked for - and `const` on the pointee rather than on the borrow is the same shape
    // parse_value_type produces for a written `const Foo&`, so the two spellings are one type
    auto &self_const_type_node = payload.context.emplace_node<AST::TypeNode>(
        AST::ValueType::make_pointer(AST::ValueType::make_const(self_value_type), false)
    );

    // makes a `function` in this body parse as a method: parse_funcdecl reads the struct off the
    // context to bind `$this`, prefix the owner's type parameters and register on the type. it opens
    // a null frame of its own around each body, so nothing nested inherits the receiver. both passes
    // reach a method, so both need it
    // an extern interface's requirements are all const: the binding is a value
    // the host holds, and a call through it never writes the table
    AST::TypeNode *receiver_type = kind == AST::ComplexTypeKind::t_extern_interface
        ? &self_const_type_node
        : &self_type_node;
    AST::SelfScope self_scope(payload.context, struct_node, receiver_type, &self_const_type_node);

    // add the struct to the current scope, which is the list --print-ast walks. the body pass only:
    // the declaration pass has no file root, and a name is already resolvable without this because
    // parse_type_names pushed it as a namespace symbol - which is also what lets a struct be
    // recursive, and what lets a property name a struct declared further down
    if (!declarations_only) {
        payload.context.scope().add_typedecl(*struct_node);
    }

    // create an empty base scope for the properties to sit in
    auto &structscope = payload.context.emplace_node<AST::ScopeNode>();

    // two requirement bodies, two flags. an Echo interface admits a `function`
    // or `operator` signature and has no layout. an extern interface admits a
    // `function` signature only - its layout is compiler-owned slots. associated
    // types are a regular interface's
    const bool holds_echo_requirements = struct_node->complex_type().is_interface_kind();
    const bool holds_extern_requirements = struct_node->complex_type().is_extern_interface_kind();
    const bool holds_any_requirements = holds_echo_requirements || holds_extern_requirements;
    const bool declares_associated_types = holds_echo_requirements;

    // **an enum body refuses the same shapes an interface does, minus one and for a different reason.**
    // an interface refuses a property because it has no layout; an enum refuses one because its layout
    // is the *compiler's* - `__tag` and the payload slots - so an author's field would be seated beside
    // a discriminant it knows nothing about. what an enum keeps that an interface does not is the static
    // property, which is storage the type owns and no part of any value's layout
    const bool is_enum_body = struct_node->complex_type().is_enum_kind();

    // the interface's associated types resolve throughout its body. opened for every body kind, with a
    // null owner outside an interface, so `find_type_param` has one rule rather than a conditional
    AST::AssociatedTypeScope associated_scope(
        payload.context,
        declares_associated_types ? &struct_node->complex_type() : nullptr
    );

    // reports a member shape this body cannot hold, and consumes it so the rest of the body is still
    // read. one lambda rather than the wording repeated at four arms, which is what keeps the four
    // consistent - and the shape is named rather than the token quoted, since `constructor` and a
    // property read nothing alike
    //
    // the kind is read off the declaration rather than written into the sentence, which is what let the
    // fourth kind reuse all four arms. only the two kinds that refuse anything reach this, and both
    // spell with "an" - a fifth that did not would want the article from AST::type_kind_keyword's owner
    // rather than from here
    auto refuse_member_shape = [&](const TokenReference &at, const std::string &shape) {
        const char *keyword = AST::type_kind_keyword(struct_node->complex_type().kind);
        const std::string holds = holds_echo_requirements
            ? "An interface holds requirements - a `function` or `operator` signature ending in ';' - and laws."
            : holds_extern_requirements
                ? "An extern interface holds requirements only - a `function` signature ending in ';'."
                : "An enum holds `case` declarations, and the functions, operators and statics it answers with.";

        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(at),
            fmt::format(
                "'{}' is an {}, so it cannot declare {}. {}",
                struct_node->type_name(),
                keyword,
                shape,
                holds
            )
        );
    };

    // and the three shapes that are refused *with a body* - a nested type, a constructor, a destructor.
    // skip_balanced_group walks that body from its `{`; skip_till_end_of_scope starts *inside* a scope,
    // so sitting on the member's `{` it treats the type body's `}` as that close and the closed flag
    // below never sees it
    auto skip_braced_member = [&]() {
        cursor.skip_until({
            Token::Type::t_open_brace,
            Token::Type::t_semicolon,
            Token::Type::t_close_brace,
        });
        if (cursor.is_type(Token::Type::t_open_brace)) {
            cursor.skip_balanced_group(Token::Type::t_open_brace, Token::Type::t_close_brace);
        } else if (cursor.is_type(Token::Type::t_semicolon)) {
            cursor.skip();
        }
    };

    auto refuse_braced_member = [&](const std::string &shape) {
        refuse_member_shape(cursor.current(), shape);
        skip_braced_member();
    };

    // running out is not a close: the `}` arm is the only one that sets this. a file that ends
    // inside the body used to fall out of `is_done()` and register the type with no diagnostic
    bool closed = false;

    while (!cursor.is_done()) {
        // **the member's visibility, read ahead of the dispatch below and not inside one of its arms.**
        // `private` here means the owner type rather than the file - the position is the only thing that
        // says which, and parse_visibility_prefix is the one place that reads it off the position.
        //
        // ahead of the dispatch because the arms that follow all scan from the head of the member:
        // `public const int32 $x;` is a property, `public const MAX = 5;` is a constant and
        // `public const function f()` is a const method, and only starts_constdecl's `$` test and
        // starts_funcdecl's `function` keyword tell the three apart. a bare `t_private` test inside
        // the property arm would miss `private function`: the method arm is asked first and would
        // never see the keyword
        VisibilityPrefix visibility = parse_visibility_prefix(payload, VisibilityPosition::t_member);
        refuse_misplaced_unsafe(payload);

        if (cursor.is_type(Token::Type::t_hash)) {
            // **the modifier goes ahead of the attribute, not behind it.** the arm below consumes the
            // attribute and comes back around, at which point the prefix is gone - so without this a
            // `private` written here is silently dropped and the member is reachable from everywhere.
            // the same ordering is refused at file scope by Parser::consume_declaration_visibility
            refuse_visibility_prefix(
                payload,
                visibility,
                "A visibility modifier belongs to the declaration, so it goes after the attributes and "
                "directly ahead of the member it is about."
            );

            // an attribute ahead of a member. it lands on `context.scope()` - the file root, since a
            // struct body pushes no scope of its own - and the member declaration below drains it from
            // there, exactly as a top-level declaration does. `#[echoc::core: string_view]` on a nested
            // `view` is the case that needs it
            parse_attribute(payload);
        }
        // `case timeout(int32 $after);` - the one member shape only an enum has. ahead of every arm
        // below for the nested type's reason: it is an unambiguous keyword, and an unambiguous keyword
        // should never race the type-grammar scanner starts_vardecl runs
        else if (starts_enum_case(cursor)) {
            if (!is_enum_body) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(cursor.current()),
                    fmt::format(
                        "'{}' is declared `{}`, so it cannot declare a case - only an `enum` has them.",
                        struct_node->type_name(),
                        AST::type_kind_keyword(struct_node->complex_type().kind)
                    )
                );
                cursor.try_skip_to_next_statement();
                continue;
            }

            // a case is as reachable as the enum is: it is named through the owner and is the only way
            // to build one, so narrowing it would leave a case nothing could construct
            refuse_visibility_prefix(
                payload,
                visibility,
                "A case is the only way to build the enum it belongs to, so it is reachable exactly "
                "where that enum is."
            );

            parse_enum_case(payload, struct_node, self_value_type, collect_members);
        }
        else if (starts_enum_map(cursor)) {
            // contextual `map name : type { }`, recognised by the three-token shape so `map<K, V>`
            // as a property type is still starts_vardecl. an enum is the only body that keeps one
            if (!is_enum_body) {
                refuse_braced_member("a map");
                continue;
            }

            refuse_visibility_prefix(
                payload,
                visibility,
                "A map is as reachable as the enum it belongs to - the methods it mints are named "
                "through that enum, so there is no call site for a modifier to narrow."
            );

            parse_enum_map(payload, struct_node, collect_members, visibility);
        }
        else if (starts_typedecl(cursor)) {
            // a nested type. recursed into rather than skipped, so one function owns "what does a
            // struct body contain" - and the recursion needs nothing passed to it: the SelfScope
            // opened above is what tells the nested call it has an owner, exactly as it tells a
            // `function` below that it is a method
            //
            // the node is *not* added as a property or a member of this struct's layout. a nested type
            // has no storage; it is a name, and add_member_type in parse_type_names is where it lives
            //
            // ahead of starts_vardecl because this is an unambiguous keyword and that one scans the
            // type grammar - the order costs nothing and means the two can never race
            // an enum is refused one for a reason of its own: a nested type is reached as `A::Inner`,
            // and an enum's `::` already means a case. one spelling denoting a type in one enum and a
            // value in the next is the ambiguity a pattern cannot afford
            if (holds_any_requirements || is_enum_body) {
                refuse_braced_member("a nested type");
                continue;
            }

            // a nested type is reached *through* its owner - `A::Inner`, and never a bare `Inner` - so it
            // is already exactly as reachable as the owner is. narrowing it further would be a third scope
            // between the owner and the file, which nothing else in the language has
            refuse_visibility_prefix(
                payload,
                visibility,
                "A type declared inside another is only ever named through its owner, so it is already as "
                "reachable as that owner is."
            );

            parse_typedecl(payload);
        }
        else if (starts_type_alias(cursor)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cursor.current()),
                fmt::format(
                    "A type alias cannot be declared inside '{}' - it names a type for a whole namespace, so "
                    "it belongs at file or namespace scope.",
                    struct_node->type_name()
                )
            );
            cursor.try_skip_to_next_statement();
        }
        else if (starts_extension(cursor)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cursor.current()),
                "An extension belongs at file or namespace scope."
            );
            cursor.skip();
            Parser::skip_type_shape(cursor);
            if (cursor.is_type(Token::Type::t_open_brace)) {
                cursor.skip_balanced_group(Token::Type::t_open_brace, Token::Type::t_close_brace);
            }
        }
        // contextual, and ahead of starts_vardecl like every other keyword-shaped member
        else if (starts_lawdecl(cursor)) {
            // a type with requirements proves nothing, and an extern interface states nothing either: it
            // holds requirements only, and may waive what it inherits
            const LawDeclarationKind kind = law_declaration_kind(cursor);

            if (holds_any_requirements && kind == LawDeclarationKind::t_proof) {
                refuse_braced_member("a proof");
                continue;
            }

            if (holds_any_requirements && !holds_echo_requirements
                && kind != LawDeclarationKind::t_waiver && kind != LawDeclarationKind::t_model) {
                refuse_braced_member("a law");
                continue;
            }

            LawSite site;
            site.owner = struct_node;
            site.owner_states_laws = holds_echo_requirements;
            site.owner_proves_laws = !holds_any_requirements;

            parse_law_declaration(payload, site, visibility);
        }
        else if (starts_retired_law_member(cursor)) {
            refuse_retired_law_member(payload);
        }
        // `type Iter : contract::iterator<V>;` - an interface's associated type.
        //
        // recognised contextually rather than through a `t_type` keyword token, which would break every
        // `struct type`, `function type()` and plain identifier spelled that way for no gain. the
        // `peek(1)` guard is load-bearing and not decorative: a struct named `type` can legally declare
        // a property `type $x;`, and only the `$` tells the two apart. `constructor` sets the precedent
        //
        // ahead of starts_vardecl for the nested-type arm's reason: an unambiguous contextual keyword
        // should not race the type-grammar scanner
        else if (cursor.is_type(Token::Type::t_identifier)
            && cursor.current().value() == "type"
            && cursor.peek_is_type(1, Token::Type::t_identifier)) {
            // an associated type is part of what the interface *requires*, so it is as public as the
            // interface. the same reason a requirement below takes no modifier
            refuse_visibility_prefix(
                payload,
                visibility,
                "An associated type is part of what the interface requires, so it is reachable exactly "
                "where the interface is."
            );

            parse_associated_type(payload, *struct_node, declares_associated_types, collect_members);
        }
        // **ahead of starts_vardecl**, for the two arms above's reason and one sharper than theirs:
        // a method may be written `const function get()`, and starts_vardecl reads that leading
        // `const` as the head of a property declaration. `function` is a keyword token, so nothing
        // that starts a vardecl can ever reach this arm - the order costs nothing and is what keeps
        // the modifier from racing the type-grammar scanner
        else if (starts_funcdecl(cursor)) {
            // a method. the declaration lands in the *enclosing* scope's children rather than in the
            // struct - the struct body never pushes a scope, so `payload.context.scope()` is still
            // the file/namespace root, which is the list codegen walks to emit bodies. exactly how a
            // constructor already reaches codegen; being a member is a lookup rule, not a placement
            // the declaration pass's body is parse_funcdecl's own to consume: it walks the body's
            // declaration surface so a `function` nested in a method joins its block's overload set.
            // skipping it here as well would eat the token after the body
            //
            // an interface's method needs no arm of its own: a bodyless `function f() : void;` already
            // parses and registers through register_member_function, which is all a requirement is.
            // a body on one is its default; a static's or an extern interface's body is refused below.
            //
            // an interface's method is a **requirement**: it is the surface every implementor answers, so
            // there is nothing for a modifier to hide it from. refused ahead of parse_funcdecl so the
            // declaration is not left carrying a visibility the language does not give it
            if (holds_any_requirements) {
                const char *keyword = AST::type_kind_keyword(struct_node->complex_type().kind);
                refuse_visibility_prefix(
                    payload,
                    visibility,
                    fmt::format(
                        "A method declared in an {} is a requirement, so it is reachable exactly where "
                        "the {} is - it is what an implementor promises to answer.",
                        keyword, keyword
                    )
                );

                visibility.value = AST::Visibility::t_public;

                if (cursor.is_type(Token::Type::t_identifier)) {
                    refuse_member_shape(cursor.current(), "a 'law function'");
                    skip_refused_function(payload);
                    continue;
                }
            }

            const FuncDeclKind func_kind = struct_node->complex_type().is_extern_interface_kind()
                ? FuncDeclKind::t_requirement
                : FuncDeclKind::t_normal;
            AST::FunctionDeclNode *member = parse_funcdecl(payload, func_kind, visibility);

            // a leftover body: statics have no receiver, a method's own type parameters have no slot
            if (holds_any_requirements && member != nullptr && member->body != nullptr
                && !member->has_synthesized_body()) {
                std::string why;

                if (holds_extern_requirements) {
                    why = "the compiler writes each one as a call through the table a plugin hands over";
                } else if (member->own_type_param_count() > 0) {
                    why = "a default cannot have type parameters of its own";
                } else {
                    why = "only a method with a receiver can have a default";
                }

                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(member->declaration_site_token()),
                    fmt::format(
                        "'{}' is a requirement of the {} '{}', so it cannot have a body - {}. End it "
                        "with ';'.",
                        member->signature_description(),
                        AST::type_kind_keyword(struct_node->complex_type().kind),
                        struct_node->type_name(),
                        why
                    )
                );
            }
        }
        // **also ahead of starts_vardecl**, and for the sharpest version of the arm above's reason: both
        // spellings begin with `const`, and only the `$` on the name says which. Parser::starts_constdecl is
        // the one owner of that question
        else if (starts_constdecl(payload)) {
            const TokenReference at = cursor.current();

            // a requirement is behaviour. a constant is a value the owner names, so it is storage-shaped in
            // every sense that matters here - refused for the reason a property is
            // an enum is refused one because `X::name` already denotes a case. a constant beside the
            // cases would make one spelling mean a case in one enum and a folded literal in the next,
            // and a *pattern* has no way to say which it meant - so the ambiguity is refused at the
            // declaration rather than resolved by a precedence nobody could see
            if (holds_any_requirements || is_enum_body) {
                refuse_member_shape(at, "a constant");
                cursor.try_skip_to_next_statement();
            }
            // the nested-type refusal's reason, exactly: the initializer may mention the owner's `T`, and a
            // constant is expanded into its use sites *before* the monomorphizer runs - so there is nothing
            // to substitute that `T` from, and no later pass that could
            else if (struct_node->is_generic()) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(at),
                    fmt::format(
                        "A constant cannot be declared inside the generic type '{}' - its value is copied to "
                        "each use site before type arguments are known. Declare it alongside its owner "
                        "instead.",
                        struct_node->type_name()
                    )
                );
                cursor.try_skip_to_next_statement();
            }
            // published in the declaration pass only, the idiom parse_associated_type follows: both passes
            // walk this body, and publishing twice would report the second as a redeclaration of the first
            else if (collect_members) {
                parse_constdecl(payload, struct_node, visibility);
            }
            else {
                skip_parsed_constdecl(payload, struct_node);
            }
        }
        else if (starts_vardecl(payload)) {
            // `private ptr<T> $data;`. the modifier was consumed at the head of this loop rather than here,
            // because the arms above are asked first and a `private function` never reached this one -
            // which is the whole of why A17 sat half done
            //
            // and it is a property of a *property* rather than of a declaration: a local has no outside to
            // be hidden from, and there is no `private` on one
            //
            // instance defaults are recipes cloned into constructors; a closure in one is published
            // by prepend_property_defaults. this walk runs in both passes so they agree on where the
            // property ends, and the discarded parse would otherwise add_funcdecl a second
            // FunctionDeclNode of the same mangled name. a `static` is not a recipe - its initializer
            // is the live one OwnershipPass seats, and is published below once this pass's root is there
            AST::DeclarationPublishScope nested_decls(payload.context, false);

            std::string property_doc = Parser::take_pending_doc(payload);
            auto var = parse_varexpr(payload, &structscope);

            if (var != nullptr) {
                var->visibility = visibility.value;
                Parser::drain_attributes(payload, var->attributes, AST::AttributeSite::t_property);
                var->doc_comment = std::move(property_doc);
            }
            else {
                Parser::discard_attributes(payload);
            }

            // a requirement is behaviour, not storage. a required *property* would fix the layout of
            // every implementor and mean nothing without a stored offset, so it is refused - which also
            // keeps ComplexType::has_property_layout() true of exactly the two kinds that have one
            if (holds_any_requirements) {
                refuse_member_shape(
                    var != nullptr ? var->token_varname : cursor.current(),
                    "a property"
                );
            }
            // **an enum refuses an instance property and keeps the static one**, which is the whole of
            // what separates its layout rule from an interface's. an interface has no layout at all; an
            // enum has one the compiler owns, so an author's field would be seated beside a discriminant
            // it knows nothing about - while a static is one global for the type and no part of any
            // value, so nothing about it can disagree with `__tag`
            else if (is_enum_body && !(var != nullptr && var->is_static())) {
                refuse_member_shape(
                    var != nullptr ? var->token_varname : cursor.current(),
                    "a property"
                );
            }
            // **a static is storage the type owns, so it is not in the layout at all** - no offset, no
            // index, no part in a field-wise constructor or a copy. a separate list rather than a flag
            // on the property vector, for the reason ComplexType::add_static_property gives: every
            // reader of properties() means "the fields a value carries", and a filter each of them had
            // to remember is the shape of bug that only shows up in the one that forgot
            else if (var && var->is_static() && collect_members) {
                struct_node->complex_type().add_static_property(var);
            }
            else if (var && collect_members) {
                AST::admit_instance_property(
                    payload.context.module,
                    *struct_node,
                    *var,
                    payload.collector
                );
            }
            else if (var != nullptr && var->init_expr != nullptr) {
                // only the first walk keeps the node, so this parse's closures are a second set of decls
                AST::forget_discarded_closures(payload.context.module.nodes, *var->init_expr);

                // a generic type's are cloned and published per instance, where the static is seated
                const auto kept = var->is_static() && !struct_node->complex_type().is_generic()
                    ? struct_node->complex_type().find_static_property(var->name_full())
                    : std::nullopt;

                if (kept.has_value() && kept->second->init_expr != nullptr) {
                    AST::publish_cloned_closures(
                        *kept->second->init_expr,
                        &payload.context.declaration_scope(),
                        nullptr,
                        {}
                    );
                }
            }
        }
        else if (starts_operatordecl(cursor)) {
            // **refused, but not here.** an operator is not a member of either of its operand types -
            // it is a free declaration whose symbol is global, and its precedence is one entry in one
            // table - so there is nothing for a struct body to own. handed to parse_operatordecl
            // anyway, which refuses it off Context::self_struct_ptr - live over this whole walk - and
            // consumes it, so the rest of the members are still read
            //
            // that is the reason publish_implicit_conversion refuses a free function rather than each
            // caller doing it: the declaration's own parser owes the diagnostic, and every walk that
            // reaches one then gets it. spelling it here as well made the wording a copy
            //
            // the modifier is the one thing refused here rather than there, and for that same reason
            // inverted: an operator's symbol is global wherever it is written, so the refusal is about the
            // modifier and not about the position, and a struct body is not the only place to say it
            refuse_visibility_prefix(payload, visibility, k_operator_visibility_refusal);

            Parser::parse_operatordecl(payload);
        }
        else if (starts_constructor(cursor)) {
            // an interface is never constructed - a value of one is always some implementor's object
            // widened to it - so a constructor here could not be called by anything
            //
            // an enum is refused one because it already has as many as it has cases: a value of one is
            // always some case, and a constructor beside them could build a value that is none of them
            if (holds_any_requirements || is_enum_body) {
                refuse_braced_member("a constructor");
                continue;
            }

            parse_constructor(payload, struct_node, self_value_type, visibility);
        }
        else if (starts_init(cursor)) {
            if (holds_any_requirements || is_enum_body) {
                refuse_braced_member("an init");
                continue;
            }

            refuse_visibility_prefix(
                payload,
                visibility,
                "init is never called by name - the compiler runs it at the end of every constructor - "
                "so there is no call site for a modifier to narrow."
            );

            parse_init(payload, struct_node, &self_type_node);
        }
        else if (cursor.is_type(Token::Type::t_destructor)) {
            // a real token, unlike `constructor` above: it has to be one so no member can be named
            // `destructor` and collide with the mangled name of the real thing
            //
            // an interface owns no storage of its own, and what a value of one holds is torn down by
            // the concrete class's own destructor, reached through the object's typeinfo
            if (holds_any_requirements) {
                refuse_braced_member("a destructor");
                continue;
            }

            // no name reaches a destructor: it is called by the ownership pass, from the scope that owns
            // the value, so there is no call site for a modifier to refuse
            refuse_visibility_prefix(
                payload,
                visibility,
                "A destructor is never called by name - the compiler runs it where the value it belongs to "
                "ends - so there is no call site for a modifier to narrow."
            );

            parse_destructor(payload, struct_node, &self_type_node);
        }
        else if (cursor.is_type(Token::Type::t_close_brace)) {
            cursor.skip();
            closed = true;
            break;
        }

        else {
            payload.collect_unexpected_token(Token::Type::t_unknown);

            // recover to the next statement or brace, and consume only a `;`. a `}` closes this
            // body, and the arm above is waiting for it - eating it here is how a refused member
            // used to report a missing close on the real one
            cursor.skip();
            cursor.skip_until({ Token::Type::t_semicolon, Token::Type::t_open_brace, Token::Type::t_close_brace });
            if (cursor.is_type(Token::Type::t_semicolon)) {
                cursor.skip();
            }
        }
    }

    if (!closed) {
        payload.collect_unexpected_token(Token::Type::t_close_brace);
    }

    struct_node->mark_members_collected();

    // declaration pass: the name has to be in the overload set before any other file's body is
    // parsed, because parse_funccall reports UnknownFunction while it is reading the call
    if (collect_members) {
        AST::ensure_synthesized_constructor(
            payload.context.module,
            *struct_node,
            payload.collector,
            self_value_type
        );
    }

    // and the enum's own, in the same position and for the same reason: after the walk, so it is built
    // from the case list this walk just collected
    if (collect_members && is_enum_body) {
        Parser::finalize_enum(payload, struct_node, self_value_type);
    }

    if (collect_members && struct_node->complex_type().is_extern_interface_kind()) {
        Parser::finalize_extern_interface(payload, struct_node);
    }

    if (!declarations_only) {
        // construction is finalized after pass 3 of *every* file, not here: derived fields are a
        // fact about `init`, and a `Foo(...)` in another file must not bind against a parameter
        // list this walk is still rewriting. ModuleParser::parse_module asks
        // AST::finalize_module_construction once the last body is attached

        // a member the declaration pass registered that this pass never reached - error recovery in
        // the body above skipped past it. it would otherwise be silent and fatal: codegen *declares*
        // every function in the module's arena but emits a body only for the ones in the file root's
        // children, so the program would link against a symbol nobody defines
        auto report_bodyless = [&payload](AST::FunctionDeclNode *member) {
            if (member == nullptr || member->body != nullptr) {
                return;
            }

            payload.collector.collect_issue<AST::Issue::BodylessFunction>(
                payload.context.code_ref(member->declaration_site_token()),
                fmt::format("'{}' was declared but never given a body.", member->signature_description())
            );
        };

        for (auto *ctor : struct_node->constructors()) {
            report_bodyless(ctor);
        }

        report_bodyless(struct_node->complex_type().destructor());
        report_bodyless(struct_node->complex_type().type_init());

        // **and every member an enum synthesized, for the same reason and one sharper than it.** a case
        // constructor and the backing accessor are `is_implicitly_generated`, so
        // AST::function_emission_kind makes them `t_odr_shared` and codegen emits them wherever they are
        // referenced - which made them *run* without ever landing here.
        //
        // what they did not get is the walk: the semantic passes descend from the file root, so a body
        // that is in no scope is never reached by AST::PointerAdjuster. the accessor's `$__match = $this`
        // therefore kept the receiver's address instead of the value behind it, and the enum read its
        // discriminant out of a pointer - a wrong answer with nothing anywhere reporting it
        if (struct_node->complex_type().is_extern_interface_kind()) {
            Parser::plant_extern_interface_bodies(payload, struct_node);
        }

        if (is_enum_body || struct_node->complex_type().is_extern_interface_kind()) {
            const auto publish_synthesized = [&](const std::vector<AST::FunctionDeclNode *> &members) {
                for (AST::FunctionDeclNode *member : members) {
                    if (member == nullptr || !member->is_implicitly_generated || member->body == nullptr) {
                        continue;
                    }

                    // named maps plant in the file that wrote them, from plant_file_enum_maps
                    if (struct_node->complex_type().is_enum_map_function(member)) {
                        continue;
                    }

                    payload.context.declaration_scope().add_funcdecl(*member);

                    // a case's defaults were parsed by the first walk, whose root this pass replaced
                    for (AST::VarDeclNode *arg : member->args) {
                        if (arg != nullptr && arg->init_expr != nullptr) {
                            AST::publish_cloned_closures(
                                *arg->init_expr,
                                &payload.context.declaration_scope(),
                                nullptr,
                                {}
                            );
                        }
                    }
                }
            };

            publish_synthesized(struct_node->complex_type().static_methods());
            publish_synthesized(struct_node->complex_type().methods());
        }
    }

    return struct_node;
}
