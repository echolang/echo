#include "Token.h"

#include <algorithm>
#include <cctype>

TokenReference TokenCollection::operator[](size_t index) const
{
    return TokenReference(*this, index);
}

TokenSlice TokenCollection::slice(size_t start, size_t end) const
{
    return TokenSlice{*this, start, end};
}

const TokenReference TokenSlice::start_ref() const
{
    return TokenReference(tokens, start_index);
}

const TokenReference TokenSlice::end_ref() const
{
    return TokenReference(tokens, end_index);
}

TokenSlice TokenReference::make_slice(size_t offset) const
{
    return tokens.slice(index, index + offset);
}

const std::string token_type_string(Token::Type type)
{
    switch (type) {
        case Token::Type::t_assign: return "assign (=)";
        case Token::Type::t_and: return "and (&)";
        case Token::Type::t_ref: return "ref (&)";
        case Token::Type::t_or: return "or (|)";
        case Token::Type::t_xor: return "xor (^)";
        case Token::Type::t_identifier: return "identifier";
        case Token::Type::t_semicolon: return "semicolon (;)";
        case Token::Type::t_colon: return "colon (:)";
        case Token::Type::t_ptr_of: return "ptr_of (:$)";
        case Token::Type::t_comma: return "comma (,)";
        case Token::Type::t_dot: return "dot (.)";
        case Token::Type::t_logical_and: return "logical_and (&&)";
        case Token::Type::t_logical_or: return "logical_or (||)";
        case Token::Type::t_logical_eq: return "logical_eq (==)";
        case Token::Type::t_logical_neq: return "logical_neq (!=)";
        case Token::Type::t_logical_leq: return "logical_leq (<=)";
        case Token::Type::t_logical_geq: return "logical_geq (>=)";
        case Token::Type::t_identical: return "identical (===)";
        case Token::Type::t_not_identical: return "not identical (!==)";
        case Token::Type::t_implies: return "implies (==>)";
        case Token::Type::t_iff: return "if and only if (<==>)";
        case Token::Type::t_accessorlr: return "accessorlr (->)";
        case Token::Type::t_op_shl: return "op_shl (<<)";
        case Token::Type::t_op_shr: return "op_shr (>>)";
        case Token::Type::t_op_inc: return "op_inc (++)";
        case Token::Type::t_op_dec: return "op_dec (--)";
        case Token::Type::t_op_add: return "op_add (+)";
        case Token::Type::t_op_sub: return "op_sub (-)";
        case Token::Type::t_op_mul: return "op_mul (*)";
        case Token::Type::t_op_div: return "op_div (/)";
        case Token::Type::t_op_mod: return "op_mod (%)";
        case Token::Type::t_op_pow: return "op_pow (**)";
        case Token::Type::t_qmark: return "qmark (?)";
        case Token::Type::t_qmark_qmark: return "null coalesce (??)";
        case Token::Type::t_optional_arrow: return "optional accessor (?->)";
        case Token::Type::t_double_arrow: return "double arrow (=>)";
        case Token::Type::t_exclamation: return "exclamation (!)";
        case Token::Type::t_tilde: return "tilde (~)";
        case Token::Type::t_open_angle: return "open_angle (<)";
        case Token::Type::t_close_angle: return "close_angle (>)";
        case Token::Type::t_open_paren: return "open_paren '('";
        case Token::Type::t_close_paren: return "close_paren ')'";
        case Token::Type::t_open_brace: return "open_brace '{'";
        case Token::Type::t_close_brace: return "close_brace '}'";
        case Token::Type::t_open_bracket: return "open_bracket '['";
        case Token::Type::t_close_bracket: return "close_bracket ']'";
        case Token::Type::t_hash: return "hash (#)";
        case Token::Type::t_string_literal: return "string_literal (\"\")";
        case Token::Type::t_string_interp_begin: return "string_interp_begin";
        case Token::Type::t_string_interp_middle: return "string_interp_middle";
        case Token::Type::t_string_interp_end: return "string_interp_end";
        case Token::Type::t_string_interp_spec: return "string_interp_spec";
        case Token::Type::t_integer_literal: return "integer_literal";
        case Token::Type::t_hex_literal: return "hex_literal";
        case Token::Type::t_binary_literal: return "binary_literal";
        case Token::Type::t_floating_literal: return "floating_literal";
        case Token::Type::t_bool_literal: return "bool_literal";
        case Token::Type::t_varname: return "varname";
        case Token::Type::t_const: return "const";
        case Token::Type::t_unknown: return "unknown";
        case Token::Type::t_echo: return "echo";
        case Token::Type::t_function: return "function";
        case Token::Type::t_return: return "return";
        case Token::Type::t_if: return "if";
        case Token::Type::t_guard: return "guard";
        case Token::Type::t_try: return "try";
        case Token::Type::t_else: return "else";
        case Token::Type::t_while: return "while";
        case Token::Type::t_for: return "for";
        case Token::Type::t_foreach: return "foreach";
        case Token::Type::t_break: return "break";
        case Token::Type::t_continue: return "continue";
        case Token::Type::t_namespace: return "namespace";
        case Token::Type::t_use: return "use";
        case Token::Type::t_namespace_sep: return "namespace_sep (::)";
        case Token::Type::t_ptr: return "ptr";
        case Token::Type::t_weak: return "weak";
        case Token::Type::t_strong: return "strong";
        case Token::Type::t_null: return "null";
        case Token::Type::t_struct: return "struct";
        case Token::Type::t_class: return "class";
        case Token::Type::t_interface: return "interface";
        case Token::Type::t_enum: return "enum";
        case Token::Type::t_case: return "case";
        case Token::Type::t_match: return "match";
        case Token::Type::t_extern: return "extern";
        case Token::Type::t_as: return "as";
        case Token::Type::t_destructor: return "destructor";
        case Token::Type::t_instanceof: return "instanceof";
        case Token::Type::t_mv: return "mv";
        case Token::Type::t_unsafe: return "unsafe";
        case Token::Type::t_private: return "private";
        case Token::Type::t_internal: return "internal";
        case Token::Type::t_public: return "public";
        case Token::Type::t_operator: return "operator";
        case Token::Type::t_test: return "test";
        case Token::Type::t_static: return "static";

        default: return "[undefined]";
    }
}

const std::string token_lit_symbol_string(const Token::Type type)
{
    switch (type) {
        case Token::Type::t_assign: return "=";
        case Token::Type::t_and: return "&";
        case Token::Type::t_ref: return "&";
        case Token::Type::t_or: return "|";
        case Token::Type::t_xor: return "^";
        case Token::Type::t_semicolon: return ";";
        case Token::Type::t_colon: return ":";
        case Token::Type::t_ptr_of: return ":$";
        case Token::Type::t_comma: return ",";
        case Token::Type::t_dot: return ".";
        case Token::Type::t_logical_and: return "&&";
        case Token::Type::t_logical_or: return "||";
        case Token::Type::t_logical_eq: return "==";
        case Token::Type::t_logical_neq: return "!=";
        case Token::Type::t_logical_leq: return "<=";
        case Token::Type::t_logical_geq: return ">=";
        case Token::Type::t_identical: return "===";
        case Token::Type::t_not_identical: return "!==";
        case Token::Type::t_implies: return "==>";
        case Token::Type::t_iff: return "<==>";
        case Token::Type::t_accessorlr: return "->";
        case Token::Type::t_op_shl: return "<<";
        case Token::Type::t_op_shr: return ">>";
        case Token::Type::t_op_inc: return "++";
        case Token::Type::t_op_dec: return "--";
        case Token::Type::t_op_add: return "+";
        case Token::Type::t_op_sub: return "-";
        case Token::Type::t_op_mul: return "*";
        case Token::Type::t_op_div: return "/";
        case Token::Type::t_op_mod: return "%";
        case Token::Type::t_op_pow: return "**";
        case Token::Type::t_qmark: return "?";
        case Token::Type::t_qmark_qmark: return "??";
        case Token::Type::t_optional_arrow: return "?->";
        case Token::Type::t_double_arrow: return "=>";
        case Token::Type::t_exclamation: return "!";
        case Token::Type::t_tilde: return "~";
        case Token::Type::t_open_angle: return "<";
        case Token::Type::t_close_angle: return ">";
        case Token::Type::t_open_paren: return "(";
        case Token::Type::t_close_paren: return ")";
        case Token::Type::t_open_brace: return "{";
        case Token::Type::t_close_brace: return "}";
        case Token::Type::t_open_bracket: return "[";
        case Token::Type::t_close_bracket: return "]";
        case Token::Type::t_hash: return "#";
        case Token::Type::t_const: return "const";
        case Token::Type::t_echo: return "echo";
        case Token::Type::t_function: return "function";
        case Token::Type::t_return: return "return";
        case Token::Type::t_if: return "if";
        case Token::Type::t_guard: return "guard";
        case Token::Type::t_try: return "try";
        case Token::Type::t_else: return "else";
        case Token::Type::t_while: return "while";
        case Token::Type::t_for: return "for";
        case Token::Type::t_foreach: return "foreach";
        case Token::Type::t_break: return "break";
        case Token::Type::t_continue: return "continue";
        case Token::Type::t_namespace: return "namespace";
        case Token::Type::t_use: return "use";
        case Token::Type::t_namespace_sep: return "::";
        case Token::Type::t_ptr: return "ptr";
        case Token::Type::t_weak: return "weak";
        case Token::Type::t_strong: return "strong";
        case Token::Type::t_null: return "null";
        case Token::Type::t_struct: return "struct";
        case Token::Type::t_class: return "class";
        case Token::Type::t_interface: return "interface";
        case Token::Type::t_enum: return "enum";
        case Token::Type::t_case: return "case";
        case Token::Type::t_match: return "match";
        case Token::Type::t_extern: return "extern";
        case Token::Type::t_as: return "as";
        case Token::Type::t_destructor: return "destructor";
        case Token::Type::t_instanceof: return "instanceof";
        case Token::Type::t_mv: return "mv";
        case Token::Type::t_unsafe: return "unsafe";
        case Token::Type::t_private: return "private";
        case Token::Type::t_internal: return "internal";
        case Token::Type::t_public: return "public";
        case Token::Type::t_operator: return "operator";
        case Token::Type::t_test: return "test";
        case Token::Type::t_static: return "static";

        default:
            assert(false && "undefined operator type");
            return "";
    }
}

bool Token::is_operator_type() const
{
    return is_one_of({
        Token::Type::t_assign,
        Token::Type::t_and,
        Token::Type::t_or,
        Token::Type::t_xor,
        Token::Type::t_open_paren,
        Token::Type::t_close_paren,
        Token::Type::t_qmark_qmark,
        Token::Type::t_logical_or,
        Token::Type::t_logical_and,
        Token::Type::t_logical_eq,
        Token::Type::t_logical_neq,
        Token::Type::t_open_angle,
        Token::Type::t_close_angle,
        Token::Type::t_logical_geq,
        Token::Type::t_logical_leq,
        Token::Type::t_identical,
        Token::Type::t_not_identical,
        Token::Type::t_implies,
        Token::Type::t_iff,
        Token::Type::t_op_shl,
        Token::Type::t_op_shr,
        Token::Type::t_op_add,
        Token::Type::t_op_sub,
        Token::Type::t_op_mul,
        Token::Type::t_op_div,
        Token::Type::t_op_mod,
        Token::Type::t_op_pow,
        Token::Type::t_op_inc,
        Token::Type::t_op_dec,
        // `!` and `~`, the prefix-only symbols the language spells - see AST::Operator::is_prefix_only.
        // `!=` is its own token and the lexer trie takes the longest match, so `!` never splits one
        Token::Type::t_exclamation,
        Token::Type::t_tilde
    });
}

bool token_spells_a_word(const std::string &value)
{
    if (value.empty()) {
        return false;
    }

    const unsigned char first = static_cast<unsigned char>(value.front());

    // a digit may not start one, so the first character is a different question from the rest
    if (std::isalpha(first) == 0 && first != '_') {
        return false;
    }

    return std::all_of(value.begin() + 1, value.end(), [](char c) {
        const unsigned char at = static_cast<unsigned char>(c);

        return std::isalnum(at) != 0 || at == '_';
    });
}

bool token_is_reserved_word(const std::string &spelling)
{
    if (spelling == "true" || spelling == "false") {
        return true;
    }

    // `::` sits among these in the enum, so the list is closed rather than a range
    static const Token::Type types[] = {
        Token::Type::t_const,
        Token::Type::t_echo,
        Token::Type::t_function,
        Token::Type::t_return,
        Token::Type::t_if,
        Token::Type::t_guard,
        Token::Type::t_try,
        Token::Type::t_else,
        Token::Type::t_while,
        Token::Type::t_for,
        Token::Type::t_foreach,
        Token::Type::t_break,
        Token::Type::t_continue,
        Token::Type::t_namespace,
        Token::Type::t_use,
        Token::Type::t_ptr,
        Token::Type::t_weak,
        Token::Type::t_strong,
        Token::Type::t_null,
        Token::Type::t_struct,
        Token::Type::t_class,
        Token::Type::t_interface,
        Token::Type::t_enum,
        Token::Type::t_case,
        Token::Type::t_match,
        Token::Type::t_extern,
        Token::Type::t_as,
        Token::Type::t_destructor,
        Token::Type::t_instanceof,
        Token::Type::t_mv,
        Token::Type::t_unsafe,
        Token::Type::t_private,
        Token::Type::t_internal,
        Token::Type::t_public,
        Token::Type::t_operator,
        Token::Type::t_test,
        Token::Type::t_static,
    };

    for (Token::Type type : types) {
        if (token_lit_symbol_string(type) == spelling) {
            return true;
        }
    }

    return false;
}
