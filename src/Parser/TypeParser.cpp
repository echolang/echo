#include "Parser/TypeParser.h"
#include "Parser/VisibilityParser.h"
#include "Parser/NamespaceParser.h"
#include "Parser/IfStatementParser.h"
#include "AST/ASTConstness.h"
#include "AST/ASTDeclarationOrigin.h"
#include "AST/ASTImport.h"
#include "AST/ASTNullability.h"
#include "AST/ASTValueType.h"
#include "AST/ASTInstantiation.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTSymbol.h"
#include "AST/ASTTypeParam.h"
#include "AST/ASTVisibility.h"
#include "AST/ASTIssue.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTConstantExpander.h"
#include "AST/FunctionDeclNode.h"
#include "AST/TypeAliasDeclNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>
#include <fmt/core.h>

namespace
{
    struct TypeNameSite
    {
        TokenReference token;
        AST::ValueType type;
        std::string spelling;
        const AST::TypeAliasDeclNode *alias = nullptr;
        const AST::DeclarationOrigin *hidden_origin = nullptr;

        TypeNameSite(const TokenReference &token, AST::ValueType type, std::string spelling = {})
            : token(token), type(std::move(type)), spelling(std::move(spelling))
        {}
    };

    // an unqualified type name as `reach` sees it: a `use` item first, then outward from `from`
    AST::Symbol *unqualified_type_seen_by(
        Parser::Payload &payload,
        const std::string &name,
        const AST::Namespace &from,
        const AST::Reach &reach
    )
    {
        if (const AST::ImportBinding *imp = AST::item_import_for(
            AST::file_of(payload.context),
            payload.collector,
            name
        )) {
            return payload.collector.namespaces.find_symbol(imp->target_name, *imp->target_namespace, reach);
        }

        return payload.collector.namespaces.find_symbol_in_scope(
            name,
            from,
            reach,
            AST::file_of(payload.context).private_namespace
        );
    }

    // a type name the filtered lookup missed, asked of every module: the origin of the declaration
    // an unfiltered lookup finds. unresolved_type_name_refusal words it
    const AST::DeclarationOrigin *hidden_type_origin(
        Parser::Payload &payload,
        const std::string &name,
        const AST::Namespace &from,
        bool qualified
    )
    {
        if (payload.reach().is_everything()) {
            return nullptr;
        }

        const AST::Symbol *symbol = qualified
            ? payload.collector.namespaces.find_symbol(name, from)
            : unqualified_type_seen_by(payload, name, from, AST::Reach::everything());

        if (symbol == nullptr || symbol->type() != AST::SymbolType::t_type
            || !symbol->node.has_type<AST::TypeDeclNode>()) {
            return nullptr;
        }

        return &symbol->node.get<AST::TypeDeclNode>().complex_type().declared_in;
    }

    AST::TypeDeclNode *nested_type_in_enclosing(Parser::Payload &payload, const std::string &name)
    {
        const AST::ComplexType *owner = Parser::enclosing_type_at(payload);
        return owner != nullptr ? owner->find_member_type_decl(name) : nullptr;
    }
};

AST::ComplexType *Parser::enclosing_type_at(Parser::Payload &payload)
{
    if (payload.context.self_struct_ptr != nullptr) {
        return &payload.context.self_struct_ptr->complex_type();
    }

    if (payload.context.current_function_ptr != nullptr) {
        return AST::enclosing_type_of(*payload.context.current_function_ptr);
    }

    return nullptr;
}

// the type grammar is mutually recursive: a generic argument is a type, and a type may be a
// generic application. both work on bare ValueTypes, only the public entry point makes a node
static std::optional<AST::ValueType> parse_value_type(
    Parser::Payload &payload,
    std::vector<TypeNameSite> *names,
    bool report = true
);
static AST::ValueType parse_ref_suffix(Parser::Payload &payload, AST::ValueType type);
static AST::ValueType parse_generic_application(
    Parser::Payload &payload,
    AST::TypeDeclNode *template_decl,
    const TokenReference &name_token,
    std::vector<TypeNameSite> *names
);
static AST::ValueType apply_type_alias(
    Parser::Payload &payload,
    const AST::TypeAliasDeclNode &alias,
    const TokenReference &name_token,
    std::vector<TypeNameSite> *names
);

AST::Symbol *Parser::find_unqualified_type(Parser::Payload &payload, const std::string &name, const AST::Namespace &from)
{
    return unqualified_type_seen_by(payload, name, from, payload.reach());
}

bool Parser::starts_callable_type(Parser::Cursor &cursor, size_t offset)
{
    // the `<` is what tells it from a *declaration*, which has an identifier there, and from a closure
    // literal, which has a `(`. one token of lookahead, and the three spellings cannot overlap
    return cursor.peek_is_type(offset, Token::Type::t_function) &&
        cursor.peek_is_type(offset + 1, Token::Type::t_open_angle);
}

bool Parser::starts_c_function_type(Parser::Cursor &cursor, size_t offset)
{
    return cursor.peek_is_type(offset, Token::Type::t_extern)
        && starts_callable_type(cursor, offset + 1);
}

bool Parser::can_parse_type(Parser::Payload &payload)
{
    // a type can be preceded by a const keyword
    size_t offset = 0;
    if (payload.cursor.is_type(Token::Type::t_const)) {
        offset++;
    }

    // a type can be an identifier, or one of the two type constructors the compiler spells
    if (
        payload.cursor.peek_is_type(offset, Token::Type::t_identifier) ||
        payload.cursor.peek_is_type(offset, Token::Type::t_ptr) ||
        payload.cursor.peek_is_type(offset, Token::Type::t_weak)
    ) {
        return true;
    }

    return starts_c_function_type(payload.cursor, offset)
        || starts_callable_type(payload.cursor, offset);
}

// consumes every trailing `?`. skip_type_shape and parse_nullable_suffix both call this, so `Foo? $x`
// cannot scan as a declaration in one walk and not the other. `T??` is `T?`
static bool skip_nullable_suffix(Parser::Cursor &cursor)
{
    bool seen = false;

    while (cursor.is_type(Token::Type::t_qmark)) {
        cursor.skip();
        seen = true;
    }

    return seen;
}

static bool cursor_is_integer_literal(Parser::Cursor &cursor)
{
    return cursor.is_type(Token::Type::t_integer_literal)
        || cursor.is_type(Token::Type::t_hex_literal)
        || cursor.is_type(Token::Type::t_binary_literal);
}

bool Parser::skip_type_shape(Parser::Cursor &cursor);
bool Parser::skip_type_arguments(Parser::Cursor &cursor);

// skips a comma-separated list of type shapes, up to but not through whatever closes it. the grammar
// has two such lists - a callable's parameters and a generic argument list - and they differ in
// nothing but `is_end`, so the trailing-comma rule is decided here once for both
template <typename IsEnd>
static bool skip_type_list(Parser::Cursor &cursor, IsEnd is_end)
{
    while (!is_end(cursor)) {
        if (cursor.is_done() || !skip_type_shape(cursor)) {
            return false;
        }

        if (cursor.is_type(Token::Type::t_comma)) {
            cursor.skip();
        } else if (!is_end(cursor)) {
            return false;
        }
    }

    return true;
}

// skip `<Arg, ...>` if the cursor sits on `<`. a generic argument is a type or a const integer,
// the same list skip_type_shape and parse_type_arguments both walk
bool Parser::skip_type_arguments(Parser::Cursor &cursor)
{
    if (!cursor.is_type(Token::Type::t_open_angle)) {
        return true;
    }

    cursor.skip();

    while (!cursor.is_generic_close()) {
        if (cursor_is_integer_literal(cursor)) {
            cursor.skip();
        } else if (cursor.is_done() || !skip_type_shape(cursor)) {
            return false;
        }

        if (cursor.is_type(Token::Type::t_comma)) {
            cursor.skip();
        } else if (!cursor.is_generic_close()) {
            return false;
        }
    }

    cursor.consume_generic_close();
    return true;
}

// advances past one type if the tokens form one. shape only: no lookup, no nodes. mirrors
// parse_value_type, including the cursor's `>>` split, so `Box<Box<int32>>` ends in one place
bool Parser::skip_type_shape(Parser::Cursor &cursor)
{
    if (cursor.is_type(Token::Type::t_const)) {
        cursor.skip();
    }

    // `extern function<R(P...)>` is the callable shape with one more word in front. skip the
    // `extern` and fall into the same walk, so the two cannot disagree about where the type ends
    if (Parser::starts_c_function_type(cursor)) {
        cursor.skip();
    }

    // `function<R(P...)>`, walked in the same shape-only way: the return type, then a parenthesised
    // parameter list. the angle brackets close through the cursor's `>>` split like every other
    // argument list, so `function<void(ptr<Box<int32>>)>` ends in one place here and in
    // parse_value_type
    if (Parser::starts_callable_type(cursor)) {
        cursor.skip(2);

        if (!skip_type_shape(cursor)) {
            return false;
        }

        if (!cursor.is_type(Token::Type::t_open_paren)) {
            return false;
        }
        cursor.skip();

        if (!skip_type_list(cursor, [](Parser::Cursor &c) { return c.is_type(Token::Type::t_close_paren); })) {
            return false;
        }

        cursor.skip(); // the close paren

        if (!cursor.is_generic_close()) {
            return false;
        }
        cursor.consume_generic_close();
    }
    // `ptr<T>` and `weak<T>` are type constructors, so they recurse on their argument exactly as the
    // parser does. one arm because their *shape* is identical - what differs is only which ValueType
    // parse_value_type builds, and whether the argument has to be a class, neither of which is a shape
    else if (cursor.is_type(Token::Type::t_ptr) || cursor.is_type(Token::Type::t_weak)) {
        cursor.skip();

        if (!cursor.is_type(Token::Type::t_open_angle)) {
            return false;
        }
        cursor.skip();

        if (!skip_type_shape(cursor) || !cursor.is_generic_close()) {
            return false;
        }
        cursor.consume_generic_close();
    }
    else {
        // an optionally qualified name, `a::b::Foo`
        while (cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_namespace_sep })) {
            cursor.skip(2);
        }

        if (!cursor.is_type(Token::Type::t_identifier)) {
            return false;
        }
        cursor.skip();

        // a generic application, `Foo<Arg, Arg>`. this needs no reinterpretation the way `->name<` does, and
        // no longer because a bare identifier could not be a value operand - a compile-time constant is one,
        // so `MAX < $n` reaches here at a statement head. It declines anyway, and for a sturdier reason: the
        // list below is a list of *type shapes*, and a `$n` is not one, so the scan fails and the statement
        // is not read as a declaration
        if (!skip_type_arguments(cursor)) {
            return false;
        }

        // `Page<int32>::Moon`: the application is the owner, then a nested type. `World::Moon` is
        // already consumed by the `identifier ::` walk above, which cannot see a `<` in the owner
        while (cursor.is_type_sequence(0, { Token::Type::t_namespace_sep, Token::Type::t_identifier })) {
            cursor.skip(2);
            if (!skip_type_arguments(cursor)) {
                return false;
            }
        }
    }

    // `T[N]` postfix, before `?` and `&`, so `int32[4]&` is a borrow of four ints
    while (cursor.is_type(Token::Type::t_open_bracket)) {
        cursor.skip();

        if (!cursor_is_integer_literal(cursor) && !cursor.is_type(Token::Type::t_identifier)) {
            return false;
        }
        cursor.skip();

        if (!cursor.is_type(Token::Type::t_close_bracket)) {
            return false;
        }
        cursor.skip();
    }

    // the nullable suffix, then the borrow suffix, in that order and in either of the two spellings the
    // lexer produces for the latter (see parse_ref_suffix). the order has to match parse_value_type's
    skip_nullable_suffix(cursor);

    if (cursor.is_type(Token::Type::t_ref) || cursor.is_type(Token::Type::t_and)) {
        cursor.skip();
    }

    return true;
}

bool Parser::constdecl_omits_its_type(Parser::Cursor &cursor)
{
    // `NAME =` or `NAME ;`. The second is a constant with no value, claimed here so that parse_constdecl is
    // the one that gets to say so rather than the type parser failing on a `;`
    return cursor.is_type(Token::Type::t_identifier)
        && (cursor.peek_is_type(1, Token::Type::t_assign) || cursor.peek_is_type(1, Token::Type::t_semicolon));
}

bool Parser::starts_constdecl(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    if (!cursor.is_type(Token::Type::t_const)) {
        return false;
    }

    // the scan moves the cursor and puts it back, snapshot-restored for skip_type_shape's '>>' reason
    const auto snapshot = cursor.snapshot();
    cursor.skip(); // the `const`

    // **the typed form first.** `const usize MAX` - a whole type followed by a bare identifier.
    //
    // the order is the content: on `const MAX = 1` the shape scan happily eats `MAX` as a type name and
    // then finds `=` rather than an identifier, so it declines and the untyped arm below answers. Reversed,
    // the untyped arm would never be reached for anything typed
    const auto after_const = cursor.snapshot();
    if (skip_type_shape(cursor) && cursor.is_type(Token::Type::t_identifier)) {
        cursor.restore(snapshot);
        return true;
    }
    cursor.restore(after_const);

    // the untyped form, through the same predicate parse_constdecl reads to decide whether to parse a type -
    // one answer to "which spelling is this", not two that could drift
    const bool is_const_decl = constdecl_omits_its_type(cursor);

    cursor.restore(snapshot);

    return is_const_decl;
}

bool Parser::starts_vardecl(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    // **`static` is a modifier and never the declaration**, so it is skipped and the question asked of
    // what follows. it is safe to skip unconditionally: `static` is a reserved word, so nothing else in
    // the grammar can begin with one, and `static function` was already claimed by starts_funcdecl -
    // which the struct-body dispatch asks ahead of this, exactly as it asks starts_constdecl
    //
    // scanned rather than consumed, because all four predicates read from the statement's head and a
    // consumed modifier would leave the three that answer no looking at the wrong token
    if (cursor.is_type(Token::Type::t_static)) {
        const auto before_modifier = cursor.snapshot();
        cursor.skip();
        const bool is_decl = starts_vardecl(payload);
        cursor.restore(before_modifier);

        return is_decl;
    }

    // `const`, `ptr` and `weak` begin nothing else at a statement head, so they answer without a scan.
    // that keeps a malformed one reported by parse_varexpr, which knows what it was reading,
    // rather than by the statement dispatch's catch-all
    //
    // `weak` is only *almost* true here: `weak($obj)` is an expression too. it is still safe, because a
    // declaration is the reading that needs the whole statement and the expression form is reached from
    // parse_varexpr either way - see the arm in ExprParser
    // `const` is the one of the three that begins something else after all - and it begins **two** other
    // things, not one. a **compile-time constant**, which differs only in carrying no `$` on its name, and
    // a **compile-time branch**, `const if (...)`. Deferring to both predicates rather than answering yes
    // outright is what keeps the three a genuine partition - every dispatch site asks the other two first,
    // and a site that did not would otherwise read `const MAX = 100;` as a declaration whose name token is
    // a `=`, or `const if (X) { }` as one whose name token is a `(`
    if (cursor.is_type(Token::Type::t_const)) {
        return !starts_constdecl(payload) && !starts_const_if(cursor);
    }

    if (cursor.is_type(Token::Type::t_ptr)
        || cursor.is_type_sequence(0, { Token::Type::t_weak, Token::Type::t_open_angle })) {
        return true;
    }

    // the inferred form, `$x = ...`, which has no type to scan
    if (cursor.is_type_sequence(0, { Token::Type::t_varname, Token::Type::t_assign })) {
        return true;
    }

    // everything else is a declaration exactly when a whole type is followed by a variable name.
    // one scan rather than a list of token sequences: the list had an arm per spelling and no arm
    // for a generic application at all, so `Q<int32> $q` fell through to the call statement branch
    // and was read as a constructor call whose `(` never arrives - and the struct member loop asks
    // this same question, which is why a property failed identically
    //
    // the scan moves the cursor and puts it back. the snapshot carries the '>>' split state, so a
    // rolled-back `Box<Box<int32>>` leaves nothing behind for the real parse to trip on
    const auto snapshot = cursor.snapshot();
    const bool is_decl = skip_type_shape(cursor) && cursor.is_type(Token::Type::t_varname);
    cursor.restore(snapshot);

    return is_decl;
}

AST::ValueType get_primitive_type(const std::string &types_string)
{
    if (types_string == "int") {
        return AST::ValueType(AST::ValueTypePrimitive::t_int32);
    } else if (types_string == "int8") {
        return AST::ValueType(AST::ValueTypePrimitive::t_int8);
    } else if (types_string == "int16") {
        return AST::ValueType(AST::ValueTypePrimitive::t_int16);
    } else if (types_string == "int32") {
        return AST::ValueType(AST::ValueTypePrimitive::t_int32);
    } else if (types_string == "int64") {
        return AST::ValueType(AST::ValueTypePrimitive::t_int64);
    } else if (types_string == "uint") {
        return AST::ValueType(AST::ValueTypePrimitive::t_uint32);
    } else if (types_string == "uint8") {
        return AST::ValueType(AST::ValueTypePrimitive::t_uint8);
    } else if (types_string == "uint16") {
        return AST::ValueType(AST::ValueTypePrimitive::t_uint16);
    } else if (types_string == "uint32") {
        return AST::ValueType(AST::ValueTypePrimitive::t_uint32);
    } else if (types_string == "uint64") {
        return AST::ValueType(AST::ValueTypePrimitive::t_uint64);
    } else if (types_string == "usize") {
        return AST::ValueType(AST::ValueTypePrimitive::t_usize);
    } else if (types_string == "isize") {
        return AST::ValueType(AST::ValueTypePrimitive::t_isize);
    } else if (types_string == "float") {
        return AST::ValueType(AST::ValueTypePrimitive::t_float32);
    } else if (types_string == "float32") {
        return AST::ValueType(AST::ValueTypePrimitive::t_float32);
    } else if (types_string == "float64") {
        return AST::ValueType(AST::ValueTypePrimitive::t_float64);
    } else if (types_string == "bool") {
        return AST::ValueType(AST::ValueTypePrimitive::t_bool);
    } else if (types_string == "void") {
        return AST::ValueType(AST::ValueTypePrimitive::t_void);
    }

    return AST::ValueType::make_unknown();
}

bool Parser::is_primitive_type_name(const std::string &name)
{
    return !get_primitive_type(name).is_unknown();
}

// expands a named constraint alias (e.g. `numeric`) into the set of concrete types it
// covers, or nullopt if `name` is not a known alias. the sets are derived from the existing
// ValueType category predicates so they stay in sync with the type system automatically
static std::optional<std::vector<AST::ValueType>> expand_type_alias(const std::string &name)
{
    // the primitives an alias may enumerate over (no void/complex)
    static const AST::ValueTypePrimitive all_primitives[] = {
        AST::ValueTypePrimitive::t_int8, AST::ValueTypePrimitive::t_int16,
        AST::ValueTypePrimitive::t_int32, AST::ValueTypePrimitive::t_int64,
        AST::ValueTypePrimitive::t_uint8, AST::ValueTypePrimitive::t_uint16,
        AST::ValueTypePrimitive::t_uint32, AST::ValueTypePrimitive::t_uint64,
        AST::ValueTypePrimitive::t_usize, AST::ValueTypePrimitive::t_isize,
        AST::ValueTypePrimitive::t_float32, AST::ValueTypePrimitive::t_float64,
        AST::ValueTypePrimitive::t_bool,
    };

    bool (AST::ValueType::*pred)() const = nullptr;
    if (name == "numeric") {
        pred = &AST::ValueType::is_numeric_type;
    } else if (name == "integer") {
        pred = &AST::ValueType::is_integer_type;
    } else if (name == "signed") {
        pred = &AST::ValueType::is_signed_integer;
    } else if (name == "unsigned") {
        pred = &AST::ValueType::is_unsigned_integer;
    } else if (name == "floating") {
        pred = &AST::ValueType::is_floating_type;
    } else {
        return std::nullopt;
    }

    std::vector<AST::ValueType> out;
    for (auto primitive : all_primitives) {
        AST::ValueType value(primitive);
        if ((value.*pred)()) {
            out.push_back(value);
        }
    }
    return out;
}

// the target a use of `alias` reads, or null - recording the deferral while the alias step has not got to it
static const AST::TypeNode *alias_target_for(Parser::Payload &payload, const AST::TypeAliasDeclNode &alias)
{
    if (alias.resolution == AST::TypeAliasResolution::t_unresolved) {
        payload.alias_pending = true;
    }

    return alias.resolved_target();
}

// resolves a single constraint atom to the set of concrete types it admits. an atom is an
// alias, a primitive, or a user struct/class name. returns nullopt if it resolves to none
//
// a generic *application* (`contract::iterable<int32>`) is not resolved here - it is handed to
// Parser::parse_type by the caller, which owns every spelling of a type including the arity check and the
// `>>` split. this stays the bare-name rule
static std::optional<std::vector<AST::ValueType>> resolve_constraint_atom(Parser::Payload &payload, const std::string &name)
{
    if (auto alias = expand_type_alias(name)) {
        return alias;
    }

    // an open predicate and no list: a program's own struct may be one
    if (name == "plain") {
        return std::vector<AST::ValueType>{ AST::ValueType::make_plain_kind_constraint() };
    }

    auto primitive = get_primitive_type(name);
    if (primitive.is_primitive()) {
        return std::vector<AST::ValueType>{ primitive };
    }

    // the namespace this constraint is *written* in, searched outward - so a block-local type is
    // nameable inside the block that declared it and a file-scope one still resolves from inside a block
    auto symbol = find_unqualified_type(payload, name, *payload.context.current_namespace);
    if (symbol && symbol->type() == AST::SymbolType::t_type) {
        auto *decl = symbol->node.unsafe_ptr<AST::TypeDeclNode>();
        refuse_invisible_type(payload, *decl, payload.cursor.current());
        return std::vector<AST::ValueType>{ decl->value_type() };
    }

    if (symbol && symbol->type() == AST::SymbolType::t_alias) {
        auto *alias = symbol->node.unsafe_ptr<AST::TypeAliasDeclNode>();
        refuse_invisible_type(payload, *alias, payload.cursor.current());

        const AST::TypeNode *target = alias_target_for(payload, *alias);

        if (alias->is_generic() || target == nullptr) {
            return std::nullopt;
        }

        return std::vector<AST::ValueType>{ target->type };
    }

    return std::nullopt;
}

// `Owner::Nested` in type position. a nested type lives on its owner rather than in a namespace, so
// the `A::B` prefix has to be tried as a type as well as a namespace - this is the type half.
//
// it commits to consuming only once the leading identifier is *known* to name a type, so an ordinary
// `a::b::Foo` walk reaches the namespace path below with the cursor untouched. the loop is what makes
// `A::B::C` nest twice.
//
// only an unqualified owner is recognised: `text::string::view` would need the namespace resolved
// first, and Parser::parse_namespace consumes `identifier ::` runs greedily. that is a real hole and
// not one this needs - a nested type is reached through its owner, and an owner is a plain type name
// wherever it is in scope
static AST::TypeDeclNode *try_parse_member_type_chain(
    Parser::Payload &payload,
    std::optional<TokenReference> &out_name,
    std::vector<TypeNameSite> *names,
    bool report
)
{
    auto &cursor = payload.cursor;

    if (!cursor.is_type(Token::Type::t_identifier)) {
        return nullptr;
    }

    // `Owner::Nested`, or `Page<int32>::Moon` after the alias (or type) is applied. the cheap
    // `identifier ::` shape, or `identifier <...>` that lands on `::` after skipping the args
    if (!cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_namespace_sep })) {
        if (!cursor.peek_is_type(1, Token::Type::t_open_angle)) {
            return nullptr;
        }

        const auto peek = cursor.snapshot();
        cursor.skip();
        const bool applied_then_nested = Parser::skip_type_arguments(cursor)
            && cursor.is_type(Token::Type::t_namespace_sep);
        cursor.restore(peek);

        if (!applied_then_nested) {
            return nullptr;
        }
    }

    // the namespace this type is written in, the same rule resolve_constraint_atom above states.
    // searched *outward* from it, so an owner written unqualified is found wherever it is in scope -
    // including from inside another nested type's body, which parses in a namespace named after its own
    // owner, and including a block-local owner declared beside this use
    auto *symbol = find_unqualified_type(
        payload,
        cursor.current().value(),
        *payload.context.current_namespace
    );

    if (symbol == nullptr || !symbol->names_type()) {
        return nullptr;
    }

    // snapshot/restore, the idiom parse_member_call and starts_vardecl already use for exactly this
    // ambiguity: a name can be both a type and a namespace, and every failure below leaves the caller
    // to try the namespace-qualified path. consuming irreversibly here left the cursor mid-name and
    // turned one mis-resolved `A::B` into a cascade of unrelated diagnostics
    const TokenReference owner_token = cursor.current();
    const auto start = cursor.snapshot();

    AST::TypeDeclNode *owner = nullptr;
    const AST::ComplexType *owner_ct = nullptr;
    const AST::TypeAliasDeclNode *owner_alias = nullptr;
    AST::ValueType owner_value;
    std::string owner_display;
    std::vector<TypeNameSite> applied;

    cursor.skip(); // the owner name

    if (symbol->type() == AST::SymbolType::t_type) {
        owner = symbol->node.unsafe_ptr<AST::TypeDeclNode>();
        owner_display = owner->namespaced_type_name();
        refuse_invisible_type(payload, *owner, owner_token);

        if (cursor.is_type(Token::Type::t_open_angle)) {
            owner_value = parse_generic_application(payload, owner, owner_token, &applied);
            if (!owner_value.has_complex_type()) {
                cursor.restore(start);
                return nullptr;
            }

            owner_ct = owner_value.get_complex_type()->template_or_self();
        }
        else {
            owner_value = owner->value_type();
            owner_ct = &owner->complex_type();
        }
    }
    else {
        owner_alias = symbol->node.unsafe_ptr<AST::TypeAliasDeclNode>();
        owner_display = owner_alias->name();
        refuse_invisible_type(payload, *owner_alias, owner_token);

        // a generic alias without its arguments is not this production: `Page::Moon` leaves
        // the tokens for the namespace walk, the same silence a missing type-name would
        if (owner_alias->is_generic() && !cursor.is_type(Token::Type::t_open_angle)) {
            cursor.restore(start);
            return nullptr;
        }

        owner_value = apply_type_alias(payload, *owner_alias, owner_token, &applied);
        if (!owner_value.has_complex_type()) {
            cursor.restore(start);
            return nullptr;
        }

        owner_ct = owner_value.get_complex_type()->template_or_self();
    }

    if (!cursor.is_type(Token::Type::t_namespace_sep)) {
        cursor.restore(start);
        return nullptr;
    }

    cursor.skip(); // the `::`

    std::vector<TypeNameSite> pending;
    pending.emplace_back(owner_token, owner_value);
    pending.back().alias = owner_alias;

    while (true) {
        if (!cursor.is_type(Token::Type::t_identifier)) {
            payload.collect_unexpected_token(Token::Type::t_identifier);
            cursor.restore(start);
            return nullptr;
        }

        auto name_token = cursor.current();

        // the *local* table: an owner reached by name is a declaration, never an instantiation, so
        // there is nothing for AST::find_member_type's redirect to do here
        AST::TypeDeclNode *nested = owner_ct->find_member_type_decl(name_token.value());

        if (nested == nullptr) {
            if (report) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(name_token),
                    fmt::format("'{}' has no nested type '{}'.", owner_display, name_token.value())
                );
            }

            cursor.restore(start);
            return nullptr;
        }

        owner = nested;
        owner_ct = &nested->complex_type();
        owner_display = nested->namespaced_type_name();
        pending.emplace_back(name_token, nested->value_type());
        out_name.emplace(name_token); // TokenReference has no copy assignment
        cursor.skip();

        // another `::` continues the chain
        if (!cursor.is_type_sequence(0, { Token::Type::t_namespace_sep, Token::Type::t_identifier })) {
            if (names != nullptr) {
                for (const TypeNameSite &site : applied) {
                    names->emplace_back(site.token, site.type);
                    names->back().alias = site.alias;
                }
                for (const TypeNameSite &site : pending) {
                    names->emplace_back(site.token, site.type);
                    names->back().alias = site.alias;
                }
            }

            return owner;
        }

        cursor.skip(); // the `::`
    }
}

// an integer token of any radix the lexer produces. `t_absent` leaves the cursor;
// `t_invalid` has consumed the token and the caller reports
enum class IntegerConstRead
{
    t_absent,
    t_ok,
    t_invalid,
};

static IntegerConstRead take_integer_const(
    Parser::Payload &payload,
    AST::IntegerTokenBits &bits
)
{
    auto &cursor = payload.cursor;
    if (!cursor_is_integer_literal(cursor)) {
        return IntegerConstRead::t_absent;
    }

    const TokenReference token = cursor.current();
    cursor.skip();

    const std::optional<AST::IntegerTokenBits> parsed = AST::integer_token_bits(token);
    if (!parsed.has_value()) {
        return IntegerConstRead::t_invalid;
    }

    bits = *parsed;
    return IntegerConstRead::t_ok;
}

// an in-scope value parameter at the cursor. does not consume a type-parameter name
static const AST::TypeParamDecl *take_value_param(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;
    if (!cursor.is_type(Token::Type::t_identifier)) {
        return nullptr;
    }

    const AST::TypeParamDecl *named = payload.context.find_type_param(cursor.current().value());
    if (named == nullptr || !named->is_value_param()) {
        return nullptr;
    }

    cursor.skip();
    return named;
}

// a const-generic argument: an integer literal (untyped - intern specialises it onto the
// parameter), or a value parameter in scope. reports and answers unknown when the slot needed
// a value and did not get one
static AST::ValueType parse_const_generic_arg(
    Parser::Payload &payload,
    const AST::TypeParamDecl *param,
    const TokenReference &at
)
{
    auto &cursor = payload.cursor;
    const bool was_integer = cursor_is_integer_literal(cursor);
    const TokenReference integer_token = was_integer ? cursor.current() : at;
    AST::IntegerTokenBits bits;

    switch (take_integer_const(payload, bits)) {
    case IntegerConstRead::t_ok:
        // overflow is asked here because this is the token; intern/allows is the owner of
        // whether the bits *fit*, and of which primitive they become
        if (param != nullptr && !AST::const_generic_token_fits(param->value_type, bits)) {
            payload.collector.collect_issue<AST::Issue::IntegerOverflow>(
                payload.context.code_ref(integer_token),
                AST::const_generic_token_refusal(param->value_type, bits)
            );
            return AST::ValueType::make_unknown();
        }

        return AST::intern_const_generic_token(bits);

    case IntegerConstRead::t_invalid:
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(integer_token),
            "This integer is not a valid const generic argument"
        );
        return AST::ValueType::make_unknown();

    case IntegerConstRead::t_absent:
        break;
    }

    if (const AST::TypeParamDecl *named = take_value_param(payload)) {
        return AST::ValueType::make_type_param(named);
    }

    payload.collector.collect_issue<AST::Issue::GenericError>(
        payload.context.code_ref(at),
        fmt::format(
            "Type parameter '{}' is a value of type '{}', not a type",
            param != nullptr ? param->name : "<value>",
            param != nullptr ? param->value_type.get_type_desciption() : "usize"
        )
    );

    if (!cursor.is_done() && !cursor.is_generic_close() && !cursor.is_type(Token::Type::t_comma)) {
        cursor.skip();
    }

    return AST::ValueType::make_unknown();
}

static std::optional<AST::ValueType> parse_simd_type(
    Parser::Payload &payload,
    std::vector<TypeNameSite> *names,
    bool is_const
)
{
    auto &cursor = payload.cursor;
    const TokenReference at = cursor.current();
    cursor.skip(); // `simd`

    cursor.skip(); // `<`

    auto element = parse_value_type(payload, names);
    if (!element.has_value()) {
        return std::nullopt;
    }

    if (!cursor.is_type(Token::Type::t_comma)) {
        payload.collect_unexpected_token(Token::Type::t_comma);
        return std::nullopt;
    }

    cursor.skip();

    AST::ValueType length = AST::ValueType::make_unknown();
    const bool was_integer = cursor_is_integer_literal(cursor);
    const TokenReference integer_token = was_integer ? cursor.current() : at;
    AST::IntegerTokenBits bits;

    switch (take_integer_const(payload, bits)) {
    case IntegerConstRead::t_ok:
        if (!AST::const_generic_token_fits(AST::ValueType(AST::ValueTypePrimitive::t_usize), bits)) {
            payload.collector.collect_issue<AST::Issue::IntegerOverflow>(
                payload.context.code_ref(integer_token),
                AST::const_generic_token_refusal(
                    AST::ValueType(AST::ValueTypePrimitive::t_usize),
                    bits
                )
            );
            return std::nullopt;
        }
        length = AST::ValueType::make_const_value(
            AST::ValueTypePrimitive::t_usize,
            AST::integer_token_stored_bits(bits)
        );
        break;

    case IntegerConstRead::t_invalid:
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(integer_token),
            "This integer is not a valid lane count"
        );
        return std::nullopt;

    case IntegerConstRead::t_absent:
        if (const AST::TypeParamDecl *named = take_value_param(payload)) {
            length = AST::ValueType::make_type_param(named);
        } else {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(at),
                "Expected a lane count after the comma - a compile-time integer or a value parameter"
            );
            return std::nullopt;
        }
        break;
    }

    if (!cursor.is_generic_close()) {
        payload.collect_unexpected_token(Token::Type::t_close_angle);
        return std::nullopt;
    }

    cursor.consume_generic_close();

    auto built = AST::ValueType::make_simd(element.value(), std::move(length));
    return parse_ref_suffix(payload, is_const ? AST::ValueType::make_const(built) : built);
}

static AST::ValueType parse_array_suffix(Parser::Payload &payload, AST::ValueType type)
{
    auto &cursor = payload.cursor;

    // `const T[N]` is an array nobody writes, the way `const array<T>` is, and not one of `const T`
    const bool is_const = type.is_const() && cursor.is_type(Token::Type::t_open_bracket);

    if (is_const) {
        type = AST::ValueType::make_mutable(type);
    }

    while (cursor.is_type(Token::Type::t_open_bracket)) {
        const TokenReference at = cursor.current();
        cursor.skip();

        AST::ValueType length = AST::ValueType::make_unknown();
        const bool was_integer = cursor_is_integer_literal(cursor);
        const TokenReference integer_token = was_integer ? cursor.current() : at;
        AST::IntegerTokenBits bits;

        switch (take_integer_const(payload, bits)) {
        case IntegerConstRead::t_ok:
            if (!AST::const_generic_token_fits(AST::ValueType(AST::ValueTypePrimitive::t_usize), bits)) {
                payload.collector.collect_issue<AST::Issue::IntegerOverflow>(
                    payload.context.code_ref(integer_token),
                    AST::const_generic_token_refusal(
                        AST::ValueType(AST::ValueTypePrimitive::t_usize),
                        bits
                    )
                );
                return AST::ValueType::make_unknown();
            }
            length = AST::ValueType::make_const_value(
                AST::ValueTypePrimitive::t_usize,
                AST::integer_token_stored_bits(bits)
            );
            break;

        case IntegerConstRead::t_invalid:
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(integer_token),
                "This integer is not a valid array length"
            );
            return AST::ValueType::make_unknown();

        case IntegerConstRead::t_absent:
            if (const AST::TypeParamDecl *named = take_value_param(payload)) {
                length = AST::ValueType::make_type_param(named);
            } else if (cursor.is_type(Token::Type::t_identifier)) {
                const bool named_constant = AST::find_constant(
                    payload.collector.namespaces,
                    cursor.current().value(),
                    payload.context.current_namespace,
                    /*qualified=*/false,
                    payload.reach(),
                    AST::file_of(payload.context).private_namespace
                ) != nullptr;

                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(cursor.current()),
                    named_constant
                        ? "Named constants are not supported as an array length yet - write a literal, or a value parameter"
                        : "An inline array's length must be a compile-time integer or a value parameter"
                );
                cursor.skip();
                // length stays unknown; still consume `]` so `$s` is the declaration, not a cascade
            } else {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(at),
                    "Expected an array length inside the brackets"
                );
                return AST::ValueType::make_unknown();
            }
            break;
        }

        if (!cursor.is_type(Token::Type::t_close_bracket)) {
            payload.collect_unexpected_token(Token::Type::t_close_bracket);
            return AST::ValueType::make_unknown();
        }
        cursor.skip();

        if (type.is_void()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(at),
                "void has no size, so it cannot be an array element"
            );
            return AST::ValueType::make_unknown();
        }

        type = AST::ValueType::make_inline_array(std::move(type), std::move(length));
    }

    return is_const ? AST::ValueType::make_const(type) : type;
}

// reads `<Arg, Arg, ...>` against `params`, cursor at the `<`. nullopt once reported
static std::optional<std::vector<AST::ValueType>> parse_type_arguments(
    Parser::Payload &payload,
    const std::vector<AST::TypeParamDecl *> &params,
    const std::string &display,
    const TokenReference &name_token,
    std::vector<TypeNameSite> *names
)
{
    auto &cursor = payload.cursor;

    cursor.skip(); // skip '<'

    std::vector<AST::ValueType> args;
    std::vector<TokenReference> arg_sites;
    while (!cursor.is_generic_close()) {
        if (cursor.is_done()) {
            payload.collector.collect_issue<AST::Issue::UnexpectedToken>(payload.context.code_ref(name_token), Token::Type::t_close_angle, Token::Type::t_unknown);
            return std::nullopt;
        }

        const size_t index = args.size();
        const AST::TypeParamDecl *slot = index < params.size() ? params[index] : nullptr;

        if (slot != nullptr && slot->is_value_param()) {
            args.push_back(parse_const_generic_arg(payload, slot, name_token));
            arg_sites.push_back(name_token);
        } else if (cursor_is_integer_literal(cursor)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cursor.current()),
                fmt::format(
                    "Type parameter '{}' of '{}' is a type, not a value",
                    slot != nullptr ? slot->name : std::to_string(index),
                    display
                )
            );
            arg_sites.push_back(cursor.current());
            cursor.skip();
            args.push_back(AST::ValueType::make_unknown());
        } else {
            const TokenReference arg_at = cursor.current();
            auto arg_type = parse_value_type(payload, names);
            if (!arg_type.has_value()) {
                return std::nullopt;
            }
            args.push_back(arg_type.value());
            arg_sites.push_back(arg_at);
        }

        if (cursor.is_type(Token::Type::t_comma)) {
            cursor.skip();
        } else if (!cursor.is_generic_close()) {
            payload.collect_unexpected_token(Token::Type::t_close_angle);
            return std::nullopt;
        }
    }

    cursor.consume_generic_close(); // consume '>' (splitting a '>>' if present)

    // a value argument that overflowed (or failed to parse) already reported. intern nothing
    for (const auto &arg : args) {
        if (arg.is_unknown()) {
            return std::nullopt;
        }
    }

    for (size_t i = 0; i < args.size(); i++) {
        if (auto refusal = AST::void_as_value_refusal(args[i])) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(name_token),
                std::move(refusal.value())
            );
            return std::nullopt;
        }

        // report at the argument, so `map<string, AssetRef>` points at AssetRef. returning
        // from the parse loop would leave `>` in the stream
        if (auto refusal = AST::bare_generic_type_refusal(args[i])) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(arg_sites[i]),
                std::move(refusal.value())
            );
            return std::nullopt;
        }
    }

    return args;
}

static bool type_arguments_fit(
    Parser::Payload &payload,
    const std::vector<AST::TypeParamDecl *> &params,
    const std::vector<AST::ValueType> &args,
    const std::string &display,
    const TokenReference &name_token
)
{
    if (params.empty() || params.size() != args.size()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(name_token),
            "Wrong number of type arguments for generic type '" + display + "'"
        );
        return false;
    }

    // enforce any type-parameter constraints on the explicit arguments (e.g. `Vec<bool>` where
    // `Vec<T: numeric>`), by the same rule that judges a generic *call*'s inferred arguments - only
    // the message differs, because this one names a type rather than a function
    // the registry substitutes an atom that names one of these parameters (`T : Cmp<T>`),
    // which is still the parameter until this application binds it
    const AST::ConstraintJudgement judged = AST::first_constraint_violation(
        params,
        args,
        payload.collector.type_registry
    );

    if (judged.violation.has_value()) {
        const size_t violation = *judged.violation;
        const auto *param = params[violation];

        if (param->is_value_param() && args[violation].is_const_value()) {
            const AST::IntegerTokenBits written = AST::bits_of_const_value(args[violation]);
            if (!AST::const_generic_token_fits(param->value_type, written)) {
                payload.collector.collect_issue<AST::Issue::IntegerOverflow>(
                    payload.context.code_ref(name_token),
                    AST::const_generic_token_refusal(param->value_type, written)
                );
                return false;
            }
        }

        // a named type in the declaration pass may not have registered `: Interface`
        // yet (`Hasher` above `Sha256State`). TypeChecker re-asks once every file is in
        if (payload.pass == Parser::Pass::t_declarations && args[violation].has_complex_type()) {
            return true;
        }

        payload.collector.collect_issue<AST::Issue::UnsatisfiedTypeConstraint>(
            payload.context.code_ref(name_token),
            AST::unsatisfied_constraint_sentence(
                param->name,
                display,
                param->constraint_spelling,
                param->constraint,
                args[violation]
            )
        );
        return false;
    }

    return true;
}

// parses `<Arg, Arg, ...>` (cursor positioned at the opening `<`) as generic type arguments
// applied to `template_decl`, and returns the interned application ValueType. Arguments are
// themselves types, so nesting (Foo<Bar<int>>) falls out of the recursion into parse_type
static AST::ValueType parse_generic_application(
    Parser::Payload &payload,
    AST::TypeDeclNode *template_decl,
    const TokenReference &name_token,
    std::vector<TypeNameSite> *names
)
{
    AST::ComplexType *template_ct = template_decl->value_type().get_complex_type();
    const std::string display = template_ct->name.value_or(name_token.value());
    const std::vector<AST::TypeParamDecl *> &params = template_ct->type_parameters;

    const auto args = parse_type_arguments(payload, params, display, name_token, names);

    if (!args.has_value() || !type_arguments_fit(payload, params, args.value(), display, name_token)) {
        return AST::ValueType::make_unknown();
    }

    // the instance carries the template's kind, so make_complex answers `Box<int32>` the same way it
    // answers `Box` - no need to ask the declaration which it was
    auto *inst = payload.collector.type_registry.get_or_create_instantiation(template_ct, args.value());
    return AST::ValueType::make_complex(inst);
}

// a name that is an alias stands for its target, applied through the alias's own parameters
static AST::ValueType apply_type_alias(
    Parser::Payload &payload,
    const AST::TypeAliasDeclNode &alias,
    const TokenReference &name_token,
    std::vector<TypeNameSite> *names
)
{
    auto &cursor = payload.cursor;

    const AST::TypeNode *target = alias_target_for(payload, alias);

    if (target == nullptr) {
        if (cursor.is_type(Token::Type::t_open_angle)) {
            parse_type_arguments(payload, alias.type_parameters, alias.name(), name_token, names);
        }

        return AST::ValueType::make_unknown();
    }

    if (!alias.is_generic()) {
        if (cursor.is_type(Token::Type::t_open_angle)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(name_token),
                fmt::format(
                    "'{}' is a type alias with no type parameters, so it takes no type arguments - it "
                    "names '{}' already.",
                    alias.name(),
                    target->type.get_type_desciption()
                )
            );
            parse_type_arguments(payload, alias.type_parameters, alias.name(), name_token, names);
            return AST::ValueType::make_unknown();
        }

        return target->type;
    }

    if (!cursor.is_type(Token::Type::t_open_angle)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(name_token),
            fmt::format(
                "'{}' is generic, so it needs its type arguments - write '{}<...>'.",
                alias.name(), alias.name()
            )
        );
        return AST::ValueType::make_unknown();
    }

    const auto args = parse_type_arguments(payload, alias.type_parameters, alias.name(), name_token, names);

    if (!args.has_value()
        || !type_arguments_fit(payload, alias.type_parameters, args.value(), alias.name(), name_token)) {
        return AST::ValueType::make_unknown();
    }

    return AST::substitute_type(
        target->type,
        AST::TypeSubstitution::positional(alias.type_parameters, args.value()),
        payload.collector.type_registry
    );
}

// a *generic* type named bare is refused rather than pushed: it resolves to the template, which no
// value's type ever equals and no conformance ever names, so the constraint would reject every argument
// with the atom looking perfectly correct. `iterable<int32>` is the spelling that works
//
// both resolving arms ask. an *applied* atom always interns an instantiation and can never trip it, but
// a qualified atom reaches parse_type whether it was applied or not
static bool constraint_atom_is_bare_generic(const AST::ValueType &type)
{
    return type.has_complex_type() && type.get_complex_type()->is_generic();
}

static void collect_bare_generic_refusal(
    Parser::Payload &payload,
    const TokenReference &atom_token,
    const std::string &spelling,
    const std::string &param_name
)
{
    payload.collector.collect_issue<AST::Issue::GenericError>(
        payload.context.code_ref(atom_token),
        fmt::format(
            "'{}' is generic, so it needs its type arguments in the constraint of "
            "type parameter '{}' - write '{}<...>'.",
            spelling, param_name, spelling
        )
    );
}

static void append_constraint_spelling(Parser::ParsedTypeParam &param, const std::string &spelling)
{
    if (!param.constraint_spelling.empty()) {
        param.constraint_spelling += "|";
    }
    param.constraint_spelling += spelling;
}

// `: atom (| atom)*`. `class` is a keyword atom. `resolve_atoms` false still consumes, for the
// type-name pass and a parameter list that has not declared `T` yet (`T : Cmp<T>`)
bool Parser::parse_constraint_atoms(
    Parser::Payload &payload,
    ParsedTypeParam &param,
    bool resolve_atoms
)
{
    auto &cursor = payload.cursor;

    if (!cursor.is_type(Token::Type::t_colon)) {
        return true;
    }

    cursor.skip(); // skip ':'

    while (true) {
        // `class` is a keyword, so it is not an identifier. `numeric` is. this atom is the
        // one kind predicate that is spelled with a keyword, and it has to be claimed before
        // the identifier arm or the unexpected-token report names the wrong thing
        if (cursor.is_type(Token::Type::t_class)) {
            if (resolve_atoms) {
                param.constraint.push_back(AST::ValueType::make_class_kind_constraint());
                append_constraint_spelling(param, "class");
            }

            cursor.skip();
        } else if (cursor.is_type(Token::Type::t_extern)
            && cursor.peek_is_type(1, Token::Type::t_interface)) {
            if (resolve_atoms) {
                param.constraint.push_back(AST::ValueType::make_extern_interface_kind_constraint());
                append_constraint_spelling(param, "extern interface");
            }

            cursor.skip();
            cursor.skip();
        } else if (!cursor.is_type(Token::Type::t_identifier)) {
            payload.collect_unexpected_token(Token::Type::t_identifier);
            cursor.try_skip_to_next_statement();
            return false;
        } else {
            auto atom_token = cursor.current();
            auto atom_name = atom_token.value();

            // an atom may be a generic *application* - `C: iterable<int32>` - and not only a bare
            // name. an interface is what made that worth having: `iterable` alone resolves to the
            // template, which is not a type any value ever has, so a constraint naming one could
            // never be satisfied by anything
            //
            // it may also be namespace qualified - `C: contract::iterable<int32>`. the `<` that decides
            // "application" sits after the prefix, so the peek has to reach past it, and a qualified atom
            // goes to parse_type whether or not it is applied: an alias and a primitive are unqualified
            // spellings, which is the whole of what resolve_constraint_atom answers and parse_type does not
            const size_t name_offset = Parser::peek_past_namespace_prefix(payload, 0);
            const bool is_qualified = name_offset > 0;
            const bool is_application = cursor.peek_is_type(name_offset + 1, Token::Type::t_open_angle);

            if (!resolve_atoms) {
                // walked with skip_type_shape, the one owner of "how far does a written type
                // extend". the resolving arm below reaches the same end through parse_type,
                // `>>` split included. an unresolved walk validates nothing, so a shape it
                // cannot walk is left for the resolving re-read to report
                skip_type_shape(cursor);
            }
            else if (is_qualified || is_application) {
                // parse_type owns every spelling of a type - the arity check against the template, the
                // interning, the namespace prefix, and the `>>` split its closing brackets need - so an
                // applied or qualified atom is read by it rather than by a second scanner here. it leaves
                // the cursor after the type, which is why this arm does not skip
                AST::TypeNode *parsed = Parser::parse_type(payload);

                if (parsed == nullptr) {
                    // parse_type has reported
                    cursor.try_skip_to_next_statement();
                    return false;
                }

                const std::string spelling = parsed->type.get_type_desciption();

                if (constraint_atom_is_bare_generic(parsed->type)) {
                    collect_bare_generic_refusal(payload, atom_token, spelling, param.name());
                    cursor.try_skip_to_next_statement();
                    return false;
                }

                param.constraint.push_back(parsed->type);
                append_constraint_spelling(param, spelling);
            }
            else {
                auto atom_types = resolve_constraint_atom(payload, atom_name);
                if (!atom_types) {
                    payload.collector.collect_issue<AST::Issue::GenericError>(
                        payload.context.code_ref(atom_token),
                        fmt::format("Unknown type or alias '{}' in constraint of type parameter '{}'", atom_name, param.name())
                    );
                    cursor.try_skip_to_next_statement();
                    return false;
                }

                if (atom_types->size() == 1 && constraint_atom_is_bare_generic(atom_types->front())) {
                    collect_bare_generic_refusal(payload, atom_token, atom_name, param.name());
                    cursor.try_skip_to_next_statement();
                    return false;
                }

                for (const auto &type : *atom_types) {
                    param.constraint.push_back(type);
                }
                append_constraint_spelling(param, atom_name);

                cursor.skip();
            }
        }

        // more atoms are separated by '|'
        if (cursor.is_type(Token::Type::t_or)) {
            cursor.skip();
            continue;
        }
        break;
    }

    return true;
}

static bool record_type_param(
    Parser::Payload &payload,
    std::vector<Parser::ParsedTypeParam> &type_parameters,
    Parser::ParsedTypeParam param
)
{
    for (const auto &seen : type_parameters) {
        if (seen.name() == param.name()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(param.name_token),
                fmt::format("Type parameter '{}' is already declared in this list", param.name())
            );
            payload.cursor.try_skip_to_next_statement();
            return false;
        }
    }

    type_parameters.push_back(std::move(param));
    return true;
}

std::vector<Parser::ParsedTypeParam> Parser::parse_type_param_list(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;
    std::vector<ParsedTypeParam> type_parameters;

    // no list present
    if (!cursor.is_type(Token::Type::t_open_angle)) {
        return type_parameters;
    }

    cursor.skip(); // skip '<'

    while (!cursor.is_generic_close()) {
        if (cursor.is_done()) {
            payload.collector.collect_issue<AST::Issue::UnexpectedToken>(payload.context.code_ref(cursor.current()), Token::Type::t_close_angle, Token::Type::t_unknown);
            return type_parameters;
        }

        if (cursor.is_type(Token::Type::t_const)) {
            cursor.skip();

            const TokenReference type_token = cursor.current();
            auto value_type = parse_value_type(payload, nullptr);
            if (!value_type.has_value()) {
                return type_parameters;
            }

            if (!value_type->is_integer_type()) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(type_token),
                    fmt::format(
                        "A value parameter's type must be an integer, not '{}'",
                        value_type->get_type_desciption()
                    )
                );
                if (cursor.is_type(Token::Type::t_identifier)) {
                    cursor.skip();
                }
                continue;
            }

            if (!cursor.is_type(Token::Type::t_identifier)) {
                payload.collect_unexpected_token(Token::Type::t_identifier);
                cursor.try_skip_to_next_statement();
                return type_parameters;
            }

            ParsedTypeParam param(
                cursor.current(),
                {},
                "",
                AST::TypeParamKind::t_value,
                *value_type
            );
            cursor.skip();

            if (!record_type_param(payload, type_parameters, std::move(param))) {
                return type_parameters;
            }
        } else {
            if (!cursor.is_type(Token::Type::t_identifier)) {
                payload.collect_unexpected_token(Token::Type::t_identifier);
                cursor.try_skip_to_next_statement();
                return type_parameters;
            }

            ParsedTypeParam param { cursor.current(), {}, "" };
            cursor.skip();

            // snapshot the colon, then walk the atoms without resolving them. the names
            // in this list are not declarations yet, so `T : Cmp<T>` cannot be resolved
            // here. install_type_parameters re-reads the same colon, through the same
            // function, once they are
            if (cursor.is_type(Token::Type::t_colon)) {
                param.constraint_written = true;
                param.constraint_at = cursor.snapshot();
            }

            if (!parse_constraint_atoms(payload, param, /*resolve_atoms=*/false)) {
                return type_parameters;
            }

            if (!record_type_param(payload, type_parameters, std::move(param))) {
                return type_parameters;
            }
        }

        // comma separator or closing angle
        //
        // is_generic_close/consume_generic_close rather than a plain t_close_angle test: a constraint
        // atom may now be a generic *application*, so this list can be the outer one of a `>>` pair -
        // `<C: contract::iterable<int32>>` ends in one token that closes both levels. every other closing
        // angle in the parser already goes through the cursor's split for this reason; this list had no way
        // to be an outer level until an applied atom existed
        if (cursor.is_type(Token::Type::t_comma)) {
            cursor.skip();
        } else if (!cursor.is_generic_close()) {
            payload.collect_unexpected_token(Token::Type::t_close_angle);
            cursor.try_skip_to_next_statement();
            return type_parameters;
        }
    }

    cursor.consume_generic_close();
    return type_parameters;
}

// consumes an optional trailing `&`, turning `T` into the non-nullable borrow `T&`
//
// both t_ref and t_and are accepted. the lexer only emits t_ref when the `&` is immediately
// followed by a name character (src/Lexer.cpp, LexerFunction::ReferenceFrom), so `int32 & $x`
// arrives as t_and and would lose its reference silently. in type position a following `&`
// can never be a binary operator, so accepting both is unambiguous and needs no lexer change -
// which matters, because the binary/reference distinction elsewhere depends on that rule
// `T?` - the nullable suffix, read before the borrow suffix so it binds to the type it is written on:
// `Foo?&` is a borrow of a `Foo?`, which is the only grouping either spelling could sensibly have
//
// there is deliberately no `T&?`. a nullable borrow already has a name and has had one since before this
// existed - it is `ptr<T>`, and that *is* this same flag on a pointer level. giving it a second spelling
// would be two ways to write one type, which is the thing generalising the flag was meant to end
static AST::ValueType parse_nullable_suffix(Parser::Payload &payload, AST::ValueType type)
{
    if (!skip_nullable_suffix(payload.cursor)) {
        return type;
    }

    // **the `?` is one spelling of two implementations**, and which one it is, is the payload's to decide.
    // over an address whose null value already means absent it is a flag and costs nothing; over anything
    // else it is a tagged pair, and a pair is a type this registry interns. AST::ValueType::has_null_representation
    // owns that split, and both entry points assert their half of it
    return payload.collector.type_registry.get_or_create_optional(type);
}

static AST::ValueType parse_ref_suffix(Parser::Payload &payload, AST::ValueType type)
{
    type = parse_array_suffix(payload, std::move(type));
    type = parse_nullable_suffix(payload, type);

    if (!payload.cursor.is_type(Token::Type::t_ref) && !payload.cursor.is_type(Token::Type::t_and)) {
        return type;
    }

    payload.cursor.skip();
    auto borrowed = AST::ValueType::make_pointer(type, false);

    // `T&&` means nothing in the language, and lexes as t_logical_and anyway
    if (payload.cursor.is_type(Token::Type::t_ref) || payload.cursor.is_type(Token::Type::t_and)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(payload.cursor.current()),
            "A reference cannot be taken twice, write 'ptr<" + type.get_type_desciption() + "&>' instead"
        );
        payload.cursor.skip();
    }

    return borrowed;
}

// parses one type, without emplacing a node. `parse_type` is the thin wrapper that turns the
// result into the single TypeNode a caller expects - recursing through parse_type instead would
// litter an orphan node into the collection for every nested level of a `ptr<ptr<T>>`.
// `names` collects each identifier this spelling resolved, so an editor walk does not re-parse
static std::optional<AST::ValueType> parse_value_type(
    Parser::Payload &payload,
    std::vector<TypeNameSite> *names,
    bool report
)
{
    bool is_const = false;

    if (payload.cursor.is_type(Token::Type::t_const)) {
        is_const = true;
        payload.cursor.skip();
    }

    // `extern function<R(P...)>`, the C function-pointer type. the `extern` is the calling shape;
    // the interior is the same signature the callable arm below walks, so they share the rest
    const bool c_function = Parser::starts_c_function_type(payload.cursor);
    if (c_function) {
        payload.cursor.skip();
    }

    // `function<R(P...)>`, the callable type. spelled return-type-first inside the brackets, which is
    // the shape CONCEPT.md specifies
    if (Parser::starts_callable_type(payload.cursor)) {
        payload.cursor.skip(2);

        auto return_type = parse_value_type(payload, names, report);
        if (!return_type.has_value()) {
            return std::nullopt;
        }

        if (!payload.cursor.is_type(Token::Type::t_open_paren)) {
            payload.collect_unexpected_token(Token::Type::t_open_paren);
            return std::nullopt;
        }
        payload.cursor.skip();

        std::vector<AST::ValueType> parameter_types;

        while (!payload.cursor.is_type(Token::Type::t_close_paren)) {
            if (payload.cursor.is_done()) {
                payload.collect_unexpected_token(Token::Type::t_close_paren);
                return std::nullopt;
            }

            auto param = parse_value_type(payload, names, report);
            if (!param.has_value()) {
                return std::nullopt;
            }

            parameter_types.push_back(param.value());

            if (payload.cursor.is_type(Token::Type::t_comma)) {
                payload.cursor.skip();
            }
            else if (!payload.cursor.is_type(Token::Type::t_close_paren)) {
                payload.collect_unexpected_token(Token::Type::t_close_paren);
                return std::nullopt;
            }
        }
        payload.cursor.skip(); // the close paren

        // through the cursor's `>>` split, like every other argument list
        if (!payload.cursor.is_generic_close()) {
            payload.collect_unexpected_token(Token::Type::t_close_angle);
            return std::nullopt;
        }
        payload.cursor.consume_generic_close();

        auto built = c_function
            ? AST::ValueType::make_c_function(return_type.value(), std::move(parameter_types))
            : AST::ValueType::make_callable(return_type.value(), std::move(parameter_types));
        return parse_ref_suffix(payload, is_const ? AST::ValueType::make_const(built) : built);
    }

    // `ptr<T>` is a real type constructor, so it recurses: the pointee is an arbitrary type,
    // which is what makes ptr<ptr<T>> and ptr<Box<int>> representable at all
    if (payload.cursor.is_type(Token::Type::t_ptr)) {
        auto ptr_token = payload.cursor.current();
        payload.cursor.skip();

        if (!payload.cursor.is_type(Token::Type::t_open_angle)) {
            payload.collect_unexpected_token(Token::Type::t_open_angle);

            return std::nullopt;
        }

        payload.cursor.skip();

        auto pointee = parse_value_type(payload, names, report);
        if (!pointee.has_value()) {
            return std::nullopt;
        }

        // **not C's void*.** Echo's untyped handle is `ptr<Handle>` over `extern struct`.
        // lowering this as i8* would be a second untyped pointer the rest of the language
        // does not have
        if (pointee->is_void()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(ptr_token),
                "'ptr<void>' is not an untyped pointer - write 'ptr<Handle>' over an "
                "'extern struct' for a C handle."
            );
            return std::nullopt;
        }

        // is_generic_close/consume_generic_close so a nested `ptr<ptr<int>>` closing as `>>`
        // splits, exactly as it already does for nested generic applications
        if (!payload.cursor.is_generic_close()) {
            payload.collect_unexpected_token(Token::Type::t_close_angle);

            return std::nullopt;
        }

        payload.cursor.consume_generic_close();

        auto pointer_type = AST::ValueType::make_pointer(pointee.value(), true);
        return parse_ref_suffix(payload, is_const ? AST::ValueType::make_const(pointer_type) : pointer_type);
    }

    // `weak<T>`, the non-owning handle on a counted object. the same shape as `ptr<T>` above and
    // deliberately spelled like it - both are type constructors the compiler owns rather than library
    // types, which is what the lowercase says
    if (payload.cursor.is_type(Token::Type::t_weak)) {
        auto weak_token = payload.cursor.current();
        payload.cursor.skip();

        if (!payload.cursor.is_type(Token::Type::t_open_angle)) {
            payload.collect_unexpected_token(Token::Type::t_open_angle);

            return std::nullopt;
        }

        payload.cursor.skip();

        auto target = parse_value_type(payload, names, report);
        if (!target.has_value()) {
            return std::nullopt;
        }

        if (!payload.cursor.is_generic_close()) {
            payload.collect_unexpected_token(Token::Type::t_close_angle);

            return std::nullopt;
        }

        payload.cursor.consume_generic_close();

        // **only a class may be weakly referenced**, because only a class is counted - there is nothing
        // for a weak reference to a struct or an `int32` to be non-owning *of*. reported here, at the
        // type, rather than left to make_weak's assert: this is the one place that has a token to point at
        //
        // a type parameter is admitted and checked after substitution, the way every other constraint on
        // a parameter is - `weak<T>` inside a template is exactly how a generic cache spells its entries
        if (!target->is_class() && !AST::is_undetermined_type(target.value())) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(weak_token),
                fmt::format(
                    "'weak<{}>' is not a weak reference to anything - only a class is reference counted, "
                    "so only a class has a count to opt out of",
                    target->get_type_desciption()
                )
            );

            return std::nullopt;
        }

        // an undetermined target cannot be built into a weak yet, and saying so is not this pass's job -
        // the monomorphizer reports whatever never resolved. handing the target back unchanged keeps the
        // parse going without minting a type whose invariant make_weak would refuse
        if (!target->is_class() && !target->is_type_param()) {
            return parse_ref_suffix(payload, target.value());
        }

        auto weak_type = AST::ValueType::make_weak(target.value());
        return parse_ref_suffix(payload, is_const ? AST::ValueType::make_const(weak_type) : weak_type);
    }

    // `simd<T, N>` is a type constructor the compiler owns, spelled like a generic named type.
    // claimed here, before the name lookup, so a declared type called `simd` cannot steal it.
    // `simd::` is a namespace path: `::` is not `<`
    if (payload.cursor.is_type(Token::Type::t_identifier)
        && payload.cursor.current().value() == "simd"
        && payload.cursor.peek_is_type(1, Token::Type::t_open_angle)) {
        return parse_simd_type(payload, names, is_const);
    }

    // `Owner::Nested` before `a::b::Foo`: the two spellings are indistinguishable until the leading
    // identifier is looked up, and only one of them can be resolved by descending namespaces
    std::optional<TokenReference> member_type_name;
    if (AST::TypeDeclNode *member_type = try_parse_member_type_chain(payload, member_type_name, names, report)) {
        AST::ValueType nested_type = member_type->value_type();

        // a nested type may itself be generic, and the application reads the same as any other.
        // the identifier's leaf stays the type it resolved to: an application that fails
        // (bare generic, overflow) must not rewrite that leaf to unknown, or TypeChecker
        // reports `Unknown type 'map'` beside the real sentence
        if (payload.cursor.is_type(Token::Type::t_open_angle)) {
            nested_type = parse_generic_application(payload, member_type, member_type_name.value(), names);
        }

        return parse_ref_suffix(payload, is_const ? AST::ValueType::make_const(nested_type) : nested_type);
    }

    // a type may be namespace qualified: `a::b::Foo`. the prefix is consumed here so the name
    // token below resolves in that namespace instead of the current one. a qualified name is
    // never a primitive or a type parameter, so those lookups are skipped for it
    const AST::Namespace *lookup_namespace = payload.context.current_namespace;
    bool is_qualified = false;
    if (payload.cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_namespace_sep })) {
        auto *ns_node = parse_namespace(payload);
        assert(ns_node != nullptr && "expected a namespace node");
        lookup_namespace = ns_node->ast_namespace;
        is_qualified = true;
    }

    auto token = payload.cursor.current();
    auto primitive_type = is_qualified ? AST::ValueType::make_unknown() : get_primitive_type(token.value());
    AST::TypeDeclNode *user_type_decl = nullptr;
    const AST::TypeAliasDeclNode *alias_decl = nullptr;
    const AST::TypeParamDecl *type_param = nullptr;
    const AST::DeclarationOrigin *hidden_origin = nullptr;

    // if it's not a primitive type, check for type parameters first
    if (!primitive_type.is_primitive() && !primitive_type.is_struct() && !primitive_type.is_class()) {
        // a generic type parameter in scope, e.g. the T of the enclosing `struct Box<T>`
        type_param = is_qualified ? nullptr : payload.context.find_type_param(token.value());

        if (type_param) {
            if (type_param->is_value_param()) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(token),
                    fmt::format(
                        "Type parameter '{}' is a value of type '{}', not a type",
                        type_param->name,
                        type_param->value_type.get_type_desciption()
                    )
                );
            }
            // the identifier resolved. a value param still plants that leaf so visitType
            // does not say Unknown type beside the sentence above; the TypeNode itself
            // is unknown after named_type is recorded, because a value is not a type
            primitive_type = AST::ValueType::make_type_param(type_param);
        } else {
            // check for user-defined types (structs/classes). an unqualified name is searched from
            // the enclosing namespace *outward*, the way an unqualified call already resolves; a
            // qualified one names exactly one namespace and must not fall back to an outer type of
            // the same name, or `geometry::Point` would quietly answer with the root's `Point`
            auto struct_symbol = is_qualified
                ? payload.collector.namespaces.find_symbol(token.value(), *lookup_namespace, payload.reach())
                : find_unqualified_type(payload, token.value(), *lookup_namespace);

            if (struct_symbol && struct_symbol->type() == AST::SymbolType::t_type) {
                user_type_decl = struct_symbol->node.unsafe_ptr<AST::TypeDeclNode>();
                primitive_type = user_type_decl->value_type();

                // reported, and the type still handed back - see Parser::refuse_invisible_type
                refuse_invisible_type(payload, *user_type_decl, token);
            } else if (struct_symbol && struct_symbol->type() == AST::SymbolType::t_alias) {
                alias_decl = struct_symbol->node.unsafe_ptr<AST::TypeAliasDeclNode>();
                refuse_invisible_type(payload, *alias_decl, token);
            } else if (!is_qualified) {
                // a nested type lives on its owner, not in the enclosing namespace. bare `Inner`
                // inside `Outer` is that table; `Holder { Inner $x; }` still misses
                AST::TypeDeclNode *nested = nested_type_in_enclosing(payload, token.value());
                if (nested != nullptr) {
                    user_type_decl = nested;
                    primitive_type = nested->value_type();
                }
            }

            if (user_type_decl == nullptr && alias_decl == nullptr) {
                hidden_origin = hidden_type_origin(payload, token.value(), *lookup_namespace, is_qualified);
            }
            // a miss is silent here. a declaration-pass not-yet and a speculative `<` as type
            // args both look the same, and reporting either is a wrong refuse. TypeChecker asks
            // AST::unresolved_type_name_refusal of the TypeNode that lands in the tree
        }
    }

    payload.cursor.skip();

    if (alias_decl != nullptr) {
        primitive_type = apply_type_alias(payload, *alias_decl, token, names);
    }

    // the identifier's own type, before an application. written_names is "what this
    // name resolved to"; `map<string, AssetRef>` failing the argument must not make
    // the `map` leaf unknown
    const AST::ValueType named_type = primitive_type;
    if (type_param != nullptr && type_param->is_value_param()) {
        primitive_type = AST::ValueType::make_unknown();
    }

    // generic application on a user type: `Name<Arg, Arg, ...>` (nested, e.g. Foo<Bar<int>>)
    if (user_type_decl && payload.cursor.is_type(Token::Type::t_open_angle)) {
        primitive_type = parse_generic_application(payload, user_type_decl, token, names);
    }

    if (names != nullptr) {
        std::string spelling;
        if (is_qualified) {
            const std::string ns = lookup_namespace->full_name();
            spelling = ns.empty()
                ? token.value()
                : ns + ECO_NAMESPACE_SEPARATOR + token.value();
        }

        names->emplace_back(token, named_type, std::move(spelling));
        names->back().alias = alias_decl;
        names->back().hidden_origin = hidden_origin;
    }

    if (is_const) {
        primitive_type = AST::ValueType::make_const(primitive_type);
    }

    return parse_ref_suffix(payload, primitive_type);
}

AST::TypeNode *Parser::parse_type(Parser::Payload &payload, bool report)
{
    auto token = payload.cursor.current();
    std::vector<TypeNameSite> names;

    auto type = parse_value_type(payload, &names, report);
    if (!type.has_value()) {
        return nullptr;
    }

    AST::TypeNode &node = payload.context.emplace_node<AST::TypeNode>(type.value(), token);
    for (const TypeNameSite &site : names) {
        AST::TypeNode &leaf = payload.context.emplace_node<AST::TypeNode>(site.type, site.token);
        leaf.written_spelling = site.spelling;
        leaf.alias = site.alias;
        leaf.hidden_origin = site.hidden_origin;
        node.written_names.push_back(&leaf);
    }

    return &node;
}
