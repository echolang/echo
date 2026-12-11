#include "AST/ASTInterfaceDigest.h"

#include "AST/ASTFile.h"
#include "AST/ASTModule.h"
#include "AST/ASTObjectPrivacy.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "Compiler/Fnv.h"
#include "Token.h"

#include <vector>

namespace AST
{

namespace
{
    // what a token contributes: its spelling and where it is, its spelling alone, or nothing
    enum class TokenRole : uint8_t
    {
        t_positioned,
        t_spelling,
        t_skipped,
    };

    bool is_type(const TokenCollection &tokens, size_t i, Token::Type type)
    {
        return tokens.tokens[i].type == type;
    }

    void demote(std::vector<TokenRole> &roles, size_t i)
    {
        if (roles[i] == TokenRole::t_positioned) {
            roles[i] = TokenRole::t_spelling;
        }
    }

    // a parameter's default runs from the `=` after its name to the `,` or `)` that ends it, at the
    // nesting it started at. positioned again: the default is cloned into every caller, located
    void keep_default_positioned(
        const TokenCollection &tokens,
        size_t after_name,
        size_t bound,
        std::vector<TokenRole> &roles
    )
    {
        int depth = 0;
        bool in_default = false;

        for (size_t i = after_name; i < bound; i++) {
            const Token::Type type = tokens.tokens[i].type;

            if (depth == 0 && (type == Token::Type::t_comma || type == Token::Type::t_close_paren)) {
                return;
            }

            if (depth == 0 && type == Token::Type::t_assign) {
                in_default = true;
            }

            if (type == Token::Type::t_open_paren || type == Token::Type::t_open_bracket
                || type == Token::Type::t_open_brace) {
                depth++;
            }
            else if (type == Token::Type::t_close_paren || type == Token::Type::t_close_bracket
                || type == Token::Type::t_close_brace) {
                depth--;
            }

            if (in_default) {
                roles[i] = TokenRole::t_positioned;
            }
        }
    }

    // the head of an object-private function: back from its brace to whatever ended the item before
    // it. a `;`, `{` or `}` inside the head itself only stops the walk early, which keeps more positions
    void exempt_private_head(
        const TokenCollection &tokens,
        const FunctionDeclNode &fn,
        size_t open,
        std::vector<TokenRole> &roles
    )
    {
        const File *file = tokens.tokens[open].file;
        size_t start = open;

        while (start > 0) {
            const Token &previous = tokens.tokens[start - 1];

            if (previous.file != file || previous.type == Token::Type::t_semicolon
                || previous.type == Token::Type::t_open_brace || previous.type == Token::Type::t_close_brace) {
                break;
            }

            start--;
        }

        for (size_t i = start; i < open; i++) {
            demote(roles, i);
        }

        for (const VarDeclNode *arg : fn.args) {
            if (arg == nullptr || arg->init_expr == nullptr || !arg->token_varname.belongs_to(tokens)) {
                continue;
            }

            const size_t name = arg->token_varname.get_handle();
            if (name >= start && name < open) {
                keep_default_positioned(tokens, name + 1, open, roles);
            }
        }
    }

    // a type body's closing brace: the first `{` after the name, and the `}` that balances it
    void exempt_type_close(const TokenCollection &tokens, const TypeDeclNode &type, std::vector<TokenRole> &roles)
    {
        if (!type.name_token.has_value() || !type.name_token->belongs_to(tokens)) {
            return;
        }

        size_t i = type.name_token->get_handle() + 1;

        while (i < tokens.tokens.size() && !is_type(tokens, i, Token::Type::t_open_brace)) {
            if (is_type(tokens, i, Token::Type::t_semicolon)) {
                return;
            }

            i++;
        }

        int depth = 0;

        for (; i < tokens.tokens.size(); i++) {
            if (is_type(tokens, i, Token::Type::t_open_brace)) {
                depth++;
            }
            else if (is_type(tokens, i, Token::Type::t_close_brace) && --depth == 0) {
                demote(roles, i);
                return;
            }
        }
    }
}

uint64_t interface_digest(
    const Module &module,
    const ObjectPrivacy &privacy,
    const std::vector<std::pair<size_t, size_t>> &laws
)
{
    const TokenCollection &tokens = module.tokens;
    std::vector<TokenRole> roles(tokens.tokens.size(), TokenRole::t_positioned);

    for (const auto &[begin, end] : laws) {
        for (size_t i = begin; i < end && i < roles.size(); i++) {
            roles[i] = TokenRole::t_skipped;
        }
    }

    for (FunctionDeclNode *fn : module.nodes.of_type<FunctionDeclNode>()) {
        // a closure is inside its enclosing body, which is elided whole
        if (fn == nullptr || fn->is_closure || fn->declared_in.module != &module
            || !privacy.body_is_object_private(*fn)) {
            continue;
        }

        const auto span = written_body_span(*fn);
        if (!span.has_value() || !fn->body->token_brace->belongs_to(tokens)) {
            continue;
        }

        const auto [open, close] = *span;

        for (size_t i = open + 1; i < close; i++) {
            roles[i] = TokenRole::t_skipped;
        }

        exempt_private_head(tokens, *fn, open, roles);
        demote(roles, open);
        demote(roles, close);
    }

    for (TypeDeclNode *type : module.nodes.of_type<TypeDeclNode>()) {
        if (type != nullptr) {
            exempt_type_close(tokens, *type, roles);
        }
    }

    uint64_t digest = Compiler::k_fnv_offset_basis;
    const File *file = nullptr;

    for (size_t i = 0; i < tokens.tokens.size(); i++) {
        const Token &token = tokens.tokens[i];

        // a minted token is a function of the written ones around it
        if (token.minted || roles[i] == TokenRole::t_skipped) {
            continue;
        }

        if (token.file != file) {
            file = token.file;
            digest = Compiler::fnv1a64(
                file != nullptr ? file->get_path().filename().string() : std::string(), digest);
        }

        const auto type = static_cast<uint32_t>(token.type);
        digest = Compiler::fnv1a64(&type, sizeof(type), digest);
        digest = Compiler::fnv1a64(tokens.token_values[i], digest);
        digest = Compiler::fnv1a64("\0", 1, digest);

        if (roles[i] == TokenRole::t_positioned) {
            digest = Compiler::fnv1a64(&token.line, sizeof(token.line), digest);
            digest = Compiler::fnv1a64(&token.char_offset, sizeof(token.char_offset), digest);
        }
    }

    return digest;
}

};
