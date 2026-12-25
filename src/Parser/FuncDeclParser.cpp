#include "Parser/FuncDeclParser.h"

#include "AST/VarDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/ASTFramework.h"
#include "AST/ASTArgumentFit.h"
#include "AST/ASTAttributes.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTCoreTypes.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTDetach.h"
#include "AST/ASTAccess.h"
#include "AST/ASTIssue.h"
#include "AST/ASTVisibility.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/AttributeNode.h"
#include "AST/ExprNode.h"
#include "AST/ReturnNode.h"

#include "Parser/CaptureParser.h"
#include "Parser/DefaultBodyParser.h"
#include "Parser/TypeParser.h"
#include "Parser/ExprParser.h"
#include "Parser/VarDeclParser.h"
#include "Parser/ScopeParser.h"
#include "Parser/SymbolParser.h"
#include "Parser/AttributeParser.h"
#include "Parser/VisibilityParser.h"
#include "Parser/LawDeclParser.h"
#include "Parser/OperatorDeclParser.h"
#include "Token.h"

#include <fmt/core.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <vector>

void Parser::push_implicit_param(
    Parser::Payload &payload,
    std::vector<AST::VarDeclNode *> &args,
    AST::ScopeNode &into,
    const std::string &name,
    AST::TypeNode *type_node,
    const TokenReference &at
)
{
    auto token = payload.context.make_virtual_token(name, Token::Type::t_varname, at);
    auto *vardecl = payload.context.emplace_nodep<AST::VarDeclNode>(token, type_node);
    vardecl->declaring_function = payload.context.current_function_ptr;

    // ahead of everything the caller wrote. FunctionDeclNode::clone clones args before the body
    // precisely so the body's references rebind to the cloned declaration
    args.push_back(vardecl);

    // declared in the argument scope, not in the body, so it resolves the same way every other
    // parameter does. the argument scope's children are never emitted - the body is a separate child
    // scope and codegen allocas from `args` - so this costs no second slot, and it is what keeps
    // StmtCodegen::gen_scope's sweep over a scope's declarations off the parameters: gen_scope only ever
    // runs on a body or a block, never on an argument scope, so a parameter is seated exactly once
    into.add_vardecl(*vardecl);
}

bool Parser::parse_function_body(
    Parser::Payload &payload,
    AST::FunctionDeclNode &decl,
    AST::ScopeNode &scope,
    AST::ClosureExprNode *closure,
    std::optional<TokenReference> arrow
)
{
    auto &cursor = payload.cursor;

    std::optional<TokenReference> body_brace;

    if (!arrow.has_value()) {
        if (!payload.expect_token(Token::Type::t_open_brace)) {
            return false;
        }

        // the body's opening brace, captured before it is consumed: it is the identity of the
        // body block's lexical namespace, and the declaration pass keyed the same block on it
        body_brace.emplace(cursor.current());
        cursor.skip();
    }

    // the parameters live one frame up from the body, and that frame is where this function ends. a
    // name resolved past it belongs to another function's storage - see ScopeNode::lookup_variable.
    // for a closure that is exactly what makes such a name a *capture* instead
    scope.is_function_boundary = true;

    payload.context.push_scope(scope);

    {
        // the body's returns fit this type, exactly as a variable declaration's initializer fits
        // the declared variable type. scoped so a declaration nested in the body restores it
        AST::ReturnTypeScope return_scope(payload.context, decl.return_type);

        // the receiver reaches the body as an ordinary parameter, so the *body* is no longer inside a
        // struct declaration - and nothing enclosing this declaration reaches into it either. cleared
        // rather than left standing so nothing declared in here inherits a receiver, an environment or a
        // constructor's `$this` it has no business having, and it names the lexical namespaces the body
        // opens so a diagnostic about a block-local declaration can say which function it was written in
        //
        // the closure is the one thing passed *on* rather than cleared, and only to its own body
        AST::FunctionBodyScope body_scope(payload.context, &decl, closure);

        if (arrow.has_value()) {
            auto &body = payload.context.emplace_node<AST::ScopeNode>();
            payload.context.push_scope(body);

            AST::ExprNode *expr = parse_expr(payload, decl.return_type);

            // `() => echo 1`: the body is not an expression. recovery already consumed through
            // `;`, so returning a closure would let the outer parse keep reading `$g();`
            if (expr == nullptr) {
                payload.context.pop_scope();
                payload.context.pop_scope();
                return false;
            }

            auto &ret = payload.context.emplace_node<AST::ReturnNode>(expr, arrow.value());
            body.children.push_back(AST::make_ref(ret));
            decl.body = &body;

            payload.context.pop_scope();
        }
        else {
            decl.body = &parse_scope(payload, body_brace.value());
        }
    }

    if (!arrow.has_value()) {
        if (!payload.expect_token(Token::Type::t_close_brace)) {
            return false;
        }

        cursor.skip();
    }

    payload.context.pop_scope();

    return true;
}

bool Parser::starts_access_effect(Parser::Cursor &cursor, AST::AccessEffect &effect)
{
    if (!cursor.is_type(Token::Type::t_identifier)) {
        return false;
    }

    // an identifier followed by `$name` is that parameter's type, whatever it spells.
    // `read:` is a label, not an access effect
    if (cursor.peek_is_type(1, Token::Type::t_varname)
        || cursor.peek_is_type(1, Token::Type::t_colon)) {
        return false;
    }

    const std::string &word = cursor.current().value();

    if (word == "read") {
        effect = AST::AccessEffect::t_read;
    }
    else if (word == "inout") {
        effect = AST::AccessEffect::t_inout;
    }
    else if (word == "out") {
        effect = AST::AccessEffect::t_out;
    }
    else {
        return false;
    }

    return true;
}

bool Parser::starts_construct_param(Parser::Cursor &cursor)
{
    if (!cursor.is_type(Token::Type::t_identifier)) {
        return false;
    }

    if (cursor.peek_is_type(1, Token::Type::t_varname)) {
        return false;
    }

    return cursor.current().value() == "construct";
}

bool Parser::parse_parameter_list(
    Parser::Payload &payload,
    std::vector<AST::VarDeclNode *> &args,
    AST::ScopeNode &into,
    const TokenReference &report_at,
    ParameterListOptions options
)
{
    auto &cursor = payload.cursor;
    const bool allow_property_promotion = options.kind == ParameterListKind::t_constructor;

    const bool kept = options.kept.value_or(payload.pass != Pass::t_declarations);
    AST::DeclarationPublishScope defaults_publish(
        payload.context,
        payload.context.publish_declarations && kept
    );

    while (!cursor.is_type(options.closing)) {
        if (cursor.is_done()) {
            payload.collector.collect_issue<AST::Issue::UnexpectedToken>(
                payload.context.code_ref(report_at),
                options.closing,
                Token::Type::t_unknown
            );
            cursor.try_skip_to_next_statement();
            return false;
        }

        // `constructor(public int32 $x)` - a visibility word on a constructor parameter
        // declares a property. first among the prefixes, matching a property in the type
        // body. consumed even when promotion is refused, so the two passes stay on the
        // same tokens
        const VisibilityPrefix promotion = parse_visibility_prefix(
            payload,
            VisibilityPosition::t_member
        );

        if (promotion.was_written() && !allow_property_promotion) {
            payload.collector.collect_issue<AST::Issue::PromotedParameterNotOnConstructor>(
                payload.context.code_ref(promotion.token.value()),
                fmt::format(
                    "'{}' on a parameter declares a property, so it can only sit on a constructor "
                    "parameter.",
                    promotion.token->value()
                )
            );
        }

        // `mv Buffer $items` - this parameter takes ownership of its argument. read here rather than
        // in parse_varexpr because it is a property of a *parameter*, not of a declaration: there is
        // no `mv` on a local, and a local's owner is the scope it is declared in either way
        const bool takes_ownership = cursor.is_type(Token::Type::t_mv);
        if (takes_ownership) {
            cursor.skip();
        }

        // `read slice<T> $src` - what this parameter does to the storage its argument names. read
        // here for takes_ownership's reason and asked after it, so `mv` keeps being the one spelling
        // of a consuming parameter rather than becoming a fourth effect keyword beside it
        AST::AccessEffect access_effect = AST::AccessEffect::t_none;
        if (starts_access_effect(cursor, access_effect)) {
            cursor.skip();
        }

        // `forEvent: string $name` - the call site must use this label. read here rather than in
        // parse_varexpr because a label is a property of a parameter, and `identifier :` is not
        // a type. peek past the colon so `Foo $x` stays a type and a name. a reserved word is a
        // label here, same as the call site: `function: int32 $n` has no keyword meaning to collide with
        std::optional<TokenReference> label;
        if ((cursor.is_type(Token::Type::t_identifier)
                || (!cursor.is_done() && token_spells_a_word(cursor.current().value())))
            && cursor.peek_is_type(1, Token::Type::t_colon)) {
            label.emplace(cursor.current());
            cursor.skip();
            cursor.skip();
        }

        // `construct M $value` - after the label so `once: construct T $v` is the labelled gather.
        // same contextual rule as an access effect
        const bool constructs_in_place = starts_construct_param(cursor);
        if (constructs_in_place) {
            cursor.skip();
        }

        auto *param = parse_varexpr(payload, &into);

        if (param != nullptr) {
            if (!param->has_type()) {
                payload.collector.collect_issue<AST::Issue::ParameterNeedsType>(
                    payload.context.code_ref(param->token_varname),
                    fmt::format(
                        "The parameter '{}' needs a type - write it before the name, as in 'int32 {}'.",
                        param->name_full(),
                        param->name_full()
                    )
                );
                param->set_type_node(&payload.context.emplace_node<AST::TypeNode>(
                    AST::ValueType::make_unknown()
                ));
            }

            param->takes_ownership = takes_ownership;
            param->access_effect = access_effect;
            param->constructs_in_place = constructs_in_place;

            // `read T&` is `const T&` to every later pass: `const function` already works this
            // way for `$this`, and that is the one owner of "may this place be written". the
            // keyword stays on access_effect so `readonly` and AccessPass still have a declared
            // read to check. skip a pointee that is already const - `read const T&` is one fact
            if (access_effect == AST::AccessEffect::t_read
                && param->has_type()
                && param->type().is_pointer()
                && !param->type().pointee().is_const()) {
                const AST::ValueType written = param->type();
                const AST::TypeNode *from = param->type_node();
                auto &const_node = payload.context.emplace_node<AST::TypeNode>(
                    AST::ValueType::make_pointer(
                        AST::ValueType::make_const(written.pointee()),
                        written.is_nullable()
                    )
                );
                if (from->type_token.has_value()) {
                    const_node.type_token.emplace(from->type_token.value());
                }
                const_node.written_names = from->written_names;
                const_node.written_spelling = from->written_spelling;
                param->set_type_node(&const_node);
            }

            if (label.has_value()) {
                param->label_token.emplace(label.value());
            }

            if (promotion.was_written() && allow_property_promotion) {
                if (param->is_static()) {
                    payload.collector.collect_issue<AST::Issue::PromotedParameterCannotBeStatic>(
                        payload.context.code_ref(param->static_token.value()),
                        "'static' on a promoted parameter would declare storage the type owns, not "
                        "a field. Drop 'static', or declare the static property in the type body."
                    );
                }
                else if (access_effect != AST::AccessEffect::t_none) {
                    payload.collector.collect_issue<AST::Issue::PromotedParameterCannotCarryAccess>(
                        payload.context.code_ref(promotion.token.value()),
                        fmt::format(
                            "'{}' on a promoted parameter is a call-site access, not something a "
                            "field can store. Drop the access word, or drop the visibility so this "
                            "stays a parameter.",
                            AST::access_effect_spelling(access_effect)
                        )
                    );
                }
                else {
                    param->visibility = promotion.value;
                    param->visibility_token.emplace(promotion.token.value());
                }
            }

            if (label.has_value()) {
                for (const AST::VarDeclNode *earlier : args) {
                    if (earlier != nullptr && earlier->has_label() && earlier->label() == label->value()) {
                        payload.collector.collect_issue<AST::Issue::DuplicateParameterLabel>(
                            payload.context.code_ref(label.value()),
                            fmt::format(
                                "The label '{}' is already used on parameter '{}'.",
                                label->value(),
                                earlier->name_full()
                            )
                        );
                        break;
                    }
                }
            }

            if (!kept && param->init_expr != nullptr) {
                AST::forget_discarded_closures(payload.context.module.nodes, *param->init_expr);
            }
        }

        args.push_back(param);
    }

    // skip the closing token
    cursor.skip();

    return true;
}

size_t Parser::function_modifier_length(const Parser::Cursor &cursor)
{
    size_t offset = cursor.is_type(Token::Type::t_identifier) && cursor.current().value() == "law" ? 1 : 0;

    while (cursor.peek_is_type(offset, Token::Type::t_static)
        || cursor.peek_is_type(offset, Token::Type::t_const)
        || cursor.peek_is_type(offset, Token::Type::t_unsafe)) {
        offset++;
    }

    return offset;
}

bool Parser::starts_constructor(const Parser::Cursor &cursor)
{
    return cursor.is_type(Token::Type::t_identifier) && cursor.current().value() == "constructor";
}

bool Parser::starts_init(const Parser::Cursor &cursor)
{
    return cursor.is_type(Token::Type::t_identifier)
        && cursor.current().value() == "init"
        && (cursor.peek_is_type(1, Token::Type::t_open_brace)
            || cursor.peek_is_type(1, Token::Type::t_open_paren)
            || cursor.peek_is_type(1, Token::Type::t_colon));
}

bool Parser::starts_funcdecl(Parser::Cursor &cursor)
{
    // the member modifier prefix, one keyword of each kind. it is *optional* here rather than a
    // second predicate so a struct body has one arm for "this is a method" however it was written -
    // and so `const` at the head of a property declaration, which reaches the same loop, is told
    // apart by the `function` behind it rather than by an ordering the two arms have to agree on
    //
    // the prefix is *walked* rather than enumerated, which is what keeps this predicate and the loop
    // in parse_funcdecl that consumes it accepting the same token runs. both orders reach here even
    // though `const static` is refused there, and deliberately: a predicate that did not recognise it
    // would send the declaration to the *property* scanner, and the refusal a reader gets would be
    // about a type name rather than about the two modifiers they wrote
    const size_t offset = function_modifier_length(cursor);

    if (!cursor.peek_is_type(offset, Token::Type::t_function)) {
        return false;
    }

    const size_t name_offset = offset + 1;

    if (cursor.peek_is_type(name_offset, Token::Type::t_identifier)) {
        return true;
    }

    // a closure, a callable type, a capture list - not a declaration
    if (cursor.peek_is_type(name_offset, Token::Type::t_open_paren)
        || cursor.peek_is_type(name_offset, Token::Type::t_open_angle)
        || cursor.peek_is_type(name_offset, Token::Type::t_open_bracket)) {
        return false;
    }

    // a reserved word sitting where the name should be. treating it as "not a declaration" sent the
    // member walk to its unexpected-token arm, which blamed `static` and recovered without matching
    // braces - silent 139 in a multi-file module. enter parse_funcdecl so it can refuse at this token
    // and skip_refused_function can consume the body
    if (!cursor.is_valid_offset(name_offset)) {
        return false;
    }

    return token_spells_a_word(cursor.peek(name_offset).value());
}

bool Parser::starts_closure_literal(Parser::Cursor &cursor)
{
    if (!cursor.is_type(Token::Type::t_function)) {
        return false;
    }

    // `function (` - no list. `function [` - the closed capture list, then `(`. `function <`
    // is the callable type and `function ident` is a declaration; neither is an expression
    return cursor.peek_is_type(1, Token::Type::t_open_paren)
        || cursor.peek_is_type(1, Token::Type::t_open_bracket);
}

// skip a default `= expr` inside a parameter list: stop on `,` / `)` / `;` at depth 0 so a
// nested arrow's `=>` and a map literal's `=>` stay inside the default. `;` is statement
// recovery for `function (...) =>`. angles are not depth: `$a < $b` is a comparison
static void skip_default_expression(Parser::Cursor &cursor)
{
    int depth = 0;

    while (!cursor.is_done()) {
        const Token::Type type = cursor.type();

        if (type == Token::Type::t_open_paren
            || type == Token::Type::t_open_bracket
            || type == Token::Type::t_open_brace) {
            depth++;
            cursor.skip();
            continue;
        }

        if (type == Token::Type::t_close_paren
            || type == Token::Type::t_close_bracket
            || type == Token::Type::t_close_brace) {
            if (depth == 0) {
                return;
            }

            depth--;
            cursor.skip();
            continue;
        }

        if (depth == 0
            && (type == Token::Type::t_comma || type == Token::Type::t_semicolon)) {
            return;
        }

        cursor.skip();
    }
}

// one parameter of a `(params) =>` list, shape only. mirrors parse_parameter_list's prefix
// order: visibility, mv, access effect, label, construct, then type `$name` or a bare `$name`
static bool skip_one_parameter(Parser::Cursor &cursor)
{
    AST::AccessEffect ignored = AST::AccessEffect::t_none;

    // consume, do not interpret. the colon / paren / semicolon peeks match
    // parse_visibility_prefix so `public:` stays a label
    if (!cursor.is_done()
        && AST::visibility_of_token(cursor.current().type()).has_value()
        && !cursor.peek_is_type(1, Token::Type::t_colon)
        && !cursor.peek_is_type(1, Token::Type::t_open_paren)
        && !cursor.peek_is_type(1, Token::Type::t_semicolon)) {
        cursor.skip();
    }

    if (cursor.is_type(Token::Type::t_mv)) {
        cursor.skip();
    }

    if (Parser::starts_access_effect(cursor, ignored)) {
        cursor.skip();
    }

    if ((cursor.is_type(Token::Type::t_identifier)
            || (!cursor.is_done() && token_spells_a_word(cursor.current().value())))
        && cursor.peek_is_type(1, Token::Type::t_colon)) {
        cursor.skip(2);
    }

    if (Parser::starts_construct_param(cursor)) {
        cursor.skip();
    }

    if (cursor.is_type(Token::Type::t_varname)) {
        cursor.skip();
    }
    else {
        if (!Parser::skip_type_shape(cursor) || !cursor.is_type(Token::Type::t_varname)) {
            return false;
        }

        cursor.skip();
    }

    if (cursor.is_type(Token::Type::t_assign)) {
        cursor.skip();
        skip_default_expression(cursor);
    }

    return true;
}

bool Parser::starts_arrow_closure(Parser::Cursor &cursor)
{
    if (!cursor.is_type(Token::Type::t_open_paren)) {
        return false;
    }

    const auto snapshot = cursor.snapshot();
    cursor.skip();

    if (!cursor.is_type(Token::Type::t_close_paren)) {
        while (true) {
            if (!skip_one_parameter(cursor)) {
                cursor.restore(snapshot);
                return false;
            }

            if (cursor.is_type(Token::Type::t_comma)) {
                cursor.skip();

                if (cursor.is_type(Token::Type::t_close_paren)) {
                    break;
                }

                continue;
            }

            break;
        }
    }

    if (!cursor.is_type(Token::Type::t_close_paren)) {
        cursor.restore(snapshot);
        return false;
    }

    cursor.skip();

    if (cursor.is_type(Token::Type::t_colon)) {
        cursor.skip();

        if (!Parser::skip_type_shape(cursor)) {
            cursor.restore(snapshot);
            return false;
        }
    }

    const bool arrow = cursor.is_type(Token::Type::t_double_arrow);
    cursor.restore(snapshot);
    return arrow;
}

void Parser::skip_declaration_body(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    if (cursor.is_type(Token::Type::t_open_brace)) {
        cursor.skip();
        cursor.skip_till_end_of_scope();
        return;
    }

    if (cursor.is_type(Token::Type::t_semicolon)) {
        cursor.skip();
    }
}

void Parser::skip_refused_function(Parser::Payload &payload)
{
    // the signature cannot contain either token, so the first one found opens the body or ends a
    // bodyless declaration - and from there skip_declaration_body knows how to consume it
    payload.cursor.skip_until({ Token::Type::t_open_brace, Token::Type::t_semicolon });

    Parser::skip_declaration_body(payload);
}

// the environment parameter. `args[0]` of every closure, exactly where a method's receiver sits and for
// the same reason: it is how the body reaches storage the caller does not pass, so it must be a real
// parameter rather than something codegen conjures
//
// typed as the environment *class*, so a captured read is an ordinary member access and the whole
// property-offset machinery is reused rather than rebuilt. a class value is one machine word, so this
// lowers to the same `ptr` the callable's env slot holds. the *type of the closure* says nothing about
// it - two closures of one signature capturing different things are one type
static void push_environment_param(
    Parser::Payload &payload,
    std::vector<AST::VarDeclNode *> &args,
    AST::ScopeNode &into,
    AST::ComplexType *environment,
    const TokenReference &at
)
{
    auto &env_type = payload.context.emplace_node<AST::TypeNode>(AST::ValueType::make_class(environment));

    Parser::push_implicit_param(payload, args, into, "$__env", &env_type, at);
}

static void inherit_enclosing_type_params(Parser::Payload &payload, AST::FunctionDeclNode &decl)
{
    if (AST::FunctionDeclNode *enclosing = payload.context.current_function_ptr) {
        decl.type_parameters = enclosing->type_parameters;
        decl.inherited_type_param_count = decl.type_parameters.size();
        decl.enclosing_function = enclosing;
    }
    else if (AST::TypeDeclNode *owner = payload.context.self_struct_ptr) {
        // where a property of a generic type starts: a template too, cloned with each instance's value
        decl.type_parameters = owner->type_parameters();
        decl.inherited_type_param_count = decl.type_parameters.size();
    }
}

static AST::FunctionDeclNode *make_closure_decl(Parser::Payload &payload, const TokenReference &site)
{
    auto name_token = payload.context.make_virtual_token(
        fmt::format("closure${}", payload.context.site_discriminator(site)),
        Token::Type::t_identifier,
        site
    );

    auto *decl = payload.context.emplace_nodep<AST::FunctionDeclNode>(name_token, site);
    decl->is_closure = true;
    decl->ast_namespace = payload.context.current_namespace;
    decl->declared_in = AST::origin_at(payload.context);
    inherit_enclosing_type_params(payload, *decl);
    return decl;
}

static void publish_closure(
    Parser::Payload &payload,
    AST::ClosureExprNode &expr,
    AST::ComplexType *environment
)
{
    Parser::report_unused_captures(payload, expr, *environment);

    if (payload.context.publish_declarations) {
        payload.context.declaration_scope().add_funcdecl(*expr.decl);
    }

    if (environment->property_count() > 0) {
        expr.environment_type = environment;
    }
}

AST::ClosureExprNode *Parser::parse_closure_literal(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    assert(starts_closure_literal(cursor) && "parse_closure_literal called off a closure literal");

    // the `function` keyword is both the declaration site and, through a virtual name token, where the
    // symbol's position is reported from. a closure has no name the user wrote, so the two coincide the
    // way a destructor's do
    auto function_token = cursor.current();
    cursor.skip();

    std::optional<std::vector<AST::ClosureExprNode::Capture>> capture_list;

    if (cursor.is_type(Token::Type::t_open_bracket)) {
        std::vector<AST::ClosureExprNode::Capture> captures;

        if (!Parser::parse_capture_list(payload, captures)) {
            return nullptr;
        }

        capture_list = std::move(captures);
    }

    auto *closure_decl = make_closure_decl(payload, function_token);

    auto &closure_scope = payload.context.emplace_node<AST::ScopeNode>();

    // the environment is created empty and grows a property per capture as the body is parsed. a class,
    // so it is heap allocated and reference counted - two copies of one closure share one environment,
    // which is what makes assigning and returning a closure mean what it should
    //
    // minted even when nothing turns out to be captured: the body is what says, and the parameter has to
    // be typed before the body is read. an environment with no properties is simply never allocated
    AST::ComplexType *environment = payload.collector.type_registry.create_anonymous_type(
        closure_decl->func_name() + ".env",
        AST::ComplexTypeKind::t_class,
        payload.context.current_namespace
    );

    // `args[0]`, ahead of everything the user wrote - which is where capture_variable reads it back from
    std::vector<AST::VarDeclNode *> rebuilt;
    push_environment_param(payload, rebuilt, closure_scope, environment, function_token);

    if (!payload.expect_token(Token::Type::t_open_paren)) {
        closure_decl->replace_args(std::move(rebuilt));
        return nullptr;
    }

    cursor.skip(); // the open paren

    // a closure's list is kept or discarded with the parse that holds the closure
    if (!parse_parameter_list(
        payload,
        rebuilt,
        closure_scope,
        function_token,
        ParameterListOptions { .kept = true }
    )) {
        closure_decl->replace_args(std::move(rebuilt));
        return nullptr;
    }

    closure_decl->replace_args(std::move(rebuilt));

    // `: T` is optional here exactly as it is on a declaration, where a missing return type is void
    if (cursor.is_type(Token::Type::t_colon)) {
        cursor.skip();

        if (!can_parse_type(payload)) {
            payload.collect_unexpected_token(Token::Type::t_identifier);
            cursor.try_skip_to_next_statement();
            return nullptr;
        }

        closure_decl->return_type = parse_type(payload);
    }

    if (cursor.is_type(Token::Type::t_double_arrow)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(cursor.current()),
            "a shorthand closure is written '(params) => expr' without 'function' - drop the keyword"
        );
        cursor.skip();
        skip_default_expression(cursor);
        return nullptr;
    }

    // the node exists before the body is parsed, because the body is what fills its capture list. it is
    // also what the body is parsed *under*, which is what makes a read of an enclosing local in there a
    // capture rather than the error it is inside a plain nested `function`
    auto &closure_expr = payload.context.emplace_node<AST::ClosureExprNode>(closure_decl, function_token);

    // stamped before the body: capture_variable reads the closed set. the enclosing nest is
    // on the context, which FunctionBodyScope pushes this node onto once the body starts
    closure_expr.capture_list = std::move(capture_list);

    if (!parse_function_body(payload, *closure_decl, closure_scope, &closure_expr)) {
        return nullptr;
    }

    publish_closure(payload, closure_expr, environment);
    return &closure_expr;
}

AST::ClosureExprNode *Parser::parse_arrow_closure(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto &cursor = payload.cursor;

    assert(starts_arrow_closure(cursor) && "parse_arrow_closure called off a (params) =>");

    auto site_token = cursor.current();
    cursor.skip();

    auto *closure_decl = make_closure_decl(payload, site_token);
    auto &closure_scope = payload.context.emplace_node<AST::ScopeNode>();

    AST::ComplexType *environment = payload.collector.type_registry.create_anonymous_type(
        closure_decl->func_name() + ".env",
        AST::ComplexTypeKind::t_class,
        payload.context.current_namespace
    );

    std::vector<AST::VarDeclNode *> rebuilt;
    push_environment_param(payload, rebuilt, closure_scope, environment, site_token);

    if (!parse_parameter_list(
        payload,
        rebuilt,
        closure_scope,
        site_token,
        ParameterListOptions { .kept = true }
    )) {
        closure_decl->replace_args(std::move(rebuilt));
        return nullptr;
    }

    closure_decl->replace_args(std::move(rebuilt));

    if (cursor.is_type(Token::Type::t_colon)) {
        cursor.skip();

        if (!can_parse_type(payload)) {
            payload.collect_unexpected_token(Token::Type::t_identifier);
            cursor.try_skip_to_next_statement();
            return nullptr;
        }

        closure_decl->return_type = parse_type(payload);
    }

    if (!payload.expect_token(Token::Type::t_double_arrow)) {
        return nullptr;
    }

    auto arrow_token = cursor.current();
    cursor.skip();

    auto &closure_expr = payload.context.emplace_node<AST::ClosureExprNode>(closure_decl, site_token);

    if (closure_decl->return_type == nullptr && expected_type != nullptr) {
        AST::bind_arrow_closure_to(&closure_expr, expected_type->type, payload.context.module.nodes);
    }

    // omitted `: T` with no concrete dest is unknown, not void: function<void(P...)> would
    // let apply_generic bind T = void
    if (closure_decl->return_type == nullptr) {
        closure_decl->return_type = &payload.context.emplace_node<AST::TypeNode>(
            AST::ValueType::make_unknown()
        );
    }

    if (!parse_function_body(payload, *closure_decl, closure_scope, &closure_expr, arrow_token)) {
        return nullptr;
    }

    publish_closure(payload, closure_expr, environment);
    return &closure_expr;
}

void Parser::drain_attributes(Parser::Payload &payload, AST::AttributeList &into, AST::AttributeSite site)
{
    // each pass emplaces its own AttributeNode. AttributeList::get_first and collector dedup cover it
    for (auto &attr : payload.context.scope().collect_attributes()) {
        if (attr != nullptr) {
            Parser::check_attribute_site(payload, *attr, site);
        }

        into.push_back(attr);
    }
}

void Parser::discard_attributes(Parser::Payload &payload)
{
    payload.context.scope().collect_attributes();
}

void Parser::check_attribute_site(
    Parser::Payload &payload,
    const AST::AttributeNode &attribute,
    AST::AttributeSite site
)
{
    const std::optional<std::string> refusal =
        AST::attribute_site_refusal(attribute.attribute_id.value(), site);

    if (refusal.has_value()) {
        payload.collector.collect_issue<AST::Issue::MisplacedAttribute>(
            payload.context.code_ref(attribute.attribute_tokens),
            *refusal
        );
    }
}

void Parser::take_leading_doc(Parser::Payload &payload)
{
    if (!payload.pending_doc.empty() || payload.cursor.is_done()) {
        return;
    }

    const DocComment *doc = payload.cursor.tokens.doc_comment_at(payload.cursor.snapshot().index);

    if (doc != nullptr) {
        payload.pending_doc = doc->text;
    }
}

std::string Parser::take_pending_doc(Parser::Payload &payload)
{
    take_leading_doc(payload);
    std::string text = std::move(payload.pending_doc);
    payload.pending_doc.clear();
    return text;
}

static void plant_caller_param(
    Parser::Payload &payload,
    AST::FunctionDeclNode &decl,
    const TokenReference &at
)
{
    if (decl.is_closure) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(at),
            "'#[caller]' cannot mark a closure - bind `std::src::caller()` to a local first."
        );
        decl.tracks_caller = false;
        return;
    }

    if (decl.has_unspellable_name() || decl.is_destructor() || decl.has_synthesized_body()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(at),
            "'#[caller]' cannot mark this declaration."
        );
        decl.tracks_caller = false;
        return;
    }

    if (!payload.collector.core_types.has(AST::CoreTypeKind::t_source_location)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(at),
            fmt::format(
                "'#[caller]' needs {}.",
                payload.collector.core_types.spelling(AST::CoreTypeKind::t_source_location)
            )
        );
        decl.tracks_caller = false;
        return;
    }

    for (AST::VarDeclNode *arg : decl.args) {
        if (arg != nullptr && arg->name() == "__caller") {
            return;
        }
    }

    const AST::ValueType loc = payload.collector.core_types.type(AST::CoreTypeKind::t_source_location);
    auto &type_node = payload.context.emplace_node<AST::TypeNode>(
        AST::ValueType::make_pointer(AST::ValueType::make_const(loc), false)
    );

    auto token = payload.context.make_virtual_token("$__caller", Token::Type::t_varname, at);
    auto *vardecl = payload.context.emplace_nodep<AST::VarDeclNode>(token, &type_node);
    vardecl->declaring_function = &decl;

    const size_t index = decl.written_implicit_arg_count();
    decl.args.insert(decl.args.begin() + static_cast<std::ptrdiff_t>(index), vardecl);
}

void Parser::publish_declaration_markers(
    Parser::Payload &payload,
    AST::FunctionDeclNode *funcdecl,
    AST::TypeDeclNode *owner_struct,
    const TokenReference &nametoken
)
{
    publish_implicit_conversion(payload, funcdecl, owner_struct, nametoken);

    // no validation here on purpose, unlike `#[implicit]`. The attribute is meaningless rather than wrong
    // on a declaration with no body of ours - an extern, an intrinsic, a builtin - and the stdlib stacks it
    // on every intrinsic in std/math/intrinsics.eco already. AST::function_emission_kind answers those before
    // it ever looks at this flag, so the combination costs nothing and refusing it would break that file
    funcdecl->is_inline = funcdecl->attributes.get_first("inline") != nullptr;
    funcdecl->is_cold = funcdecl->attributes.get_first(std::string(AST::compiler_attribute::cold)) != nullptr;
    funcdecl->is_marked_element = funcdecl->attributes.get_first(std::string(AST::compiler_attribute::element)) != nullptr;
    funcdecl->tracks_caller = funcdecl->attributes.get_first("caller") != nullptr;

    if (funcdecl->tracks_caller) {
        plant_caller_param(payload, *funcdecl, nametoken);
    }

    // both passes: the symbol name must agree between them, the reason the comment at the
    // extern_symbol arm gives. a bare `#[export]` takes the name token; a valued one is a string
    if (auto *export_attr = funcdecl->attributes.get_first("export")) {
        if (export_attr->value.has_value()) {
            funcdecl->export_name = read_attribute_value(
                payload, export_attr, "export",
                [](AST::AttributeReader &reader, const AST::AttributeValue &written) {
                    return reader.string(written);
                }
            );
        }
        else {
            funcdecl->export_name = nametoken.value();
        }
    }

    funcdecl->is_spi = funcdecl->attributes.get_first("spi") != nullptr;

    if (auto *available_attr = funcdecl->attributes.get_first("available")) {
        if (std::optional<AST::FrameworkVersion> since = read_available_attribute(payload, available_attr)) {
            funcdecl->available_since = std::move(*since);
        }
    }

    if (auto *deprecated_attr = funcdecl->attributes.get_first("deprecated")) {
        if (!deprecated_attr->value.has_value()) {
            funcdecl->deprecated_replacement = "";
        }
        else {
            std::optional<std::string> replacement = read_attribute_value(
                payload, deprecated_attr, "deprecated",
                [](AST::AttributeReader &reader, const AST::AttributeValue &written) {
                    if (written.is(AST::AttributeValueKind::t_name)) {
                        return reader.name(written);
                    }

                    if (written.is(AST::AttributeValueKind::t_string)) {
                        return reader.string(written);
                    }

                    reader.refuse(
                        written.span,
                        "the 'deprecated' attribute wants a name or a string here."
                    );
                    return std::optional<std::string>();
                }
            );

            if (replacement.has_value() && replacement->empty()) {
                payload.collector.collect_issue<AST::Issue::InvalidAttributeValue>(
                    payload.context.code_ref(deprecated_attr->attribute_tokens),
                    "the 'deprecated' attribute wants a replacement spelling."
                );
            }
            else if (replacement.has_value()) {
                funcdecl->deprecated_replacement = std::move(*replacement);
            }
        }
    }
}

// publishes a method or static marked `#[implicit]` as one of its owner's implicit conversions, and
// reports every way of marking something that cannot be one. the contract, and why it is here rather
// than on FunctionRegistry, are in the header
//
// this is publish_copy_constructor's situation exactly - a second fact about an already-registered
// declaration - and it is that function's shape, down to comparing the slot by identity so the body
// pass revisiting the declaration pass's node is not a redeclaration
//
// every refusal declines to *publish*, so AST::find_implicit_conversion never has to re-filter what
// it finds. each one is reported in both passes, and stays one diagnostic because
// Collector::collect_issue de-duplicates on (kind, token range, message) - both passes locate on the
// same attribute tokens, which is the only thing about running twice that is not free
void Parser::publish_implicit_conversion(
    Parser::Payload &payload,
    AST::FunctionDeclNode *funcdecl,
    AST::TypeDeclNode *owner_struct,
    const TokenReference &nametoken
)
{
    AST::AttributeNode *implicit_attr = funcdecl->attributes.get_first("implicit");

    if (implicit_attr == nullptr) {
        return;
    }

    const auto report = [&](const std::string &message) {
        payload.collector.collect_issue<AST::Issue::InvalidImplicitConversion>(
            payload.context.code_ref(implicit_attr->attribute_tokens),
            message
        );
    };

    // a free function converts nothing: which type the conversion is *from* is the type it is
    // declared on, and there is no other place that answer could come from
    if (owner_struct == nullptr) {
        report(fmt::format(
            "Only a method can declare an implicit conversion - '{}' is a free function, and a "
            "conversion converts the type it is declared on.",
            nametoken.value()
        ));
        return;
    }

    // a constructor builds its own type and a destructor tears one down; neither converts anything,
    // and neither is reachable from an argument position. asked of member_kind rather than of the
    // call site's spelling, so the two struct-member parsers do not each carry a copy of the rule.
    // a static method is the inbound shape and is admitted below
    if (funcdecl->member_kind != AST::MemberKind::t_method
        && funcdecl->member_kind != AST::MemberKind::t_static_method) {
        report(fmt::format(
            "Only a method can declare an implicit conversion - a {} cannot be one.",
            funcdecl->is_constructor() ? "constructor" : "destructor"
        ));
        return;
    }

    if (funcdecl->is_unsafe) {
        report(fmt::format(
            "'{}' is an 'unsafe function', and a conversion the compiler writes has no 'unsafe' block to stand in.",
            nametoken.value()
        ));
        return;
    }

    const AST::ValueType target = funcdecl->get_return_type();

    // an unknown or still-generic return type was already reported where it was written, and
    // AST::argument_fit answers t_undetermined for it - so there is nothing here to say that would
    // not be a second diagnostic for one mistake
    if (target.is_unknown()) {
        return;
    }

    // compares types exactly, so a generic owner, a generic method, or a return that still names
    // a parameter would publish and never fire. owner vs method is which name the sentence carries
    if (owner_struct->is_generic() || funcdecl->is_generic() || AST::contains_type_param(target)) {
        if (owner_struct->is_generic()) {
            report(fmt::format(
                "'{}' is generic, and an implicit conversion on a generic type is not supported yet - "
                "the target type would have to be substituted per instantiation.",
                owner_struct->type_name()
            ));
        } else {
            report(fmt::format(
                "'{}' is generic, and an implicit conversion that still names a type parameter is not "
                "supported yet - the other type would have to be substituted per use.",
                nametoken.value()
            ));
        }
        return;
    }

    // a declared type, because the conversion is lowered as a call to this very method and the
    // parameter it answers is compared by type identity. deliberately not widened to let a struct
    // convert to a primitive: that would make every arithmetic site a conversion candidate, which is
    // a different rule and would want a different owner
    if (!target.has_complex_type()) {
        report(fmt::format(
            "An implicit conversion must return a declared type - '{}' is not one.",
            target.get_type_desciption()
        ));
        return;
    }

    // an interface is a declared type, and is refused all the same: a value reaches an interface-typed
    // destination by *widening*, which the compiler already knows how to rank and lower. accepting a
    // marker here would give one conversion two routes with different ranks, and which one fired would
    // depend on nothing the author wrote. conformance is declared on the type, not per method
    if (target.is_interface()) {
        report(fmt::format(
            "An implicit conversion cannot return the interface '{}' - declare the conformance on the "
            "type instead, and a value of it widens on its own.",
            target.get_type_desciption()
        ));
        return;
    }

    AST::ComplexType &owner = owner_struct->complex_type();

    // compared by identity, so the body pass arriving at the node the declaration pass published is
    // not a second declaration. this is the question the slot answers that the lookup does not - "is
    // this declaration already here" rather than "what converts to that type"
    if (std::ranges::find(owner.implicit_conversions(), funcdecl) != owner.implicit_conversions().end()) {
        return;
    }

    if (funcdecl->member_kind == AST::MemberKind::t_static_method) {
        // inbound: a static of the destination, one parameter, return type exactly the owner.
        // the conversion *constructs* the destination, so a class that allocates is allowed -
        // owns-nothing is an outbound rule about a window appearing in an argument list
        if (funcdecl->args.size() != 1) {
            report(fmt::format(
                "An inbound conversion takes one parameter - the source. '{}::{}' declares {}.",
                owner_struct->type_name(), nametoken.value(), funcdecl->args.size()
            ));
            return;
        }

        if (!(target == owner_struct->value_type())) {
            report(fmt::format(
                "An inbound conversion must return '{}' - the type it is declared on.",
                owner_struct->type_name()
            ));
            return;
        }

        const AST::ValueType source = funcdecl->parameter_type(0);

        // a non-generic from(array<T>) still names a parameter on the source, which lookup
        // compares exactly and would never fire
        if (AST::contains_type_param(source)) {
            report(fmt::format(
                "'{}' is generic, and an implicit conversion that still names a type parameter is not "
                "supported yet - the other type would have to be substituted per use.",
                nametoken.value()
            ));
            return;
        }

        // by value, so find_inbound_implicit_conversion stays `parameter_type(0) == from`. a
        // borrow would force the lookup to re-rank, and implicit_conversion_source already
        // peels a T& argument before the lookup is asked
        if (AST::parameter_auto_borrows(source)) {
            report(fmt::format(
                "An inbound conversion takes the source by value - '{}::{}' takes '{}'.",
                owner_struct->type_name(), nametoken.value(), source.get_type_desciption()
            ));
            return;
        }

        // one pair, both directions: an inbound here and an outbound on the source are the
        // same conversion, and a second inbound from this source is too. find_implicit_conversion
        // is the lookup, so uniqueness is the same question a call would ask
        if (AST::FunctionDeclNode *existing =
                AST::find_implicit_conversion(source, owner_struct->value_type())) {
            payload.collector.collect_issue<AST::Issue::DuplicateImplicitConversion>(
                payload.context.code_ref(implicit_attr->attribute_tokens),
                owner_struct->value_type().get_type_desciption(),
                source.get_type_desciption(),
                existing->declaration_site_token()
            );
            return;
        }

        owner.add_implicit_conversion(funcdecl);
        return;
    }

    // outbound: the receiver and nothing else. a `view(usize, usize)` beside it is a substring
    // accessor - a different operation on the same name - and nothing would pass it arguments at
    // a call site the user did not write
    if (funcdecl->args.size() != funcdecl->implicit_arg_count()) {
        report(fmt::format(
            "An implicit conversion takes no parameters - '{}::{}' declares {}.",
            owner_struct->type_name(), nametoken.value(),
            funcdecl->args.size() - funcdecl->implicit_arg_count()
        ));
        return;
    }

    // a conversion to its own type can never fire: AST::argument_fit answers t_exact for an identical
    // type long before it reaches the conversion arm. so this is a marker that does nothing, which is
    // the thing this whole spelling exists to stop being possible
    if (target == owner_struct->value_type()) {
        report(fmt::format(
            "An implicit conversion must return a type other than '{}'.",
            owner_struct->type_name()
        ));
        return;
    }

    // the conversion fires at a call site nobody wrote, so what it hands over must cost nothing to
    // hand over. a return value that has to be destroyed means an allocation or a retain appearing
    // out of an argument list - which is the property `tests_eco/strings/view_conversion.test` pins
    // with `CHECK-NOT: strong.inc`. nothing would leak (a callee destroys an owning by-value
    // parameter), so this is a rule about what belongs in an invisible conversion, not a fix.
    // inbound is the other direction and does not owe this: it constructs the destination
    if (AST::needs_destruction(target)) {
        report(fmt::format(
            "An implicit conversion must return a value that owns nothing - '{}' has to be "
            "destroyed. Write the call out instead.",
            target.get_type_desciption()
        ));
        return;
    }

    // one pair, both directions. the inbound twin lives on the target, so asking the
    // directed outbound lookup would miss it and leave a silent winner
    if (AST::FunctionDeclNode *existing =
            AST::find_implicit_conversion(owner_struct->value_type(), target)) {
        payload.collector.collect_issue<AST::Issue::DuplicateImplicitConversion>(
            payload.context.code_ref(implicit_attr->attribute_tokens),
            target.get_type_desciption(),
            owner_struct->value_type().get_type_desciption(),
            existing->declaration_site_token()
        );
        return;
    }

    owner.add_implicit_conversion(funcdecl);
}

std::optional<Parser::MemberModifiers> Parser::take_funcdecl_keyword(
    Parser::Payload &payload,
    Parser::VisibilityPrefix visibility
)
{
    auto &cursor = payload.cursor;
    MemberModifiers modifiers { visibility, std::nullopt, std::nullopt, std::nullopt, std::nullopt };

    if (cursor.is_type(Token::Type::t_identifier) && cursor.current().value() == "law") {
        modifiers.law_token.emplace(cursor.current());
        cursor.skip();
    }

    // both orders, because starts_funcdecl accepts both - a refusal about the pair is worth more than
    // one about whichever of them happened to be second
    while (cursor.is_type({ Token::Type::t_const, Token::Type::t_static, Token::Type::t_unsafe })) {
        if (cursor.is_type(Token::Type::t_static)) {
            modifiers.static_token.emplace(cursor.current());
        }
        else if (cursor.is_type(Token::Type::t_unsafe)) {
            modifiers.unsafe_token.emplace(cursor.current());
        }
        else {
            modifiers.const_token.emplace(cursor.current());
        }

        cursor.skip();
    }

    if (!cursor.is_type(Token::Type::t_function)) {
        payload.collect_unexpected_token(Token::Type::t_function);
        cursor.try_skip_to_next_statement();
        return std::nullopt;
    }

    cursor.skip();
    return modifiers;
}

AST::FunctionDeclNode *Parser::parse_funcdecl(
    Parser::Payload &payload,
    Parser::FuncDeclKind kind,
    Parser::VisibilityPrefix visibility,
    const std::vector<AST::AttributeNode *> *block_attributes
)
{
    std::optional<MemberModifiers> modifiers = take_funcdecl_keyword(payload, visibility);

    if (!modifiers.has_value()) {
        return nullptr;
    }

    return parse_funcdecl_at_name(payload, kind, *modifiers, block_attributes);
}

static constexpr const char *k_unsafe_law_function = "no program runs a 'law function'";

void Parser::refuse_misplaced_unsafe(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    if (!cursor.is_type(Token::Type::t_unsafe) || starts_lawdecl(cursor)) {
        return;
    }

    const auto at_unsafe = cursor.snapshot();
    const TokenReference written = cursor.current();
    cursor.skip();

    if (cursor.is_done()) {
        cursor.restore(at_unsafe);
        return;
    }

    std::string word = cursor.current().value();
    const char *reason = nullptr;

    if (starts_operatordecl(cursor)) {
        reason = "an operator is written without a name to look its promise up by. Write a named function instead";
    }
    else if (starts_constructor(cursor)) {
        reason = "a constructor also runs where the compiler builds the value. Write an 'unsafe static function' instead";
    }
    else if (starts_init(cursor)) {
        reason = "every constructor runs it";
    }
    else if (cursor.is_type(Token::Type::t_destructor)) {
        reason = "the compiler calls it, and nobody could write the block";
    }
    else if (cursor.is_type(Token::Type::t_identifier) && word == "law" && starts_funcdecl(cursor)) {
        word = "law function";
        reason = k_unsafe_law_function;
    }

    if (reason == nullptr) {
        cursor.restore(at_unsafe);
        return;
    }

    payload.collector.collect_issue<AST::Issue::MisplacedUnsafe>(payload.context.code_ref(written), word, reason);
}

// whether the word stays: refused where a call has nobody to write the block around it
static bool takes_unsafe(
    Parser::Payload &payload,
    Parser::FuncDeclKind kind,
    const Parser::MemberModifiers &modifiers,
    const TokenReference &nametoken
)
{
    if (!modifiers.unsafe_token.has_value()) {
        return false;
    }

    const char *reason = nullptr;

    if (modifiers.law_token.has_value()) {
        reason = k_unsafe_law_function;
    }
    else if (kind == Parser::FuncDeclKind::t_requirement
        || (payload.context.self_struct_ptr != nullptr
            && payload.context.self_struct_ptr->complex_type().kind == AST::ComplexTypeKind::t_interface)) {
        reason = "a call through the interface could not see the word";
    }

    if (reason != nullptr) {
        payload.collector.collect_issue<AST::Issue::MisplacedUnsafe>(
            payload.context.code_ref(modifiers.unsafe_token.value()),
            nametoken.value(),
            reason
        );
    }

    return reason == nullptr;
}

AST::FunctionDeclNode *Parser::parse_funcdecl_at_name(
    Parser::Payload &payload,
    Parser::FuncDeclKind kind,
    Parser::MemberModifiers modifiers,
    const std::vector<AST::AttributeNode *> *block_attributes
)
{
    auto &cursor = payload.cursor;
    const std::string doc = Parser::take_pending_doc(payload);

    // the declaration pass stops once the signature is registered; the body pass carries on into the
    // body. read off the payload rather than taken as an argument, so no caller in between has to
    // know which pass it is forwarding
    const bool symbol_only = payload.pass == Pass::t_declarations;

    // the name: an identifier, or a reserved word. `function namespace()` is unambiguous after
    // `function`. `null` / `true` / `false` stay literals and cannot be names. skip_refused_function,
    // not try_skip_to_next_statement - a body is full of `;` and `}`
    const bool name_is_word = !cursor.is_done() && token_spells_a_word(cursor.current().value());
    if (!cursor.is_type(Token::Type::t_identifier) && !name_is_word) {
        payload.collect_unexpected_token(Token::Type::t_identifier);
        Parser::skip_refused_function(payload);
        return nullptr;
    }

    if (name_is_word) {
        const std::string &spelling = cursor.current().value();
        if (spelling == "null" || spelling == "true" || spelling == "false") {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cursor.current()),
                fmt::format(
                    "'{}' is reserved and cannot be a {} name",
                    spelling,
                    payload.context.self_struct_ptr != nullptr ? "method" : "function"
                )
            );
            Parser::skip_refused_function(payload);
            return nullptr;
        }
    }

    // inside an extern block the first identifier is the C symbol, and an optional `as` renames
    // it for Echo callers: `function malloc as alloc_bytes(...)`. without the rename the symbol
    // and the Echo name are the same
    //
    // resolved before the name token is captured below, because the Echo name is what the symbol
    // table, the namespace and every call site use - only extern_symbol reaches the linker
    std::optional<std::string> extern_symbol;
    std::optional<std::string> requirement_link;
    if (kind == FuncDeclKind::t_extern || kind == FuncDeclKind::t_requirement) {
        if (cursor.peek_is_type(1, Token::Type::t_as)) {
            if (kind == FuncDeclKind::t_extern) {
                extern_symbol = cursor.current().value();
            }
            else {
                requirement_link = cursor.current().value();
            }

            cursor.skip(); // the C symbol
            cursor.skip(); // the `as` keyword

            if (!cursor.is_type(Token::Type::t_identifier)) {
                payload.collect_unexpected_token(Token::Type::t_identifier);
                Parser::skip_refused_function(payload);
                return nullptr;
            }
        }
        else if (kind == FuncDeclKind::t_extern) {
            extern_symbol = cursor.current().value();
        }
    }

    // fetch the function name and skip it
    auto nametoken = cursor.current();
    cursor.skip();

    // check for optional generic type parameters: <T, U, ...>
    std::vector<ParsedTypeParam> parsed_type_params = parse_type_param_list(payload);

    // next token needs to be an open parenthesis
    if (!cursor.is_type(Token::Type::t_open_paren)) {
        payload.collect_unexpected_token(Token::Type::t_open_paren);
        Parser::skip_refused_function(payload);
        return nullptr;
    }

    // a module's passes must land on *one* node per declaration, or the body pass's body is attached
    // to a node no call resolves to. they are matched on where the declaration is written rather than
    // on its name: the name identifies an overload *set*, and this decision has to be made here, at
    // the name token, before the parameter list that would tell the overloads apart has been parsed
    AST::FunctionDeclNode *funcdecl = payload.collector.functions.find_by_declaration_site(nametoken);

    if (funcdecl == nullptr) {
        funcdecl = &payload.context.emplace_node<AST::FunctionDeclNode>(nametoken);
    }

    // set the namespace of the function
    funcdecl->ast_namespace = payload.context.current_namespace;
    funcdecl->extension_of = payload.context.extension_of;

    // who may call it, and where it was written to answer that against. written in both passes, which is
    // safe by construction: they read the same tokens at the same index, so the second computes what the
    // first already recorded - the same standing every other field reconciled on a declaration site has
    funcdecl->visibility = modifiers.visibility.value;
    funcdecl->declared_in = AST::origin_at(payload.context);
    funcdecl->is_specification = modifiers.law_token.has_value();
    funcdecl->is_unsafe = takes_unsafe(payload, kind, modifiers, nametoken);

    // a `function` written inside a `{ }` block is a scoped declaration - the lexical namespace above
    // is the block's - and it has no access to the enclosing frame. an enclosing *type parameter* is
    // exactly such an access: `T` would resolve through the type-param scope stack and silently make
    // this declaration depend on a substitution nothing will ever hand it, so it is rejected outright
    // rather than lowered against an unresolved generic. lifted once closures can be generic
    if (payload.context.current_namespace != nullptr
        && payload.context.current_namespace->is_lexical()
        && payload.context.has_visible_type_params())
    {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(nametoken),
            fmt::format(
                "'{}' cannot be declared inside a generic function's body - it has no access to the "
                "enclosing type parameters. Declare it at file scope instead.",
                nametoken.value()
            )
        );
        Parser::skip_refused_function(payload);
        return nullptr;
    }

    // a `function` written inside a struct body is a method: the enclosing struct arrived on the
    // context, and it is the only thing that distinguishes this from a free function
    AST::TypeDeclNode *owner_struct = payload.context.self_struct_ptr;
    AST::TypeNode *self_type = payload.context.receiver_type(modifiers.is_const());

    // **two questions, not one**, ever since `static function` existed. is_owned decides what carries
    // the declaration - the owner's method table, the mangled name's owner segment, the inherited type
    // parameters. has_receiver decides whether a `$this` is pushed ahead of what the user wrote.
    //
    // they were one predicate while every function written in a struct body had a receiver, and the
    // sites below that need the second are exactly the ones a static would silently break - see
    // FunctionDeclNode::has_receiver, which is this same split on the declaration
    const bool is_owned = owner_struct != nullptr;
    const bool has_receiver = is_owned && self_type != nullptr && !modifiers.is_static();

    // `static` is a member modifier: there is no type for the function to belong to at file scope,
    // and no receiver to have suppressed. reported and then ignored, so the declaration still
    // registers as the free function it was written as and calls to it get ordinary diagnostics
    if (modifiers.is_static() && !is_owned) {
        payload.collector.collect_issue<AST::Issue::StaticOutsideType>(
            payload.context.code_ref(modifiers.static_token.value()),
            nametoken.value()
        );

        modifiers.static_token.reset();
    }

    // `const` says what a receiver may do, and a static has none - so the pair is not a redundancy to
    // drop but a question about a parameter that is not there. reported at the `const`, which is the
    // modifier that does not apply, and then dropped so the declaration still registers as the static
    // it was written as
    //
    // asked here rather than where the two were read, so the message can name the function: at the
    // modifiers the cursor has not reached the name yet. `has_receiver` above already accounts for it
    if (modifiers.is_const() && modifiers.is_static()) {
        payload.collector.collect_issue<AST::Issue::ConstOnStaticFunction>(
            payload.context.code_ref(modifiers.const_token.value()),
            nametoken.value()
        );

        modifiers.const_token.reset();
    }

    // `const` qualifies a *receiver*, so there is nothing for it to say about a free function or an
    // extern one - their parameters carry their own const, where the caller can see it. reported and
    // then ignored rather than refused outright, so the declaration still registers and every call
    // to it gets an ordinary diagnostic instead of "unknown function"
    //
    // no reset is needed to ignore it: outside a struct body there is no const receiver
    // node to have bound, which is what `has_receiver` being false above already says
    if (modifiers.is_const() && !has_receiver) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(modifiers.const_token.value()),
            fmt::format(
                "'{}' is not a method, so it cannot be declared const - only a receiver is what "
                "`const` would qualify. Write `const` on the parameters that are read-only instead.",
                nametoken.value()
            )
        );
    }

    // a method of a generic struct carries the owner's parameters ahead of its own, so that one
    // TypeSubstitution binds both: the owner's T from the receiver argument, its own U from the rest
    // declare_type_parameters owns that shape - what is shared, what is re-declared, and where the
    // split falls
    //
    // is_owned rather than has_receiver: a **static** of a generic owner carries them too, and has to.
    // `result<T, E>::ok` names T and E in its signature and its body with no receiver to bind them
    // from - the call site's owner is what binds them instead, through AST::static_owner_bindings
    std::vector<AST::TypeParamDecl *> inherited_params;
    if (is_owned && owner_struct->is_generic()) {
        inherited_params = owner_struct->type_parameters();
    }

    // declare, open the scope, re-read each colon with the names visible. the scope is
    // pushed unconditionally, even when empty, so that a non-generic function nested in
    // a generic owner leaves the owner's parameters visible. a method's `U : Cmp<T>`
    // resolves T because the inherited prefix is in the same list
    AST::TypeParamScope type_param_scope = install_type_parameters(payload, *funcdecl, parsed_type_params, inherited_params);

    // skip the open parenthesis
    cursor.skip();

    // create an empty base scope for the function and the arguments to sit in
    auto &funcscope = payload.context.emplace_node<AST::ScopeNode>();

    // rebuilt off to the side so the live declaration keeps its previous signature until this
    // list is complete. ranking a method with args.clear()'d used to write filled[0] of an
    // empty vector
    std::vector<AST::VarDeclNode *> rebuilt;

    // the receiver is a real parameter, ahead of everything the caller wrote - see
    // Parser::push_receiver_param, shared with the destructor arm
    if (has_receiver) {
        funcdecl->member_kind = AST::MemberKind::t_method;
        push_receiver_param(payload, rebuilt, funcscope, self_type, nametoken);

        // `function take(mv $this)`: `$this` is by-value T and the call `$h->take()` consumes `$h`.
        // written as the first parameter because `$this` is otherwise planted and unspellable
        if (cursor.is_type(Token::Type::t_mv)
            && cursor.peek_is_type(1, Token::Type::t_varname)
            && cursor.peek(1).value() == "$this") {
            cursor.skip();
            cursor.skip();

            if (modifiers.is_const()) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(modifiers.const_token.value()),
                    fmt::format(
                        "'{}' cannot be const and consume '$this' - a const method only reads the "
                        "receiver.",
                        nametoken.value()
                    )
                );
            }

            if (self_type != nullptr && self_type->type.is_pointer()) {
                auto &value_type = payload.context.emplace_node<AST::TypeNode>(
                    AST::ValueType::make_mutable(self_type->type.pointee())
                );
                rebuilt[0]->set_type_node(&value_type);
            }

            rebuilt[0]->takes_ownership = true;

            if (cursor.is_type(Token::Type::t_comma)) {
                cursor.skip();
            }
        }
    }
    else if (modifiers.is_static()) {
        // the whole of what `static` does to the shape: the kind is set and no receiver is pushed, so
        // args[0] is whatever the user wrote first. everything else about the declaration - the owner,
        // the inherited type parameters, the mangled name - is a method's
        funcdecl->member_kind = AST::MemberKind::t_static_method;
    }

    // parse the function arguments
    if (!parse_parameter_list(payload, rebuilt, funcscope, nametoken)) {
        funcdecl->replace_args(std::move(rebuilt));
        return nullptr;
    }

    funcdecl->replace_args(std::move(rebuilt));

    // next token should be ":" for the return type
    if (!cursor.is_type(Token::Type::t_colon)) {
        payload.collect_unexpected_token(Token::Type::t_colon);
        Parser::skip_refused_function(payload);
        return nullptr;
    }

    // skip the colon
    cursor.skip();

    // parse the return type
    if (!can_parse_type(payload)) {
        payload.collect_unexpected_token(Token::Type::t_identifier);
        Parser::skip_refused_function(payload);
        return nullptr;
    }

    funcdecl->return_type = parse_type(payload);

    // `where` is an ordinary identifier, recognised only after the return type. the scan
    // itself lives in TypeParamParser so this function does not grow another loop
    if (!parse_where_clauses(payload, *funcdecl)) {
        Parser::skip_refused_function(payload);
        return nullptr;
    }

    // **here rather than after the body**: the return type one line
    // up is the last thing an attribute could have something to say about, and `#[implicit]` below
    // needs the whole signature. it also has to run in *both* passes - the declaration pass returns
    // further down without ever reaching a body - and that is what fixes a leak rather than works
    // around one: an attribute a method left on the stack was drained by the next `struct` to come
    // along (TypeDeclParser's own collect_attributes), landing on a type declaration that never
    // asked for it
    Parser::drain_attributes(payload, funcdecl->attributes, AST::AttributeSite::t_function);
    funcdecl->doc_comment = doc;

    // an `extern { }` may carry attributes for every function in it (`#[wasm: import "env"]
    // extern { ... }`). the block parser drained those before the `{` and hands a copy here;
    // a function's own attribute of the same name already sits on the list, so it wins
    if (block_attributes != nullptr) {
        for (AST::AttributeNode *attr : *block_attributes) {
            if (attr == nullptr) {
                continue;
            }

            if (funcdecl->attributes.get_first(attr->attribute_id.value()) == nullptr) {
                funcdecl->attributes.push_back(attr);
            }
        }
    }

    // the signature is complete, so this is the earliest point the declaration can join its
    // overload set. registering in *both* passes is intentional and cheap: the symbol pass makes
    // the declaration visible to calls written above it and in other files, and the full pass
    // finds its own declaration site already present and returns the same handle
    if (is_owned) {
        // a method joins its owner's method table instead, so it is reachable through a receiver
        // and not as a free function of the enclosing namespace. owner_type is what tells the
        // mangler and every diagnostic that the first parameter is not one the user wrote
        funcdecl->owner_type = &owner_struct->complex_type();

        // **two tables, because there are two ways to reach one and they must not overlap.** a static
        // is reached by naming its type and never through a receiver, so putting it in the method
        // table would make `$box->make(1)` resolve - a call whose args[0] the callee never declared
        if (funcdecl->is_static_method()) {
            payload.collector.functions.register_static_function(
                payload.collector,
                payload.context.code_ref(nametoken),
                funcdecl,
                owner_struct->complex_type()
            );
        }
        else {
            payload.collector.functions.register_member_function(
                payload.collector,
                payload.context.code_ref(nametoken),
                funcdecl,
                owner_struct->complex_type()
            );
        }
    }
    else {
        payload.collector.functions.register_function(
            payload.collector,
            payload.context.code_ref(nametoken),
            funcdecl
        );
    }

    // ...and then, of an already-registered declaration, the second fact `#[implicit]` states about
    // it. outside the branch above rather than in its method arm, because "only a method can declare
    // one" is a diagnostic this owes and a helper called only for methods could never report it
    publish_declaration_markers(payload, funcdecl, owner_struct, nametoken);

    if (kind == FuncDeclKind::t_requirement) {
        funcdecl->abi_link_name = requirement_link.value_or(nametoken.value());
    }

    // an extern declaration ends here, in both parser passes, so this is the single place that
    // owns its tail. doing it before the symbol_only return below is deliberate: the symbol pass
    // and the full pass build separate nodes for the same declaration, a cross-module call
    // resolves through the symbol pass's node while codegen emits from the full pass's, and the
    // two only agree because they mangle identically. if just one of them knew it was extern, the
    // call would reference `_mem_alloc_bytesZZ...` while the definition was named `malloc`
    if (kind == FuncDeclKind::t_extern) {
        // a raw symbol has exactly one definition, so it cannot have one body per instantiation
        // this is why `mem::alloc<T>` is Echo code over a concrete `alloc_bytes` rather than an
        // extern of its own
        if (funcdecl->is_generic()) {
            payload.collector.collect_issue<AST::Issue::ExternGeneric>(
                payload.context.code_ref(nametoken),
                "An extern function cannot be generic - a single C symbol has no per-instantiation body"
            );
            Parser::skip_refused_function(payload);
            return nullptr;
        }

        // the body lives in another object file. a body here would be compiled under the raw
        // symbol and collide with the real definition at link time
        if (!cursor.is_type(Token::Type::t_semicolon)) {
            payload.collector.collect_issue<AST::Issue::ExternHasBody>(
                payload.context.code_ref(nametoken),
                "An extern function declaration cannot have a body - it must end with ';'"
            );
            Parser::skip_refused_function(payload);
            return nullptr;
        }

        cursor.skip(); // the semicolon

        funcdecl->extern_symbol = extern_symbol;

        if (!symbol_only) {
            payload.context.declaration_scope().add_funcdecl(*funcdecl);
        }

        return funcdecl;
    }

    // an interface requirement with a body: the body goes to its default, in both passes
    if (Parser::starts_default_body(payload, *funcdecl)) {
        if (!Parser::parse_default_body(payload, *funcdecl, nametoken, symbol_only)) {
            return nullptr;
        }

        return funcdecl;
    }

    // the declaration pass takes the signature and then walks the *declarations* of the body, so a
    // `function` written inside this one joins its block's overload set before any call to it is read.
    // consumed here rather than by the caller: both of this pass's callers - the file walk and the
    // struct member walk - want exactly this, and the body is this function's to know the shape of
    if (symbol_only) {
        if (cursor.is_type(Token::Type::t_open_brace)) {
            // the frames this opens have to be *exactly* the ones the body pass opens below, or the two
            // passes read one declaration differently and the first to reach it wins: without the null
            // self a `function` nested in a method body registers as another method of the owner here,
            // and the body pass then finds the site already claimed and never puts it in an overload set
            // at all - the name resolves nowhere. one guard, so the two sites cannot drift apart
            //
            // opened before the surface walk, because the block's lexical namespace is named after this
            // function and the walk mints it
            AST::FunctionBodyScope body_scope(payload.context, funcdecl);

            Parser::parse_declaration_surface(payload, cursor.current());
        }
        // a **bodyless** declaration's terminator, consumed in this pass too - the same reason the
        // extern arm above consumes its own: a declaration's tail belongs to the parser that knows the
        // declaration's shape, and leaving it means the caller's walk meets a stray ';'. at file scope
        // that was silently tolerated, so only an interface requirement in a body walk surfaced it
        else if (cursor.is_type(Token::Type::t_semicolon)) {
            cursor.skip();
        }

        return funcdecl;
    }

    // the declaration goes to the file root, never into the body it was written in. a nested `function`
    // is a scoped declaration, not a closure: its *name* belongs to the block, while the declaration
    // itself is an ordinary top-level one. codegen emits bodies from the file root's children and
    // AST::OwnershipPass resolves drops from the same list, so one left in a body scope would be both
    // undefined at link time and never ownership-resolved
    //
    // added before the body is parsed so a recursive call inside it resolves
    payload.context.declaration_scope().add_funcdecl(*funcdecl);

    // if next token is a semicolon we are done for now
    if (cursor.is_type(Token::Type::t_semicolon)) {
        cursor.skip();

        // a bodyless declaration gets its implementation from one of two places: an LLVM
        // intrinsic, which still becomes a real llvm::Function, or a compiler builtin, which has
        // no symbol at all and whose call sites fold to a constant
        //
        // an intrinsic is spelled as a **string** because an LLVM intrinsic name is free text with
        // dots in it; a builtin is spelled as a **name**, because the set is closed and a closed
        // vocabulary reads bare - the same rule `#[if: os == darwin]` has always followed
        const std::string intrinsic_name(AST::compiler_attribute::intrinsic);
        const std::string builtin_name(AST::compiler_attribute::builtin);

        if (auto *intrinsic_attr = funcdecl->attributes.get_first(intrinsic_name)) {
            funcdecl->intrinsic = read_attribute_value(payload, intrinsic_attr, intrinsic_name, [](AST::AttributeReader &reader, const AST::AttributeValue &written) {
                return reader.string(written);
            });

            if (!funcdecl->intrinsic) {
                return nullptr;
            }
        }

        if (auto *builtin_attr = funcdecl->attributes.get_first(builtin_name)) {
            funcdecl->builtin = read_attribute_value(payload, builtin_attr, builtin_name, [](AST::AttributeReader &reader, const AST::AttributeValue &written) {
                std::optional<std::string> value = reader.name(written);

                if (value.has_value() && !AST::is_known_builtin(value.value())) {
                    reader.refuse(written.span, fmt::format("Unknown compiler builtin '{}'.", value.value()));
                    value.reset();
                }

                return value;
            });

            if (!funcdecl->builtin) {
                return nullptr;
            }

            if (AST::builtin_kind_for(funcdecl->builtin.value()) == AST::BuiltinKind::t_source_here) {
                payload.collector.core_types.bind_source_here(funcdecl);
            }
        }

        return funcdecl;
    }

    if (!parse_function_body(payload, *funcdecl, funcscope)) {
        return nullptr;
    }

    return funcdecl;
}
