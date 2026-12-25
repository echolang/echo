#include "Parser/ExternParser.h"

#include "Parser/AttributeParser.h"
#include "Parser/FuncDeclParser.h"
#include "Parser/OpaqueDeclParser.h"
#include "Parser/TypeDeclParser.h"

std::vector<AST::FunctionDeclNode *> Parser::parse_extern_block(
    Parser::Payload &payload,
    Parser::VisibilityPrefix visibility
)
{
    auto &cursor = payload.cursor;

    std::vector<AST::FunctionDeclNode *> declarations;

    if (!cursor.is_type(Token::Type::t_extern)) {
        payload.collect_unexpected_token(Token::Type::t_extern);
        cursor.try_skip_to_next_statement();
        return declarations;
    }

    // skip the extern keyword
    cursor.skip();

    // attributes written ahead of the block belong to every function in it. drain them here,
    // before the `{`, so the first function cannot silently take them all: `#[wasm: import "env"]
    // extern { a; b; }` used to attach to `a` only because that function drained the stack
    std::vector<AST::AttributeNode *> block_attributes =
        payload.context.scope().collect_attributes();

    // ask once here, not once per function that receives a copy
    for (AST::AttributeNode *attr : block_attributes) {
        if (attr != nullptr) {
            Parser::check_attribute_site(payload, *attr, AST::AttributeSite::t_function);
        }
    }

    if (!cursor.is_type(Token::Type::t_open_brace)) {
        payload.collect_unexpected_token(Token::Type::t_open_brace);
        cursor.try_skip_to_next_statement();
        return declarations;
    }

    // skip the opening brace
    cursor.skip();

    while (!cursor.is_type(Token::Type::t_close_brace)) {
        if (cursor.is_done()) {
            payload.collector.collect_issue<AST::Issue::UnexpectedToken>(
                payload.context.code_ref(cursor.current()),
                Token::Type::t_close_brace,
                Token::Type::t_unknown
            );
            return declarations;
        }

        // per-function attributes inside the block: `#[wasm: import "env"] function f();`. a `#`
        // here used to be an unexpected token, which made the natural spelling unwritable
        if (cursor.is_type(Token::Type::t_hash)) {
            parse_attribute(payload);
            continue;
        }

        // C surface: incomplete types and bodyless functions. anything else is reported and skipped
        // rather than aborting the block, so one typo does not swallow the remaining declarations
        if (starts_typedecl(cursor)) {
            parse_opaque_typedecl(payload, visibility.value);
            continue;
        }

        if (starts_funcdecl(cursor) && cursor.is_type(Token::Type::t_identifier)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cursor.current()),
                "C runs what an 'extern' block declares, and no program runs a 'law function'."
            );
            discard_attributes(payload);
            skip_refused_function(payload);
            continue;
        }

        if (!starts_funcdecl(cursor)) {
            payload.collect_unexpected_token(Token::Type::t_function);
            cursor.skip();
            cursor.skip_until({ Token::Type::t_semicolon, Token::Type::t_close_brace });
            if (cursor.is_type(Token::Type::t_semicolon)) {
                cursor.skip();
            }
            continue;
        }

        // the block's modifier, handed to every declaration in it - one prefix forwarded rather than each
        // line taking its own, a C library's surface being exported or not as a whole
        if (auto *funcdecl = parse_funcdecl(
            payload,
            FuncDeclKind::t_extern,
            visibility,
            &block_attributes
        )) {
            declarations.push_back(funcdecl);
        }
    }

    // skip the closing brace
    cursor.skip();

    return declarations;
}
