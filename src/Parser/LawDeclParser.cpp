#include "Parser/LawDeclParser.h"

#include "AST/ASTConformance.h"
#include "AST/ASTContext.h"
#include "AST/ASTIssue.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTNodeReference.h"
#include "AST/ASTStringLiteral.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/VarDeclNode.h"
#include "Parser/AttributeParser.h"
#include "Parser/DroppedDeclaration.h"
#include "Parser/ExprParser.h"
#include "Parser/FuncDeclParser.h"
#include "Parser/MatchParser.h"
#include "Parser/SymbolParser.h"
#include "Parser/TypeParamParser.h"
#include "Parser/TypeParser.h"

#include <fmt/core.h>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{
    constexpr const char *k_law_visibility_refusal =
        "A law in a type's body is reached through that type - an interface's by the types that conform, "
        "a proof or a waiver by nobody - so there is nothing for a modifier to narrow.";

    constexpr const char *k_reserved_axiom =
        "An axiom is taken without proof, so only the standard library states one. State a 'law', and prove it.";

    constexpr const char *k_law_never_ended = "this law is never ended - add ';' after its claim";

    AST::TypeNode &bool_type(Parser::Payload &payload, bool is_const)
    {
        const AST::ValueType type(AST::ValueTypePrimitive::t_bool);

        return payload.context.emplace_node<AST::TypeNode>(is_const ? AST::ValueType::make_const(type) : type);
    }

    // a group from its opening token, false when it never closes
    bool skip_group(Parser::Cursor &cursor, Token::Type open, Token::Type close)
    {
        size_t depth = 0;

        while (!cursor.is_done()) {
            if (cursor.is_type(open)) {
                depth++;
            }
            else if (cursor.is_type(close)) {
                depth--;

                if (depth == 0) {
                    cursor.skip();
                    return true;
                }
            }

            cursor.skip();
        }

        return false;
    }

    // does an expression that ends in a `{ }` start here: a `match`, or a closure written with `function`.
    // a word behind `->`, `::` or `.` is a name, and `function<` a type
    bool starts_braced_expression(Parser::Cursor &cursor, Token::Type before)
    {
        switch (before) {
        case Token::Type::t_accessorlr:
        case Token::Type::t_optional_arrow:
        case Token::Type::t_namespace_sep:
        case Token::Type::t_dot:
            return false;

        default:
            return Parser::starts_match(cursor) || Parser::starts_closure_literal(cursor);
        }
    }

    // past the premises and the claim: past the `;` that ends the law, or onto the `{` of its proof,
    // which `proven` then says. a claim is an expression, and the only expressions holding a brace are
    // a `match` and a closure, so each of those at depth 0 owes the next depth-0 `{` to the claim. a
    // depth-0 `{` nothing owes is the proof. an expression form that grows a brace has to be taught here,
    // and Parser::misread_declarations says so of one that was not
    const char *skip_law_tail(Parser::Cursor &cursor, bool &proven)
    {
        size_t depth = 0;
        size_t owed_braces = 0;
        Token::Type before = Token::Type::t_unknown;
        proven = false;

        while (!cursor.is_done()) {
            if (cursor.is_type({ Token::Type::t_open_paren, Token::Type::t_open_bracket })) {
                depth++;
            }
            else if (cursor.is_type({ Token::Type::t_close_paren, Token::Type::t_close_bracket })) {
                if (depth > 0) {
                    depth--;
                }
            }
            else if (cursor.is_type(Token::Type::t_close_brace)) {
                if (depth == 0) {
                    return k_law_never_ended;
                }

                depth--;
            }
            else if (depth > 0) {
                if (cursor.is_type(Token::Type::t_open_brace)) {
                    depth++;
                }
            }
            else if (cursor.is_type(Token::Type::t_semicolon)) {
                cursor.skip();
                return nullptr;
            }
            else if (starts_braced_expression(cursor, before)) {
                owed_braces++;
            }
            else if (cursor.is_type(Token::Type::t_open_brace)) {
                if (owed_braces == 0) {
                    proven = true;
                    return nullptr;
                }

                owed_braces--;
                depth++;
            }

            before = cursor.type();
            cursor.skip();
        }

        return k_law_never_ended;
    }

    // `<...>` with what nests inside it, a `>>` closing two levels
    bool skip_angle_list(Parser::Cursor &cursor)
    {
        size_t depth = 0;

        while (!cursor.is_done()) {
            if (cursor.is_type(Token::Type::t_open_angle)) {
                depth++;
            }
            else if (cursor.is_type(Token::Type::t_close_angle)) {
                depth--;
            }
            else if (cursor.is_type(Token::Type::t_op_shr)) {
                depth = depth >= 2 ? depth - 2 : 0;
            }

            cursor.skip();

            if (depth == 0) {
                return true;
            }
        }

        return false;
    }

    // what follows a member's name: `(params) where ... => claim` and its `;` or proof, a proof's `{ }`,
    // or a waiver's reason and `;`
    const char *skip_law_member_after_name(Parser::Cursor &cursor)
    {
        if (cursor.is_type(Token::Type::t_string_literal)) {
            cursor.skip();

            if (!cursor.is_type(Token::Type::t_semicolon)) {
                return "a waiver ends with ';'";
            }

            cursor.skip();
            return nullptr;
        }

        if (cursor.is_type(Token::Type::t_open_brace)) {
            return skip_group(cursor, Token::Type::t_open_brace, Token::Type::t_close_brace)
                ? nullptr
                : "this proof's body is never closed - add '}'";
        }

        // a generic law's type parameters, whose constraints may close two lists at once
        if (cursor.is_type(Token::Type::t_open_angle) && !skip_angle_list(cursor)) {
            return "this law's type parameter list is never closed - add '>'";
        }

        if (!cursor.is_type(Token::Type::t_open_paren)) {
            return "a law's name must be followed by its parameters, '('";
        }

        if (!skip_group(cursor, Token::Type::t_open_paren, Token::Type::t_close_paren)) {
            return "this law's parameter list is never closed - add ')'";
        }

        bool proven = false;

        if (const char *refusal = skip_law_tail(cursor, proven)) {
            return refusal;
        }

        if (proven && !skip_group(cursor, Token::Type::t_open_brace, Token::Type::t_close_brace)) {
            return "this law's proof is never closed - add '}'";
        }

        return nullptr;
    }

    const char *skip_law_member(Parser::Cursor &cursor)
    {
        const size_t name = Parser::law_name_length(cursor, 0);

        if (name == 0) {
            return "a law must be followed by its name";
        }

        cursor.skip(name);

        return skip_law_member_after_name(cursor);
    }

    // recovery behind a diagnostic about a member whose name was read: past the rest of it
    void skip_refused_member(Parser::Cursor &cursor)
    {
        skip_law_member_after_name(cursor);
    }

    // the same once its parameters, or part of its claim, were read: past the claim and any proof
    void skip_refused_tail(Parser::Cursor &cursor)
    {
        bool proven = false;

        if (skip_law_tail(cursor, proven) == nullptr && proven) {
            skip_group(cursor, Token::Type::t_open_brace, Token::Type::t_close_brace);
        }
    }

    // a proof of the law `name` names: no result, in the namespace being parsed
    AST::FunctionDeclNode &mint_proof(
        Parser::Payload &payload,
        const std::string &name,
        const TokenReference &name_token,
        const TokenReference &site
    )
    {
        auto &proof = payload.context.emplace_node<AST::FunctionDeclNode>(
            payload.context.make_virtual_token(AST::proof_function_name(name), Token::Type::t_identifier, name_token),
            site
        );

        proof.member_kind = AST::MemberKind::t_proof;
        proof.ast_namespace = payload.context.current_namespace;
        proof.declared_in = AST::origin_at(payload.context);
        proof.return_type = &payload.context.emplace_node<AST::TypeNode>(AST::ValueType::make_void());

        return proof;
    }

    // the attributes a block gave every member, where the member wrote none of that name
    void inherit_block_attributes(AST::AttributeList &into, const std::vector<AST::AttributeNode *> *block_attributes)
    {
        if (block_attributes == nullptr) {
            return;
        }

        for (AST::AttributeNode *attr : *block_attributes) {
            if (attr != nullptr && into.get_first(attr->attribute_id.value()) == nullptr) {
                into.push_back(attr);
            }
        }
    }

    // a member's name as written: every segment, and the spelling `a::b::c` its identity is
    struct LawName
    {
        TokenReference token;
        std::vector<std::string> segments;
        std::string spelled;
    };

    LawName read_law_name(Parser::Cursor &cursor)
    {
        LawName name { cursor.current(), {}, "" };
        const size_t length = Parser::law_name_length(cursor, 0);

        for (size_t offset = 0; offset < length; offset += 2) {
            name.segments.push_back(cursor.peek(offset).value());
            name.spelled += (offset == 0 ? "" : "::") + name.segments.back();
        }

        cursor.skip(length);

        return name;
    }

    // empty when `law name()` may stand in this struct's body as its invariant, otherwise the sentence
    std::optional<std::string> invariant_shape_refusal(const AST::TypeDeclNode &owner, const LawName &name)
    {
        if (name.segments.size() > 1) {
            return fmt::format(
                "An invariant is about '{}' itself, so it is filed under nothing - write `law {}() => ...;`.",
                owner.type_name(),
                name.segments.back()
            );
        }

        return std::nullopt;
    }

    // one `const bool` per premise, then `return <claim>;`, under the frames parse_function_body opens
    bool parse_law_statement(
        Parser::Payload &payload,
        AST::FunctionDeclNode &law,
        AST::ScopeNode &parameters
    )
    {
        auto &cursor = payload.cursor;

        parameters.is_function_boundary = true;
        payload.context.push_scope(parameters);

        auto &body = payload.context.emplace_node<AST::ScopeNode>();
        bool complete = false;

        {
            AST::ReturnTypeScope return_scope(payload.context, law.return_type);
            AST::FunctionBodyScope body_scope(payload.context, &law);

            payload.context.push_scope(body);

            bool premises_read = true;

            // the spellings a law had before it was filed under its target and its claim followed `=>`
            if (cursor.is_type(Token::Type::t_identifier) && cursor.current().value() == "verifies") {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(cursor.current()),
                    "A law names the function it verifies in its own name - write "
                    "`law <function>::<name>(...)` instead of 'verifies'."
                );
                premises_read = false;
            }
            else if (cursor.is_type(Token::Type::t_identifier) && cursor.current().value() == "given") {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(cursor.current()),
                    "A law's premises follow 'where' - write `where <premise>, ...` instead of 'given'."
                );
                premises_read = false;
            }

            if (premises_read && cursor.is_type(Token::Type::t_identifier) && cursor.current().value() == "where") {
                cursor.skip();

                for (size_t index = 0; ; index++) {
                    const TokenReference at = cursor.current();
                    AST::ExprNode *premise = Parser::parse_expr(payload, &bool_type(payload, false));

                    if (premise == nullptr) {
                        premises_read = false;
                        break;
                    }

                    auto name = payload.context.make_virtual_token(
                        fmt::format("$given${}", index),
                        Token::Type::t_varname,
                        at
                    );
                    auto &local = payload.context.emplace_node<AST::VarDeclNode>(name, &bool_type(payload, true));

                    local.init_expr = premise;
                    local.law_premise = true;
                    local.declaring_function = &law;
                    body.add_vardecl(local);

                    if (!cursor.is_type(Token::Type::t_comma)) {
                        break;
                    }

                    cursor.skip();
                }
            }

            if (premises_read && cursor.is_type({ Token::Type::t_colon, Token::Type::t_ptr_of })) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(cursor.current()),
                    "A law's claim follows '=>' - ':' introduces a type, and a claim is a statement about values."
                );
            }
            else if (premises_read && payload.expect_token(Token::Type::t_double_arrow)) {
                const TokenReference arrow = cursor.current();
                cursor.skip();

                if (AST::ExprNode *claim = Parser::parse_expr(payload, law.return_type)) {
                    auto &closing = payload.context.emplace_node<AST::ReturnNode>(claim, arrow);
                    body.children.push_back(AST::make_ref(closing));
                    complete = true;
                }
            }

            payload.context.pop_scope();
        }

        payload.context.pop_scope();

        law.body = &body;

        return complete;
    }

    // `name(params) where ... => claim` and its `;` or `{ proof }`: at file scope, or a template in an
    // interface. the declaration pass reads the name and parameters, registers the law, and walks the rest
    void parse_law_statement_member(
        Parser::Payload &payload,
        const Parser::LawSite &site,
        const LawName &name,
        const std::vector<AST::AttributeNode *> *block_attributes,
        bool is_axiom
    )
    {
        auto &cursor = payload.cursor;
        const bool symbol_only = payload.pass == Parser::Pass::t_declarations;
        AST::TypeDeclNode *interface = site.owner_states_laws ? site.owner : nullptr;

        // a law a struct states about itself, over `$this` and nothing else, is its invariant
        const bool in_struct = site.owner != nullptr && interface == nullptr
            && site.owner->complex_type().kind == AST::ComplexTypeKind::t_struct;
        AST::TypeDeclNode *invariant_of = in_struct
                && cursor.is_type(Token::Type::t_open_paren) && cursor.peek_is_type(1, Token::Type::t_close_paren)
            ? site.owner
            : nullptr;

        if (invariant_of != nullptr) {
            if (const std::optional<std::string> refusal = invariant_shape_refusal(*invariant_of, name)) {
                payload.collector.collect_issue<AST::Issue::GenericError>(payload.context.code_ref(name.token), *refusal);
                Parser::discard_attributes(payload);
                skip_refused_member(cursor);
                return;
            }
        }

        // said in the body pass, once every interface's laws are known
        if (site.owner != nullptr && interface == nullptr && invariant_of == nullptr) {
            if (symbol_only) {
                // nothing to say yet
            }
            else if (AST::find_inherited_law(site.owner->complex_type(), name.spelled) != nullptr) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(name.token),
                    fmt::format(
                        "'{}' proves the law '{}' it inherits with `law {} {{ }}` - the proof takes the "
                        "law's own parameters, so it does not repeat them.",
                        site.owner->type_name(),
                        name.spelled,
                        name.spelled
                    )
                );
            }
            else if (in_struct) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(name.token),
                    fmt::format(
                        "A law in the body of '{}' is its invariant, a statement about '$this', so it takes no "
                        "parameters - write `law {}() => ...;`. A law about other values belongs at file scope.",
                        site.owner->type_name(),
                        name.spelled
                    )
                );
            }
            else {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(name.token),
                    fmt::format(
                        "'{}' is declared `{}`, so it cannot state a law - a law belongs at file scope or "
                        "in an interface, and a struct's states its invariant. A type proves a law it "
                        "inherits with `law name {{ }}`.",
                        site.owner->type_name(),
                        AST::type_kind_keyword(site.owner->complex_type().kind)
                    )
                );
            }

            Parser::discard_attributes(payload);
            skip_refused_member(cursor);
            return;
        }

        // a law at file scope may be about every type its constraints admit: a template, proven once
        std::vector<Parser::ParsedTypeParam> type_params;

        if (cursor.is_type(Token::Type::t_open_angle)) {
            if (site.owner != nullptr) {
                payload.collector.collect_issue<AST::Issue::LawTypeParameters>(
                    payload.context.code_ref(name.token),
                    name.spelled
                );
                Parser::discard_attributes(payload);
                skip_refused_member(cursor);
                return;
            }

            type_params = Parser::parse_type_param_list(payload);

            if (!cursor.is_type(Token::Type::t_open_paren)) {
                payload.collect_unexpected_token(Token::Type::t_open_paren);
                Parser::discard_attributes(payload);
                skip_refused_member(cursor);
                return;
            }
        }

        // the passes reconcile on the first token of the name, the name token itself being minted
        AST::FunctionDeclNode *law = payload.collector.functions.find_by_declaration_site(name.token);

        if (law == nullptr) {
            law = &payload.context.emplace_node<AST::FunctionDeclNode>(
                payload.context.make_virtual_token(AST::law_function_name(name.spelled), Token::Type::t_identifier, name.token),
                name.token
            );
            law->return_type = &bool_type(payload, false);
        }

        law->member_kind = AST::MemberKind::t_law;
        law->ast_namespace = payload.context.current_namespace;
        law->declared_in = AST::origin_at(payload.context);
        law->visibility = site.visibility;
        law->is_axiom = is_axiom;

        // every segment before the last names what the law verifies, resolved once everything is declared
        law->law_targets.clear();

        if (name.segments.size() > 1) {
            law->law_targets.push_back(AST::FunctionDeclNode::LawTarget {
                name.token,
                std::vector<std::string>(name.segments.begin(), name.segments.end() - 1)
            });
        }

        // the names are in scope for the parameters, the claim and a proof
        std::optional<AST::TypeParamScope> type_param_scope;

        if (!type_params.empty()) {
            type_param_scope.emplace(Parser::install_type_parameters(payload, *law, type_params));
        }

        // a template over what a conformance binds, in a namespace of the interface's own
        if (interface != nullptr) {
            AST::ComplexType &owner = interface->complex_type();

            law->type_parameters = interface->type_parameters();
            law->type_parameters.insert(
                law->type_parameters.end(),
                owner.associated_types().begin(),
                owner.associated_types().end()
            );
            law->inherited_type_param_count = law->type_parameters.size();

            if (AST::Namespace *surface = AST::member_surface_namespace(payload.collector.namespaces, owner)) {
                law->ast_namespace = surface;
            }

            if (law->law_owner == nullptr) {
                law->law_owner = &owner;
                owner.add_law_member(law);
            }
        }

        // the struct's own, over `$this`, in a namespace of the struct's own; a template over its parameters
        if (invariant_of != nullptr) {
            AST::ComplexType &owner = invariant_of->complex_type();

            if (invariant_of->is_generic()) {
                law->type_parameters = invariant_of->type_parameters();
                law->inherited_type_param_count = law->type_parameters.size();
            }

            if (AST::Namespace *surface = AST::member_surface_namespace(payload.collector.namespaces, owner)) {
                law->ast_namespace = surface;
            }

            if (law->law_owner == nullptr) {
                law->law_owner = &owner;
                owner.add_law_member(law);
            }
        }

        const auto at_parameters = cursor.snapshot();
        cursor.skip(); // `(`

        auto &parameters = payload.context.emplace_node<AST::ScopeNode>();
        std::vector<AST::VarDeclNode *> rebuilt;

        const bool parameters_read = Parser::parse_parameter_list(payload, rebuilt, parameters, name.token);

        // read as a `const` method is: `$this` the one parameter
        if (invariant_of != nullptr && parameters_read) {
            Parser::push_receiver_param(payload, rebuilt, parameters, payload.context.receiver_type(true), name.token);
        }

        law->replace_args(std::move(rebuilt));

        Parser::drain_attributes(payload, law->attributes, AST::AttributeSite::t_law);
        inherit_block_attributes(law->attributes, block_attributes);

        if (!parameters_read) {
            skip_refused_tail(cursor);
            return;
        }

        // the name is the identity, parameter types make no overload
        for (AST::FunctionDeclNode *existing : payload.collector.functions.declared_overloads(
            law->func_name(),
            *law->ast_namespace,
            AST::Reach::everything()
        )) {
            if (existing == law || !existing->name_token.has_value()) {
                continue;
            }

            payload.collector.collect_issue<AST::Issue::DuplicateLawName>(
                payload.context.code_ref(name.token),
                name.spelled,
                existing->name_token.value()
            );
            skip_refused_tail(cursor);
            return;
        }

        payload.collector.functions.register_function(payload.collector, payload.context.code_ref(name.token), law);

        if (symbol_only) {
            bool proven = false;

            if (skip_law_tail(cursor, proven) != nullptr || !proven) {
                return;
            }

            // a proof's own declarations join its block's namespace, as a function body's do
            if (interface == nullptr) {
                Parser::parse_declaration_surface(payload, cursor.current());
            }
            else {
                skip_group(cursor, Token::Type::t_open_brace, Token::Type::t_close_brace);
            }

            return;
        }

        payload.context.declaration_scope().add_funcdecl(*law);

        if (!parse_law_statement(payload, *law, parameters)) {
            skip_refused_tail(cursor);
            return;
        }

        // every value holds it, so there is no value it is not about
        if (invariant_of != nullptr && !AST::law_statement_of(*law).premises.empty()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(name.token),
                fmt::format(
                    "The invariant '{}' holds of every value of '{}', so it has no premises - write `p ==> q` "
                    "for what holds only where 'p' does.",
                    name.spelled,
                    invariant_of->type_name()
                )
            );
        }

        if (cursor.is_type(Token::Type::t_semicolon)) {
            cursor.skip();
            return;
        }

        if (!cursor.is_type(Token::Type::t_open_brace)) {
            payload.collect_unexpected_token(Token::Type::t_semicolon);
            skip_refused_tail(cursor);
            return;
        }

        // shown by each constructor and method that changes a value, never in one proof
        if (invariant_of != nullptr) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cursor.current()),
                fmt::format(
                    "The invariant '{}' has no proof of its own - each constructor of '{}' and each method that "
                    "changes one is shown to keep it.",
                    name.spelled,
                    invariant_of->type_name()
                )
            );
            skip_group(cursor, Token::Type::t_open_brace, Token::Type::t_close_brace);
            return;
        }

        // what an interface states is shown per conformer, against that type's own functions
        if (interface != nullptr) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cursor.current()),
                fmt::format(
                    "The law '{}' is stated by an interface, so it has no proof here - a type that conforms "
                    "writes `law {} {{ }}` in its own body.",
                    name.spelled,
                    name.spelled
                )
            );
            skip_group(cursor, Token::Type::t_open_brace, Token::Type::t_close_brace);
            return;
        }

        // the proof owns a second copy of the parameters, read again from where they were written
        const TokenReference proof_brace = cursor.current();
        const auto at_proof = cursor.snapshot();

        auto &proof = mint_proof(payload, name.spelled, name.token, proof_brace);
        proof.proven_law = law;
        law->proof_decl = &proof;

        // a generic law's proof is a template over the same parameters, instantiated beside it
        proof.type_parameters = law->type_parameters;

        auto &proof_parameters = payload.context.emplace_node<AST::ScopeNode>();
        std::vector<AST::VarDeclNode *> proof_args;

        cursor.restore(at_parameters);
        cursor.skip(); // `(`

        if (!Parser::parse_parameter_list(payload, proof_args, proof_parameters, name.token)) {
            return;
        }

        proof.replace_args(std::move(proof_args));
        cursor.restore(at_proof);

        payload.context.declaration_scope().add_funcdecl(proof);
        Parser::parse_function_body(payload, proof, proof_parameters);
    }

    // the parameters `law` takes, with what `conformer`'s conformance to the law's interface binds in place
    // of the interface's own type parameters, declared into `into` for a proof at `at`
    std::vector<AST::VarDeclNode *> inherited_parameters(
        Parser::Payload &payload,
        const AST::FunctionDeclNode &law,
        const AST::ComplexType &conformer,
        AST::FunctionDeclNode &proof,
        AST::ScopeNode &into,
        const TokenReference &at
    )
    {
        AST::TypeSubstitution bound;

        for (const AST::ValueType &interface : conformer.conformances()) {
            if (interface.is_interface() && interface.get_complex_type()->template_or_self() == law.law_owner) {
                bound = AST::conformance_bindings(&conformer, interface, payload.collector.type_registry).substitution;
                break;
            }
        }

        std::vector<AST::VarDeclNode *> parameters;

        for (const AST::VarDeclNode *parameter : law.args) {
            if (parameter == nullptr) {
                continue;
            }

            const AST::ValueType type = parameter->has_type()
                ? AST::substitute_type(parameter->type(), bound, payload.collector.type_registry)
                : AST::ValueType::make_unknown();

            auto &local = payload.context.emplace_node<AST::VarDeclNode>(
                payload.context.make_virtual_token(parameter->token_varname.value(), Token::Type::t_varname, at),
                &payload.context.emplace_node<AST::TypeNode>(type)
            );

            local.takes_ownership = parameter->takes_ownership;
            local.access_effect = parameter->access_effect;
            local.declaring_function = &proof;
            into.add_vardecl(local);
            parameters.push_back(&local);
        }

        return parameters;
    }

    // `name { }` in a conforming type's body: the proof of the law it inherits under that name, over that
    // law's own parameters
    void parse_inherited_proof(
        Parser::Payload &payload,
        const Parser::LawSite &site,
        const LawName &name,
        const std::vector<AST::AttributeNode *> *block_attributes
    )
    {
        auto &cursor = payload.cursor;

        if (site.owner == nullptr || !site.owner_proves_laws) {
            const std::string refusal = site.owner == nullptr
                ? fmt::format(
                    "`law {} {{ }}` proves a law a type inherits, so it belongs in that type's body - a "
                    "law of your own takes parameters and a claim, `law {}(...) => ...;`.",
                    name.spelled,
                    name.spelled
                )
                : fmt::format(
                    "'{}' states laws rather than proving them - each type that conforms proves '{}' in "
                    "its own body.",
                    site.owner->type_name(),
                    name.spelled
                );

            payload.collector.collect_issue<AST::Issue::GenericError>(payload.context.code_ref(name.token), refusal);
            Parser::discard_attributes(payload);
            skip_group(cursor, Token::Type::t_open_brace, Token::Type::t_close_brace);
            return;
        }

        // the declaration pass mints nothing: only a block inside the body has to join its namespace
        if (payload.pass == Parser::Pass::t_declarations) {
            Parser::discard_attributes(payload);
            Parser::parse_declaration_surface(payload, cursor.current());
            return;
        }

        AST::ComplexType &conformer = site.owner->complex_type();

        auto &proof = mint_proof(payload, name.spelled, name.token, name.token);
        proof.law_owner = &conformer;

        Parser::drain_attributes(payload, proof.attributes, AST::AttributeSite::t_law);
        inherit_block_attributes(proof.attributes, block_attributes);

        // every interface's laws were collected by the declaration pass, whichever file states them
        proof.proven_law = AST::find_inherited_law(conformer, name.spelled);

        if (proof.proven_law == nullptr) {
            payload.collector.collect_issue<AST::Issue::ProofMatchesNoLaw>(
                payload.context.code_ref(name.token),
                name.spelled,
                site.owner->type_name()
            );
            skip_group(cursor, Token::Type::t_open_brace, Token::Type::t_close_brace);
            return;
        }

        conformer.add_law_member(&proof);

        // a generic conformer's proof is a template over its parameters, checked at their carriers
        proof.type_parameters = site.owner->type_parameters();

        auto &parameters = payload.context.emplace_node<AST::ScopeNode>();
        proof.replace_args(inherited_parameters(payload, *proof.proven_law, conformer, proof, parameters, name.token));

        payload.context.declaration_scope().add_funcdecl(proof);
        Parser::parse_function_body(payload, proof, parameters);
    }

    // `unsafe law name 'reason';` in a type's body: the inherited law it cannot be checked against
    void parse_waiver(
        Parser::Payload &payload,
        const Parser::LawSite &site,
        const std::optional<TokenReference> &unsafe_token,
        const LawName &name
    )
    {
        auto &cursor = payload.cursor;
        const TokenReference reason_token = cursor.current();

        Parser::discard_attributes(payload);
        cursor.skip(); // the reason

        if (!payload.expect_token(Token::Type::t_semicolon)) {
            return;
        }

        cursor.skip();

        // read once, in the body pass
        if (payload.pass == Parser::Pass::t_declarations) {
            return;
        }

        if (!unsafe_token.has_value()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(name.token),
                fmt::format(
                    "A law left unchecked is taken on your word - write `unsafe law {} '...';`.",
                    name.spelled
                )
            );
            return;
        }

        if (site.owner == nullptr) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(name.token),
                "A waiver belongs in the body of the type that inherits the law it waives."
            );
            return;
        }

        if (AST::find_inherited_law(site.owner->complex_type(), name.spelled) == nullptr) {
            payload.collector.collect_issue<AST::Issue::ProofMatchesNoLaw>(
                payload.context.code_ref(name.token),
                name.spelled,
                site.owner->type_name()
            );
            return;
        }

        std::string reason;
        AST::decode_string_literal(reason_token.value(), reason);

        site.owner->law_waivers.push_back(AST::TypeDeclNode::LawWaiver { name.token, name.spelled, reason });
    }

    // one member of a law declaration, the name at the cursor
    void parse_law_member(
        Parser::Payload &payload,
        const Parser::LawSite &site,
        const std::optional<TokenReference> &unsafe_token,
        const std::vector<AST::AttributeNode *> *block_attributes,
        bool is_axiom
    )
    {
        auto &cursor = payload.cursor;
        const LawName name = read_law_name(cursor);

        if (is_axiom) {
            std::string refusal;

            if (unsafe_token.has_value()) {
                refusal = "It is already taken without proof, so 'unsafe' adds nothing.";
            }
            else if (cursor.is_type(Token::Type::t_open_brace)) {
                refusal = "An axiom is accepted without proof, so it cannot have one.";
            }
            else if (!cursor.is_type({ Token::Type::t_open_paren, Token::Type::t_open_angle })) {
                refusal = "It takes parameters and a claim, `axiom name(...) => ...;`.";
            }
            else if (site.owner != nullptr && !site.owner_states_laws) {
                refusal = "What a type keeps is shown of it, never assumed - an axiom belongs at file scope.";
            }

            if (!refusal.empty()) {
                payload.collector.collect_issue<AST::Issue::InvalidAxiom>(
                    payload.context.code_ref(name.token),
                    name.spelled,
                    refusal
                );
                Parser::discard_attributes(payload);
                skip_refused_member(cursor);
                return;
            }
        }

        if (cursor.is_type(Token::Type::t_string_literal)) {
            parse_waiver(payload, site, unsafe_token, name);
            return;
        }

        // a trusted statement would be an axiom, and only the standard library states one
        if (unsafe_token.has_value()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(unsafe_token.value()),
                fmt::format(
                    "`unsafe law` waives a law a type inherits, and takes only its name and a reason - "
                    "`unsafe law {} '...';`. A law of your own is proven, not trusted.",
                    name.spelled
                )
            );
            Parser::discard_attributes(payload);
            skip_refused_member(cursor);
            return;
        }

        if (cursor.is_type(Token::Type::t_open_brace)) {
            parse_inherited_proof(payload, site, name, block_attributes);
            return;
        }

        parse_law_statement_member(payload, site, name, block_attributes, is_axiom);
    }
};

Parser::LawDeclarationKind Parser::law_declaration_kind(const Cursor &cursor)
{
    const size_t at = cursor.is_type(Token::Type::t_unsafe) ? 2 : 1;

    if (cursor.peek_is_type(at, Token::Type::t_open_brace)) {
        return LawDeclarationKind::t_block;
    }

    const size_t after = at + law_name_length(cursor, at);

    if (cursor.peek_is_type(after, Token::Type::t_open_brace)) {
        return LawDeclarationKind::t_proof;
    }

    if (cursor.peek_is_type(after, Token::Type::t_string_literal)) {
        return LawDeclarationKind::t_waiver;
    }

    if (cursor.peek(at - 1).value() == k_axiom_word) {
        Cursor scan = cursor;
        scan.skip(after);

        if ((!scan.is_type(Token::Type::t_open_angle) || skip_angle_list(scan))
            && !scan.is_done() && scan.is_type(Token::Type::t_colon)) {
            return LawDeclarationKind::t_model;
        }
    }

    return LawDeclarationKind::t_statement;
}

const char *Parser::skip_law_declaration(Cursor &cursor)
{
    if (cursor.is_type(Token::Type::t_unsafe)) {
        cursor.skip();
    }

    cursor.skip(); // `law` or `axiom`

    if (!cursor.is_type(Token::Type::t_open_brace)) {
        return skip_law_member(cursor);
    }

    cursor.skip(); // `{`

    while (!cursor.is_type(Token::Type::t_close_brace)) {
        if (cursor.is_done()) {
            return "this block of laws is never closed - add '}'";
        }

        // an attribute on one member
        if (cursor.is_type(Token::Type::t_hash)) {
            cursor.skip();

            if (!cursor.is_type(Token::Type::t_open_bracket)
                || !skip_group(cursor, Token::Type::t_open_bracket, Token::Type::t_close_bracket)) {
                return "an attribute in a block of laws is never closed - add ']'";
            }

            continue;
        }

        if (const char *refusal = skip_law_member(cursor)) {
            return refusal;
        }
    }

    cursor.skip(); // `}`

    return nullptr;
}

namespace
{
    // the type `name` spells: a declared one in sight, or one nested in it, or one of the namespace before it
    AST::TypeDeclNode *modelled_type(Parser::Payload &payload, const LawName &name)
    {
        const auto declaration = [](const AST::Symbol *symbol) -> AST::TypeDeclNode * {
            return symbol != nullptr && symbol->type() == AST::SymbolType::t_type
                ? symbol->node.unsafe_ptr<AST::TypeDeclNode>()
                : nullptr;
        };

        const AST::NamespaceManager &namespaces = payload.collector.namespaces;
        AST::TypeDeclNode *found = declaration(
            Parser::find_unqualified_type(payload, name.segments.front(), *payload.context.current_namespace)
        );

        if (found != nullptr) {
            for (size_t i = 1; found != nullptr && i < name.segments.size(); i++) {
                found = found->complex_type().find_member_type_decl(name.segments[i]);
            }

            return found;
        }

        const std::vector<std::string> path(name.segments.begin(), name.segments.end() - 1);
        const AST::Namespace *home = path.empty() ? nullptr : namespaces.get(path);

        return home != nullptr ? declaration(namespaces.find_symbol(name.segments.back(), *home, payload.reach())) : nullptr;
    }

    // `<T, const usize N>` as the type itself declares it: the same names and kinds in the same order
    bool repeats_parameters(const std::vector<Parser::ParsedTypeParam> &written, const std::vector<AST::TypeParamDecl *> &declared)
    {
        if (written.size() != declared.size()) {
            return false;
        }

        for (size_t i = 0; i < written.size(); i++) {
            if (written[i].name() != declared[i]->name || written[i].param_kind != declared[i]->param_kind) {
                return false;
            }
        }

        return true;
    }

    void parse_allowed_model_axiom(Parser::Payload &payload)
    {
        auto &cursor = payload.cursor;
        const LawName name = read_law_name(cursor);

        const auto refuse = [&](std::string sentence) {
            payload.collector.collect_issue<AST::Issue::InvalidModelAxiom>(payload.context.code_ref(name.token), std::move(sentence));
        };

        const std::vector<Parser::ParsedTypeParam> written = Parser::parse_type_param_list(payload);
        AST::TypeDeclNode *subject = modelled_type(payload, name);

        if (subject == nullptr) {
            refuse(fmt::format("There is no type '{}' for an axiom to speak of.", name.spelled));
            return;
        }

        AST::ComplexType &layout = subject->complex_type();

        if (layout.kind != AST::ComplexTypeKind::t_struct) {
            refuse(fmt::format("A law reads a 'struct' as a model, and '{}' is not one.", name.spelled));
            return;
        }

        if (!layout.declared_in.same_module(AST::origin_at(payload.context))) {
            refuse(fmt::format("'{}' is another module's, so what a law reads it as is that module's to say.", name.spelled));
            return;
        }

        if (!repeats_parameters(written, subject->type_parameters())) {
            refuse(fmt::format("An axiom repeats the type parameters of '{}' as the type declares them.", name.spelled));
            return;
        }

        cursor.skip(); // `:`

        const AST::TypeParamScope parameters(payload.context, subject->type_parameters());
        const AST::TypeNode *model = Parser::parse_type(payload);

        if (model == nullptr) {
            return;
        }

        if (!cursor.is_type(Token::Type::t_semicolon)) {
            payload.collect_unexpected_token(Token::Type::t_semicolon);
            return;
        }

        if (!AST::is_container_model(payload.collector.core_types, model->type)) {
            refuse(fmt::format("'{}' is not a model a law reads a container as.", model->type.get_type_desciption()));
            return;
        }

        if (subject->law_model.has_value()) {
            refuse(fmt::format(
                "A law already reads '{}' as '{}', and a type has one model.",
                name.spelled,
                subject->law_model->interface.get_type_desciption()
            ));
            return;
        }

        subject->law_model.emplace(AST::TypeDeclNode::LawModel { name.token, model->type });
    }

    // `in_place` is whether it stands at file or namespace scope, the one place it is taken
    void parse_model_axiom(Parser::Payload &payload, bool in_place, const Parser::VisibilityPrefix &visibility)
    {
        auto &cursor = payload.cursor;
        const TokenReference at = cursor.current();

        // the body pass reads it: by then every type it may name is declared, whichever file holds it
        if (payload.pass != Parser::Pass::t_declarations) {
            Parser::refuse_visibility_prefix(
                payload,
                visibility,
                "An axiom about a type is read wherever the type is, so there is nobody for a modifier to describe."
            );

            if (!payload.context.module.writes_compiler_attributes) {
                payload.collector.collect_issue<AST::Issue::ReservedAxiom>(payload.context.code_ref(at), k_reserved_axiom);
            }
            else if (cursor.is_type(Token::Type::t_unsafe)) {
                payload.collector.collect_issue<AST::Issue::InvalidModelAxiom>(
                    payload.context.code_ref(at),
                    "An axiom is already taken without proof, so 'unsafe' adds nothing."
                );
            }
            else if (!in_place) {
                payload.collector.collect_issue<AST::Issue::InvalidModelAxiom>(
                    payload.context.code_ref(at),
                    "An axiom about a type belongs at file or namespace scope."
                );
            }
            else {
                cursor.skip(); // `axiom`
                parse_allowed_model_axiom(payload);
            }
        }

        Parser::discard_attributes(payload);
        cursor.try_skip_to_next_statement();
    }
};

void Parser::parse_law_declaration(Payload &payload, const LawSite &written, const VisibilityPrefix &visibility)
{
    auto &cursor = payload.cursor;

    if (law_declaration_kind(cursor) == LawDeclarationKind::t_model) {
        parse_model_axiom(payload, !written.block_token.has_value() && written.owner == nullptr, visibility);
        return;
    }

    const DroppableRead read(payload);

    // at file scope a proof of any module the word admits applies the law by name, as a call names a function
    LawSite site = written;

    if (site.owner != nullptr) {
        Parser::refuse_visibility_prefix(payload, visibility, k_law_visibility_refusal);
    }
    else {
        site.visibility = visibility.value;
    }

    // reported by both walks, de-duplicated by the collector
    if (site.block_token.has_value()) {
        const auto at_head = cursor.snapshot();
        const size_t name_at = cursor.is_type(Token::Type::t_unsafe) ? 2 : 1;
        const TokenReference reported = cursor.peek(name_at);

        payload.collector.collect_issue<AST::Issue::LawOutsideDeclarationScope>(
            payload.context.code_ref(reported),
            reported.type() == Token::Type::t_open_brace ? cursor.peek(name_at - 1).value() : reported.value()
        );
        Parser::discard_attributes(payload);

        cursor.restore(at_head);
        skip_law_declaration(cursor);
        return;
    }

    std::optional<TokenReference> unsafe_token;

    if (cursor.is_type(Token::Type::t_unsafe)) {
        unsafe_token.emplace(cursor.current());
        cursor.skip();
    }

    const TokenReference word = cursor.current();
    const bool is_axiom = word.value() == k_axiom_word;

    if (is_axiom && !payload.context.module.writes_compiler_attributes) {
        payload.collector.collect_issue<AST::Issue::ReservedAxiom>(payload.context.code_ref(word), k_reserved_axiom);
        Parser::discard_attributes(payload);
        skip_law_declaration(cursor);
        return;
    }

    cursor.skip(); // `law` or `axiom`

    // one member, the attributes above it its own
    if (!cursor.is_type(Token::Type::t_open_brace)) {
        parse_law_member(payload, site, unsafe_token, nullptr, is_axiom);
        return;
    }

    // a block: the attributes above it reach every member, and a member's own of one name wins
    std::vector<AST::AttributeNode *> block_attributes = payload.context.scope().collect_attributes();

    for (AST::AttributeNode *attr : block_attributes) {
        if (attr != nullptr) {
            Parser::check_attribute_site(payload, *attr, AST::AttributeSite::t_law);
        }
    }

    const TokenReference open = cursor.current();
    cursor.skip(); // `{`

    while (!cursor.is_type(Token::Type::t_close_brace)) {
        if (cursor.is_done()) {
            payload.collector.collect_issue<AST::Issue::UnexpectedToken>(
                payload.context.code_ref(open),
                Token::Type::t_close_brace,
                Token::Type::t_unknown
            );
            return;
        }

        if (cursor.is_type(Token::Type::t_hash)) {
            Parser::parse_attribute(payload);
            continue;
        }

        if (law_name_length(cursor, 0) == 0) {
            payload.collect_unexpected_token(Token::Type::t_identifier);
            cursor.skip();
            cursor.try_skip_to_next_statement();
            continue;
        }

        parse_law_member(payload, site, unsafe_token, &block_attributes, is_axiom);
    }

    cursor.skip(); // `}`
}

void Parser::refuse_retired_law_member(Payload &payload)
{
    auto &cursor = payload.cursor;
    const TokenReference word = cursor.current();
    const std::string name = cursor.peek(1).value();

    const std::string refusal = word.value() == "proof"
        ? fmt::format(
            "A type proves a law it inherits with `law {} {{ }}` - the law's parameters are in scope, "
            "so the proof does not repeat them.",
            name
        )
        : fmt::format("A type waives a law it inherits with `unsafe law {} '...';`.", name);

    payload.collector.collect_issue<AST::Issue::GenericError>(payload.context.code_ref(word), refusal);

    Parser::discard_attributes(payload);
    cursor.skip(2);

    if (cursor.is_type(Token::Type::t_open_paren)) {
        skip_group(cursor, Token::Type::t_open_paren, Token::Type::t_close_paren);
    }

    skip_law_member_after_name(cursor);
}
