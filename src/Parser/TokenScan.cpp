#include "Parser/TokenScan.h"

#include "Parser/ParserCursor.h"

void Parser::locate(
    const TokenCollection &tokens,
    size_t index,
    const std::string &message,
    AST::TokenFilterRefusal &out
)
{
    out.message = message;
    if (index >= tokens.size()) {
        return;
    }

    out.line = tokens.tokens[index].line;
    out.column = tokens.tokens[index].char_offset;
    if (out.column == 0) {
        out.column = 1;
    }

    const std::string &text = tokens.token_values[index];
    out.width = text.empty() ? 1u : static_cast<uint32_t>(text.size());
}

// the *name* of a `#[...]` at `index`, or "" when there is no attribute there at all.
//
// two token types, because `if` and `else` are keywords - the reason this reads a value rather than
// matching a type
std::string Parser::attribute_name_at(const TokenCollection &tokens, size_t index)
{
    if (index + 2 >= tokens.size()) {
        return "";
    }

    if (!tokens.tokens[index].is_a(Token::Type::t_hash)
        || !tokens.tokens[index + 1].is_a(Token::Type::t_open_bracket)) {
        return "";
    }

    const Token &name = tokens.tokens[index + 2];

    if (!name.is_one_of({ Token::Type::t_identifier, Token::Type::t_if, Token::Type::t_else })) {
        return "";
    }

    return tokens.token_values[index + 2];
}

// the index one past the token closing the balanced `open ... close` group that starts at `index`, or
// npos when it is never closed.
//
// **Parser::Cursor::skip_balanced_group does the counting**, which is the one place in this compiler
// that knows how - a Cursor is constructible straight over a TokenCollection, so it is reachable from
// here with no parse payload to build. It lands *past* the closing token or at the end of the
// collection, and only the first of those is a group, which is what the token check below asks
size_t Parser::balanced_group_end(const TokenCollection &tokens, size_t index, Token::Type open, Token::Type close)
{
    Parser::Cursor cursor(tokens, index);
    cursor.skip_balanced_group(open, close);

    const size_t after = cursor.snapshot().index;

    if (after <= index || !tokens.tokens[after - 1].is_a(close)) {
        return std::string::npos;
    }

    return after;
}

// the index one past the `]` closing the `#[...]` at `index`, or npos when it is never closed.
//
// brackets are **counted**, where read_directive below scans to the first `]`. Both are right: a
// condition's grammar has no bracket in it, and a general attribute's value may be a list, so
// `#[sources: ["a", "b"]]` closes three of them
size_t Parser::attribute_end(const TokenCollection &tokens, size_t index)
{
    return balanced_group_end(tokens, index + 1, Token::Type::t_open_bracket, Token::Type::t_close_bracket);
}
