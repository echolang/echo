#ifndef LAWDECLPARSER_H
#define LAWDECLPARSER_H

#pragma once

#include "Parser/ParserPayload.h"
#include "Parser/VisibilityParser.h"

#include <optional>
#include <string_view>

namespace AST
{
    class TypeDeclNode;
};

namespace Parser
{
    // how many tokens the law name `a::b::c` at `offset` spans, zero when there is none. every segment
    // but the last names what the law verifies
    inline size_t law_name_length(const Cursor &cursor, size_t offset)
    {
        if (!cursor.peek_is_type(offset, Token::Type::t_identifier)) {
            return 0;
        }

        size_t length = 1;

        while (cursor.peek_is_type(offset + length, Token::Type::t_namespace_sep)
            && cursor.peek_is_type(offset + length + 1, Token::Type::t_identifier)) {
            length += 2;
        }

        return length;
    }

    // the word a declaration taken without proof opens with, where one opening with `law` is proven
    inline constexpr std::string_view k_axiom_word = "axiom";

    // the two contextual words a law declaration opens with
    inline bool opens_a_law(std::string_view word)
    {
        return word == "law" || word == k_axiom_word;
    }

    // `law {`, or `law` and a name followed by `(`, `<`, `{` or a string, with an `unsafe` in front or
    // not, and the same behind `axiom`, whose name a `:` may follow too. contextual: both are ordinary
    // identifiers everywhere else, `law::same` included
    inline bool starts_lawdecl(const Cursor &cursor)
    {
        const size_t at = cursor.is_type(Token::Type::t_unsafe) ? 1 : 0;

        if (!cursor.peek_is_type(at, Token::Type::t_identifier) || !opens_a_law(cursor.peek(at).value())) {
            return false;
        }

        if (cursor.peek_is_type(at + 1, Token::Type::t_open_brace)) {
            return true;
        }

        const size_t name = law_name_length(cursor, at + 1);

        if (name == 0) {
            return false;
        }

        const size_t after = at + 1 + name;

        return cursor.peek_is_type(after, Token::Type::t_open_paren)
            || cursor.peek_is_type(after, Token::Type::t_open_angle)
            || cursor.peek_is_type(after, Token::Type::t_open_brace)
            || cursor.peek_is_type(after, Token::Type::t_string_literal)
            || (cursor.peek_is_type(after, Token::Type::t_colon) && cursor.peek(at).value() == k_axiom_word);
    }

    // which law declaration starts_lawdecl matched, by what follows its name
    enum class LawDeclarationKind
    {
        t_statement, // `law name(...) => claim;`
        t_proof,     // `law name { }`, an inherited law's proof
        t_waiver,    // `unsafe law name '...';`
        t_block,     // `law { ... }`

        // `axiom array<T> : law::sequence<T>;`: a type a law reads as a model, never through its bodies. no law,
        // and **never dropped with them**: every build asks what a container is
        t_model
    };

    LawDeclarationKind law_declaration_kind(const Cursor &cursor);

    // past a whole law declaration from its `law` or `unsafe law`: one member, or a `{ }` block of them.
    // null when it ends, otherwise the sentence for why it does not. the token filter drops one with
    // it, and the parser's declaration pass walks one with it, so the two cannot disagree about where
    // a law ends
    const char *skip_law_declaration(Cursor &cursor);

    // where a law declaration stands
    struct LawSite
    {
        // inside a body or a block, where none is taken
        std::optional<TokenReference> block_token;

        // the type whose body holds it, null at file scope
        AST::TypeDeclNode *owner = nullptr;

        // an interface: the laws it states are templates its conformers owe
        bool owner_states_laws = false;

        // a type with no requirements: proves and waives the laws it inherits
        bool owner_proves_laws = false;

        // who may apply a law stated here by name: written at file scope, else the type's, reached through it
        AST::Visibility visibility = AST::Visibility::t_public;
    };

    // a law is a function returning `bool` whose body is the planted `return <claim>;`, and its `{ }` the
    // proof. `law name { }` proves an inherited law, `unsafe law name '...';` waives one. consumes the
    // whole declaration in both passes
    void parse_law_declaration(Payload &payload, const LawSite &site, const VisibilityPrefix &visibility);

    // `proof name(` or `waive name '...'` in a type's body: the spellings `law name { }` and
    // `unsafe law name '...';` replaced
    inline bool starts_retired_law_member(const Cursor &cursor)
    {
        if (!cursor.is_type(Token::Type::t_identifier) || !cursor.peek_is_type(1, Token::Type::t_identifier)) {
            return false;
        }

        const std::string &word = cursor.current().value();

        return (word == "proof" && cursor.peek_is_type(2, Token::Type::t_open_paren))
            || (word == "waive" && cursor.peek_is_type(2, Token::Type::t_string_literal));
    }

    // refuses it with the spelling that replaced it, and steps past it
    void refuse_retired_law_member(Payload &payload);
};

#endif
