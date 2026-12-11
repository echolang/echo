#include "Parser/AttributeParser.h"

#include "Parser/AttributeValueParser.h"
#include "Parser/FuncDeclParser.h"
#include "Token.h"

#include "AST/ASTAttributes.h"
#include "AST/ASTFrameworkAvailability.h"
#include "AST/ASTIssue.h"
#include "AST/ASTWasm.h"

#include <fmt/format.h>

std::optional<AST::FrameworkVersion> Parser::read_available_attribute(Parser::Payload &payload, AST::AttributeNode *attribute)
{
    std::optional<std::string> since = read_attribute_value(
        payload, attribute, "available",
        [](AST::AttributeReader &reader, const AST::AttributeValue &written) {
            return reader.string(written);
        }
    );

    if (!since.has_value()) {
        return std::nullopt;
    }

    std::optional<AST::FrameworkVersion> version = AST::framework_version_of(*since);

    if (!version.has_value()) {
        payload.collector.collect_issue<AST::Issue::InvalidAttributeValue>(
            payload.context.code_ref(attribute->attribute_tokens),
            fmt::format("'{}' is not a version - the 'available' attribute wants one like \"0.4\" or \"1.2.3\".", *since)
        );
    }

    return version;
}

void Parser::report_attribute_refusals(Parser::Payload &payload, const AST::AttributeReader &reader)
{
    for (const AST::AttributeRefusal &refusal : reader.refusals()) {
        payload.collector.collect_issue<AST::Issue::InvalidAttributeValue>(
            payload.context.code_ref(refusal.span.slice()), refusal.message);
    }
}

const AST::AttributeValue *Parser::attribute_value_of(
    Parser::Payload &payload,
    AST::AttributeNode *attribute,
    const std::string &attribute_name
)
{
    if (attribute->value.has_value()) {
        return &attribute->value.value();
    }

    payload.collector.collect_issue<AST::Issue::GenericError>(
        payload.context.code_ref(attribute->attribute_tokens),
        fmt::format("The '{}' attribute needs a value - write '#[{}: ...]'.", attribute_name, attribute_name));

    return nullptr;
}

AST::AttributeNode *Parser::parse_attribute(
    Parser::Payload &payload,
    AST::AttributeNode *scope_owner
)
{
    if (!payload.cursor.is_type(Token::Type::t_hash)) {
        payload.collect_unexpected_token(Token::Type::t_hash);
        payload.cursor.try_skip_to_next_statement();
        return nullptr;
    }

    // the `/** ... */` that precedes this `#[` points at this token
    Parser::take_leading_doc(payload);

    payload.cursor.skip(); // skip the attribute keyword

    // now we except an opening square bracket "["
    if (!payload.cursor.is_type(Token::Type::t_open_bracket)) {
        payload.collect_unexpected_token(Token::Type::t_open_bracket);
        payload.cursor.try_skip_to_next_statement();
        return nullptr;
    }

    // kept so a refused value can be stepped over as the balanced group it is, rather than recovered
    // from by hunting for the next statement terminator - an attribute is not a statement and the `]`
    // that ends it is right there
    const Parser::Cursor::Snapshot bracket_start = payload.cursor.snapshot();

    const auto step_over_the_bracket = [&]() -> AST::AttributeNode * {
        payload.cursor.restore(bracket_start);
        payload.cursor.skip_balanced_group(Token::Type::t_open_bracket, Token::Type::t_close_bracket);
        return nullptr;
    };

    payload.cursor.skip(); // skip the opening square bracket

    // a reserved word is a name here: `#[rest::case: x]` has nothing for `case` to collide with
    if (payload.cursor.is_done() || !token_spells_a_word(payload.cursor.current().value())) {
        payload.collect_unexpected_token(Token::Type::t_identifier);
        payload.cursor.try_skip_to_next_statement();
        return nullptr;
    }

    const TokenReference first_name = payload.cursor.current();

    auto att_token_start = payload.cursor.snapshot();
    payload.cursor.skip(); // skip the identifier

    // a manifest accepts `ns::name` so a tool can carry metadata echoc does not own. parsed here
    // rather than as two attributes, because the name is one token as far as every reader is
    // concerned - AttributeNode::attribute_id is a TokenReference
    std::string joined = first_name.value();

    while (payload.cursor.is_type(Token::Type::t_namespace_sep)) {
        payload.cursor.skip(); // `::`

        if (payload.cursor.is_done() || !token_spells_a_word(payload.cursor.current().value())) {
            payload.collect_unexpected_token(Token::Type::t_identifier);
            return step_over_the_bracket();
        }

        joined += "::";
        joined += payload.cursor.current().value();
        payload.cursor.skip();
    }

    const TokenReference name_token = joined == first_name.value()
        ? first_name
        : payload.context.make_virtual_token(joined, Token::Type::t_identifier, first_name);

    // **an unknown attribute is refused here**, at the name, rather than accepted and left for a consumer
    // that will never come looking. Until this check existed, `#[bultin: "size_of"]` parsed, attached and
    // did nothing - leaving a bodyless function with no implementation and no diagnostic anywhere.
    //
    // reported and then *skipped past* rather than returned as null, so that the declaration after it still
    // parses: one misspelled attribute should cost one message, not the whole file.
    //
    // a manifest leaves this to read_manifest_attributes, which asks the same owner with
    // AttributeMedium::t_manifest. locate on `first_name`, the real token both passes share: a
    // joined `ns::name` is a virtual token minted per pass, so using it would report the same
    // reserved name twice
    if (!payload.is_manifest) {
        const std::string &written_name = name_token.value();
        const AST::CodeRef at = payload.context.code_ref(first_name);

        switch (AST::attribute_admission(
            written_name,
            AST::AttributeMedium::t_source,
            payload.context.module.writes_compiler_attributes)) {
        case AST::AttributeAdmission::t_language:
        case AST::AttributeAdmission::t_compiler:
        case AST::AttributeAdmission::t_tool:
            break;

        case AST::AttributeAdmission::t_reserved_namespace:
            payload.collector.collect_issue<AST::Issue::ReservedAttributeNamespace>(
                at,
                "the 'echoc::' namespace is reserved for the compiler and its standard library.");
            break;

        case AST::AttributeAdmission::t_unknown_compiler:
            payload.collector.collect_issue<AST::Issue::UnknownAttribute>(
                at,
                fmt::format(
                    "unknown compiler attribute '{}', expected one of: {}",
                    written_name, AST::compiler_attribute_list()),
                written_name);
            break;

        case AST::AttributeAdmission::t_manifest_in_source:
            payload.collector.collect_issue<AST::Issue::ManifestAttributeInSource>(
                at,
                fmt::format(
                    "'{}' is a manifest attribute; it belongs in a module.eco.",
                    written_name));
            break;

        case AST::AttributeAdmission::t_unknown:
            payload.collector.collect_issue<AST::Issue::UnknownAttribute>(
                at,
                fmt::format(
                    "unknown attribute '{}', expected one of: {}",
                    written_name, AST::known_attribute_list()),
                written_name);
            break;
        }
    }

    // a type body shares the file-root ScopeNode, so "child of file.root" is not "written at file
    // scope". AST::check_wasm_surface and wasm_exports_memory read `written_at_file_scope`.
    // a wasm object export is planted off the drain stack: every later drain would otherwise
    // have to notice it and put it back, and `discard_attributes` would drop it
    const auto seat_attribute = [&](AST::AttributeNode &node) {
        node.written_at_file_scope = payload.context.self_struct_ptr == nullptr
            && payload.context.current_function_ptr == nullptr
            && payload.context.scope().is_root();

        if (const std::optional<AST::WasmClause> clause = AST::wasm_clause_of(node);
            clause.has_value() && clause->kind == AST::WasmClauseKind::t_export) {
            payload.context.scope().plant_attribute(node);
            return;
        }

        payload.context.scope().add_attribute(node);
    };

    // if the next token is a closing square bracket, then we have a simple attribute
    if (payload.cursor.is_type(Token::Type::t_close_bracket)) {
        payload.cursor.skip(); // skip the closing square bracket

        // create the attribute node and register it on the scope, exactly like the valued form
        // below. without the registration a valueless attribute parsed and was then dropped on
        // the floor, so `#[inline]` never reached the declaration that followed it
        auto &node = payload.context.emplace_node<AST::AttributeNode>(payload.cursor.slice(att_token_start, payload.cursor.snapshot()), name_token);
        node.scope_owner = scope_owner;
        seat_attribute(node);

        return &node;
    }

    if (!Parser::expect_attribute_colon(payload)) {
        return step_over_the_bracket();
    }

    AST::AttributeValue value;

    if (!Parser::parse_attribute_value(payload, value)) {
        return step_over_the_bracket();
    }

    // build the attribute node
    auto &node = payload.context.emplace_node<AST::AttributeNode>(payload.cursor.slice(att_token_start, payload.cursor.snapshot()), name_token);
    node.value = std::move(value);
    node.scope_owner = scope_owner;

    // next we expect a closing square bracket
    if (!payload.cursor.is_type(Token::Type::t_close_bracket)) {
        payload.collect_unexpected_token(Token::Type::t_close_bracket);
        return step_over_the_bracket();
    }

    payload.cursor.skip(); // skip the closing square bracket

    seat_attribute(node);

    return &node;
}
