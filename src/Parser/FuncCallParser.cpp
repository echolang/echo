#include "Parser/FuncCallParser.h"

#include "Parser/ExprParser.h"
#include "Parser/LawDeclParser.h"
#include "Parser/TypeParser.h"
#include "Parser/NamespaceParser.h"

#include "AST/ASTLaw.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTTypeParam.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"
#include "AST/VarDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/ASTCallResolution.h"
#include "AST/ASTFile.h"
#include "AST/ASTImport.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTSymbol.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTVisibility.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/OperatorNode.h"
#include "AST/TypeCastNode.h"

#include <fmt/core.h>
#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <utility>

// takes an already-built call node as far as the types known at parse time allow, through
// AST::CallResolver - which is also what the monomorphizer's fixpoint re-enters to finish it
//
// no candidate list is passed in: the resolver derives one from what the *node* carries, the
// namespace for a free call and the receiver's type for a member one, because it has to be able to
// derive it again in a later round. `t_unknown_name` is handed back rather than reported here, so
// each caller keeps its own wording - "no such function" and "no such member" are different errors,
// located at different tokens
//
// every other diagnostic anchors on `call.token_function_name` rather than on a token passed
// alongside, so a message cannot name a token the node it describes disagrees with
static AST::CallResolver::Result resolve_funccall(Parser::Payload &payload, AST::FunctionCallExprNode &funcall);

// an optional explicit type-argument list, `<int32, float64>`, consumed through its closing `>`
// answers true when there was none to read at all, false when the tokens are not a list after all
//
// `speculative` is the only difference between the callers, and it is a reporting policy, not a second
// grammar: what settles whether a `<` opened a list is the caller's `(` test, and only a caller that can
// *reinterpret* the tokens needs the failure kept quiet. Two can - `$a->count < 3` and, since compile-time
// constants made a bare identifier a value operand, `LIMIT < $n`. A speculative failure therefore reports
// nothing and leaves the caller to restore its snapshot; a committed one is an error, which is right at a
// statement head where nothing else could have been meant
static bool parse_explicit_type_args(
    Parser::Payload &payload,
    const TokenReference &at_token,
    std::vector<AST::TypeNode *> &type_args,
    bool speculative
)
{
    auto &cursor = payload.cursor;

    if (!cursor.is_type(Token::Type::t_open_angle)) {
        return true;
    }

    cursor.skip(); // the '<'

    while (!cursor.is_generic_close()) {
        // can_parse_type is what ends the list: parse_type never answers null for an arbitrary
        // token, it skips the token and answers `unknown`. ungated, the `<` of `$a->count < 3`
        // consumed every remaining token in the file - one arena-allocated TypeNode each, which
        // outlive the rollback, so a file of such comparisons was quadratic in time and memory
        //
        // an integer literal is a const-generic argument (`fill<4>($a)` / `fill<0x10>($a)`),
        // not a type. accepted here rather than in can_parse_type, which is also the
        // statement-head scan. a value parameter in the same position is the sibling:
        // `fill<N>($a)` inside `function f<const usize N>` - parse_type would refuse it
        const AST::TypeParamDecl *value_param = nullptr;
        if (cursor.is_type(Token::Type::t_identifier)) {
            const AST::TypeParamDecl *named = payload.context.find_type_param(cursor.current().value());
            if (named != nullptr && named->is_value_param()) {
                value_param = named;
            }
        }

        if (!cursor.is_done() && AST::token_is_integer_literal(cursor.current().type())) {
            const TokenReference token = cursor.current();
            cursor.skip();

            const std::optional<AST::IntegerTokenBits> bits = AST::integer_token_bits(token);
            if (!bits.has_value()) {
                if (!speculative) {
                    payload.collector.collect_issue<AST::Issue::GenericError>(
                        payload.context.code_ref(token),
                        "This integer is not a valid const generic argument"
                    );
                }
                return false;
            }

            AST::TypeNode &node = payload.context.emplace_node<AST::TypeNode>(
                AST::intern_const_generic_token(*bits),
                token
            );
            type_args.push_back(&node);
        } else if (value_param != nullptr) {
            AST::TypeNode &node = payload.context.emplace_node<AST::TypeNode>(
                AST::ValueType::make_type_param(value_param),
                cursor.current()
            );
            type_args.push_back(&node);
            cursor.skip();
        } else if (cursor.is_done() || !Parser::can_parse_type(payload)) {
            if (!speculative) {
                payload.collector.collect_issue<AST::Issue::UnexpectedToken>(
                    payload.context.code_ref(at_token),
                    Token::Type::t_close_angle,
                    Token::Type::t_unknown
                );
            }

            return false;
        } else {
            auto *type_node = Parser::parse_type(payload, /*report=*/!speculative);
            if (type_node == nullptr) {
                // parse_type has already reported whatever it could not read
                return false;
            }

            if (auto refusal = AST::void_as_value_refusal(type_node->type)) {
                if (!speculative) {
                    const TokenReference &at = type_node->type_token.value_or(at_token);
                    payload.collector.collect_issue<AST::Issue::GenericError>(
                        payload.context.code_ref(at),
                        std::move(refusal.value())
                    );
                }
                return false;
            }

            if (auto refusal = AST::bare_generic_type_refusal(type_node->type)) {
                // keep the list and the node. returning false here is "this `<` was not a
                // type-argument list", which in an expression restores the snapshot and reads
                // `map < string` as a comparison - a crash in visibility_refusal, not a diagnostic.
                // report even when speculative: `map<string, AssetRef>()` is an assignment RHS
                const TokenReference &at = type_node->type_token.value_or(at_token);
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(at),
                    std::move(refusal.value())
                );
            }

            type_args.push_back(type_node);
        }

        if (cursor.is_type(Token::Type::t_comma)) {
            cursor.skip();
        } else if (!cursor.is_generic_close()) {
            // a comparison never sits a second type here: `LIMIT < $n` fails can_parse_type
            // on the first argument. `map<string int32>()` is a type-arg list missing a comma
            if (speculative && !Parser::can_parse_type(payload)) {
                return false;
            }

            payload.collect_unexpected_token(Token::Type::t_comma);

            if (!Parser::can_parse_type(payload)) {
                return false;
            }

            continue;
        }
    }

    cursor.consume_generic_close(); // the '>', splitting a '>>' if present

    return true;
}

// the argument list of a call, from just past the `(` through the `)`. answers false having reported,
// leaving the recovery to the caller
//
// shared by all three call forms so the "unterminated argument list" diagnostic and the optional-comma
// rule exist once - anything the argument grammar grows later (defaults, named arguments) is written
// here rather than in each. a direct call has its expected types on its declaration and does not know
// them until the call resolves, so it passes none; an indirect call reads them off the callee's
// signature and passes them, which is what types a literal argument by its destination
//
// past the end of `expected_types` an argument types itself - the arity mismatch is the caller's to
// report, where the whole list is in view rather than one argument
static bool parse_call_arguments(
    Parser::Payload &payload,
    const TokenReference &at_token,
    std::vector<AST::ExprNode *> &args,
    std::vector<AST::CallArgumentName> *names = nullptr,
    const std::vector<AST::ValueType> *expected_types = nullptr
)
{
    auto &cursor = payload.cursor;

    if (names != nullptr) {
        names->resize(args.size());
    }

    bool seen_named = false;

    while (!cursor.is_type(Token::Type::t_close_paren)) {
        if (cursor.is_done()) {
            payload.collector.collect_issue<AST::Issue::UnexpectedToken>(
                payload.context.code_ref(at_token),
                Token::Type::t_close_paren,
                Token::Type::t_unknown
            );
            return false;
        }

        AST::CallArgumentName name;

        const bool named_parameter = cursor.is_type(Token::Type::t_varname)
            && cursor.peek_is_type(1, Token::Type::t_colon);
        // **a reserved word is a label here.** `make(function: 3)` names the parameter, and nothing
        // starts after a label, so the word has no keyword meaning to collide with
        const bool named_label = (cursor.is_type(Token::Type::t_identifier)
                || (!cursor.is_done() && token_spells_a_word(cursor.current().value())))
            && cursor.peek_is_type(1, Token::Type::t_colon);

        if (named_parameter || named_label) {
            if (names == nullptr) {
                payload.collector.collect_issue<AST::Issue::NamedArgumentNotCallable>(
                    payload.context.code_ref(cursor.current()),
                    "Named arguments need a function declaration to bind to."
                );
                cursor.try_skip_to_next_statement();
                return false;
            }

            name.kind = named_parameter ? AST::ArgumentNameKind::t_parameter : AST::ArgumentNameKind::t_label;
            name.token.emplace(cursor.current());
            cursor.skip();
            cursor.skip();

            const std::string spelling = name.token->value();
            for (const AST::CallArgumentName &earlier : *names) {
                if (earlier.kind == name.kind && earlier.token.has_value()
                    && earlier.token->value() == spelling) {
                    payload.collector.collect_issue<AST::Issue::DuplicateArgumentName>(
                        payload.context.code_ref(name.token.value()),
                        fmt::format("The argument '{}' is specified more than once.", spelling)
                    );
                    cursor.try_skip_to_next_statement();
                    return false;
                }
            }

            // `$param:` starts the named section, after which a positional is illegal.
            // a declared `label:` is required and may sit among positionals - `listen(forEvent: "click", $fn)`
            if (named_parameter) {
                seen_named = true;
            }
        } else if (seen_named) {
            payload.collector.collect_issue<AST::Issue::PositionalAfterNamed>(
                payload.context.code_ref(cursor.current()),
                "A positional argument cannot follow a named one."
            );
            cursor.try_skip_to_next_statement();
            return false;
        }

        AST::TypeNode *expected = nullptr;
        if (expected_types != nullptr && args.size() < expected_types->size()) {
            expected = &payload.context.emplace_node<AST::TypeNode>((*expected_types)[args.size()]);
        }

        auto *arg = Parser::parse_expr(payload, expected);
        if (arg == nullptr) {
            // an issue was already collected by the failed sub-parse; abort this call rather than
            // propagating a null argument into the funccall node
            return false;
        }

        args.push_back(arg);
        if (names != nullptr) {
            names->push_back(name);
        }

        if (cursor.is_type(Token::Type::t_comma)) {
            cursor.skip();
        }
    }

    cursor.skip(); // the ')'

    return true;
}

bool Parser::starts_indirect_call_statement(Parser::Cursor &cursor)
{
    return cursor.is_type_sequence(0, { Token::Type::t_varname, Token::Type::t_open_paren });
}

bool Parser::starts_call_statement(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    // walk any number of `identifier ::` pairs, so `a::b::foo(` is recognised as readily as
    // `foo(`. the namespace prefix is not consumed here - this only looks
    const size_t offset = peek_past_namespace_prefix(payload);

    if (!cursor.peek_is_type(offset, Token::Type::t_identifier)) {
        return false;
    }

    // `(` is a plain call, `<` an explicitly parameterised one. Unambiguous **here** because this is a
    // statement head: a bare identifier can be a comparison operand now that a compile-time constant is
    // one, but `LIMIT < $n;` as a whole statement computes a value nobody reads. In an operand position the
    // `<` is speculative instead - see parse_funccall's out_is_call
    return cursor.peek_is_type(offset + 1, Token::Type::t_open_paren)
        || cursor.peek_is_type(offset + 1, Token::Type::t_open_angle);
}

bool Parser::starts_static_property_statement(Parser::Payload &payload)
{
    // **the one shape a statement can start with that reaches no other arm.** the vardecl branch is
    // anchored on a `$name` at the head, the call branch on an identifier followed by a `(`, and the
    // constant-chain branch on an identifier followed by a `->` - so `Session::$count = 1;` matched
    // none of them and fell to the catch-all, which reported an unexpected identifier
    //
    // the shape itself is Parser::starts_static_property's, which is also what the operand parser
    // measures - so the branch this dispatch takes and the production it hands off to cannot disagree
    return Parser::starts_static_property(payload.cursor);
}

bool Parser::starts_constant_chain_statement(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    // the same namespace walk starts_call_statement does, so `std::io::stdout->` is recognised as
    // readily as a bare `stdout->`
    const size_t offset = peek_past_namespace_prefix(payload);

    if (!cursor.peek_is_type(offset, Token::Type::t_identifier)) {
        return false;
    }

    return cursor.peek_is_type(offset + 1, Token::Type::t_accessorlr);
}

AST::IndirectCallExprNode *Parser::parse_indirect_call(
    Parser::Payload &payload,
    AST::ExprNode *callee,
    const TokenReference &at
)
{
    auto &cursor = payload.cursor;

    assert(cursor.is_type(Token::Type::t_open_paren) && "parse_indirect_call called off an argument list");

    const AST::ValueType callee_type = AST::value_type_of(callee->result_type());

    // reported here rather than in the type checker because the *shape* is what is wrong: `$x(1)` on a
    // non-callable is not a call with bad arguments, it is not a call at all
    //
    // **an undetermined callee is "ask again later", not an error.** a foreach binding is untyped
    // until AST::ForeachLowering fills V, a match binding is `unknown&` until MatchResolution, and
    // `$fns[0](3)` has no element type until OperatorRewriter attaches `operator []`. the same
    // standing parse_member_call gives an undetermined receiver. arity is TypeChecker's once a
    // signature is in hand, parse-time or later - planting on a mismatch is what lets that walk
    // see the node
    if (!callee_type.has_signature() && !AST::is_undetermined_type(callee_type)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(at),
            fmt::format(
                "'{}' is a '{}', which cannot be called.",
                at.value(), callee_type.get_type_desciption()
            )
        );
        cursor.try_skip_to_next_statement();
        return nullptr;
    }

    cursor.skip(); // the open paren

    std::vector<AST::ExprNode *> arguments;

    // a known signature types literals by destination here, the way a direct call cannot until it
    // resolves. a pending callee passes none; AST::type_destination_literals fills them in once
    // the binding or the index has a type
    const std::vector<AST::ValueType> *expected_types =
        callee_type.has_signature() ? &callee_type.signature().parameter_types : nullptr;

    if (!parse_call_arguments(payload, at, arguments, nullptr, expected_types)) {
        return nullptr;
    }

    return &payload.context.emplace_node<AST::IndirectCallExprNode>(callee, std::move(arguments), at);
}

AST::FunctionCallExprNode *Parser::parse_funccall(
    Parser::Payload &payload,
    const AST::Namespace *requested_namespace,
    bool *out_is_call,
    const Parser::CallLookup &lookup
)
{
    // the whole call, so declining can put the name back too - the caller has to be able to read it as
    // something else entirely
    const auto before_call = payload.cursor.snapshot();

    // asking for this is what makes the `<` speculative, exactly as it is in parse_member_call
    const bool speculative = out_is_call != nullptr;
    if (speculative) {
        *out_is_call = false;
    }

    // a call is `name(` or, with explicit type arguments, `name<...>(`
    if (!payload.cursor.is_type_sequence(0, {Token::Type::t_identifier, Token::Type::t_open_paren}) &&
        !payload.cursor.is_type_sequence(0, {Token::Type::t_identifier, Token::Type::t_open_angle})) {
        payload.collect_unexpected_token(Token::Type::t_identifier);
        payload.cursor.try_skip_to_next_statement();
        return nullptr;
    }

    auto funcname_token = payload.cursor.current();

    AST::ValueType constructed = lookup.constructed_type;
    bool consumed_type = false;

    // an alias has no constructor of its own name, so the type grammar has to apply it.
    // `Page<int32>(...)` and `app::T2(5)` are the same production; skip_type_arguments is
    // the silent peek so `LIMIT < $n` and a generic alias used as a comparison stay comparisons.
    // a type already answers through the constructor overload set; taking that path here
    // would steal `type_id<int32>()` from the generic function of the same name
    const bool may_be_alias = !lookup.shorthand_dot.has_value()
        && lookup.static_owner.is_unknown()
        && constructed.is_unknown()
        && lookup.law_name.empty();

    if (may_be_alias) {
        AST::Symbol *symbol = requested_namespace == nullptr
            ? Parser::find_unqualified_type(
                payload,
                funcname_token.value(),
                *payload.context.current_namespace
            )
            : payload.collector.namespaces.find_symbol(
                funcname_token.value(),
                *requested_namespace,
                payload.reach()
            );

        if (symbol != nullptr && symbol->type() == AST::SymbolType::t_alias) {
            const auto at_name = payload.cursor.snapshot();
            payload.cursor.skip();
            const bool constructing = Parser::skip_type_arguments(payload.cursor)
                && payload.cursor.is_type(Token::Type::t_open_paren);
            payload.cursor.restore(at_name);

            if (constructing) {
                AST::Namespace *saved = payload.context.current_namespace;
                if (requested_namespace != nullptr) {
                    payload.context.current_namespace =
                        const_cast<AST::Namespace *>(requested_namespace);
                }

                AST::TypeNode *parsed = Parser::parse_type(payload);
                payload.context.current_namespace = saved;

                if (parsed != nullptr) {
                    constructed = parsed->type;
                }
                consumed_type = true;
            }
        }
    }

    const AST::Namespace *imported_ns = nullptr;
    std::string imported_name;
    const bool may_import = requested_namespace == nullptr
        && !lookup.shorthand_dot.has_value()
        && lookup.static_owner.is_unknown()
        && constructed.is_unknown()
        && !consumed_type
        && lookup.law_name.empty();
    const bool imported = may_import && AST::apply_item_import(
        AST::file_of(payload.context),
        payload.collector,
        funcname_token.value(),
        imported_ns,
        imported_name
    );

    std::vector<AST::TypeNode *> explicit_type_args;
    bool type_args_read = true;

    if (consumed_type) {
        // parse_type already consumed the type spelling; the cursor sits on `(`
    }
    else if (!constructed.is_unknown()) {
        // T(...) or a nested type whose application the caller already folded in
        payload.cursor.skip();
        type_args_read = Parser::skip_type_arguments(payload.cursor);
    }
    else {
        payload.cursor.skip();

        // optional explicit type arguments: name<int, float>(...)
        //
        // **speculative when the caller can reinterpret**, and that is not a nicety: a bare identifier
        // can be a comparison operand - a compile-time constant is one - so `LIMIT < $n` arrives
        // here with the cursor on a `<` that opens no type argument list. The only thing
        // that settles it is whether a `(` follows the close, which is the rule parse_member_call already
        // lives by for the same reason: `$a->count < 3`
        type_args_read = parse_explicit_type_args(payload, funcname_token, explicit_type_args, speculative);
    }

    if (!type_args_read || !payload.cursor.is_type(Token::Type::t_open_paren)) {
        // the tokens go back exactly as they were, including the '>>' split state - which is why this
        // restores a snapshot rather than counting tokens back
        if (speculative) {
            payload.cursor.restore(before_call);
            return nullptr;
        }

        // a list that failed to read has already reported itself; a missing `(` after a good one has not
        if (type_args_read) {
            payload.collect_unexpected_token(Token::Type::t_open_paren);
        }

        payload.cursor.try_skip_to_next_statement();
        return nullptr;
    }

    // committed: from here on this is a call, and a failure is reported rather than reinterpreted
    if (speculative) {
        *out_is_call = true;
    }

    // skip the open parenthesis
    payload.cursor.skip();

    // parse the arguments
    std::vector<AST::ExprNode *> args;
    std::vector<AST::CallArgumentName> names;
    if (!parse_call_arguments(payload, funcname_token, args, &names)) {
        payload.cursor.try_skip_to_next_statement();
        return nullptr;
    }

    auto &funcall = payload.context.emplace_node<AST::FunctionCallExprNode>(funcname_token, args);
    funcall.argument_names = std::move(names);
    funcall.explicit_type_args = explicit_type_args;

    // a qualified call names the namespace to look in; an unqualified one starts at the one it is
    // written in and the registry walks outward from there
    //
    // recorded on the node rather than only used here, because the lookup has to be repeatable: a
    // call the parser cannot settle is re-resolved from the fixpoint, and by then there is no
    // enclosing namespace to read off the parser context. one lookup against one store, either way -
    // two lookups - the enclosing scope chain first and the namespace symbol table as a
    // fallback - would make `a::foo()` prefer a same-named scope entry over the namespace it
    // explicitly asked for
    //
    // a **static** call names neither: its candidates come from the type, so the namespace is left
    // null and nothing walks outward from it. that omission is the whole of what stops `Foo::f()`
    // from quietly resolving to an enclosing free `f`. a **shorthand** names neither yet, and leaving
    // both unset is the honest state - not a lookup that found nothing. a destination that already
    // names the owner fills static_owner too
    if (lookup.shorthand_dot.has_value()) {
        funcall.token_shorthand_dot.emplace(lookup.shorthand_dot.value());

        if (!lookup.static_owner.is_unknown()) {
            funcall.static_owner = lookup.static_owner;
        }
    }
    else if (!constructed.is_unknown()) {
        funcall.constructed_type = constructed;
    }
    else if (!lookup.static_owner.is_unknown()) {
        funcall.static_owner = lookup.static_owner;
    }
    else if (imported) {
        funcall.lookup_namespace = imported_ns;
        funcall.imported_name = std::move(imported_name);
    }
    else if (!lookup.law_name.empty()) {
        funcall.lookup_namespace = lookup.law_namespace;
        funcall.imported_name = lookup.law_name;
    }
    else {
        funcall.lookup_namespace = requested_namespace ? requested_namespace : payload.context.current_namespace;

        // inside a proof, a name that spells a law is that law applied
        const AST::FunctionDeclNode *enclosing = payload.context.current_function_ptr;

        if (enclosing != nullptr && enclosing->is_proof()) {
            const std::string law_name = AST::law_function_name(funcname_token.value());
            const bool names_a_law = requested_namespace != nullptr
                ? payload.collector.functions.declares(law_name, *requested_namespace)
                : !payload.collector.functions.overloads(law_name, *funcall.lookup_namespace, payload.reach()).empty();

            if (names_a_law) {
                funcall.imported_name = law_name;
            }

            // a conformer's proof reaches the laws its interfaces state, itself included
            if (enclosing->law_owner != nullptr && requested_namespace == nullptr) {
                if (const AST::FunctionDeclNode *inherited =
                        AST::find_inherited_law(*enclosing->law_owner, funcname_token.value())) {
                    funcall.lookup_namespace = inherited->ast_namespace;
                    funcall.imported_name = law_name;
                }
            }
        }
    }

    switch (resolve_funccall(payload, funcall)) {
    case AST::CallResolver::Result::t_unknown_name:
        // a shorthand has no owner yet, so there was nothing to search and nothing to be unknown.
        // the call is kept, pending, for the destination to name an owner for - and if none ever
        // does, the monomorphizer's finalizing sweep is what says so, having run out of rounds
        if (lookup.shorthand_dot.has_value()) {
            return &funcall;
        }

        // a type-parameter owner is a not-yet: `T::from(...)` and `T(...)` sit in a template body
        // whose clones carry the concrete type. reporting here is one round too early, the same
        // standing an undetermined receiver already has. `is_unknown()` is the "this is not that
        // kind of call" test - unknown is undetermined, and would swallow every ordinary miss
        if ((!lookup.static_owner.is_unknown() && AST::is_undetermined_type(lookup.static_owner))
            || (!constructed.is_unknown()
                && AST::is_undetermined_type(constructed))) {
            return &funcall;
        }

        // the declaration pass is still collecting signatures. a property default, a parameter
        // default and a constant initializer are parsed *during* that pass, so a `Zin()` whose
        // constructor is registered by a later file - or later in this one - is a not-yet rather
        // than a miss. operator calls in the same position already keep the node for this reason.
        // the fixpoint's finalizing sweep reports whatever is still unknown after every file's
        // constructors exist
        if (payload.pass == Pass::t_declarations) {
            return &funcall;
        }

        // the type is named and its static overload set has nothing by that name. a different
        // sentence from UnknownFunction's, because the search was not a search of any namespace -
        // and reported here rather than left to the fixpoint, the owner already being concrete
        if (lookup.static_owner.has_complex_type()
            || (lookup.static_owner.is_primitive() && !lookup.static_owner.is_void())) {
            payload.collector.collect_issue<AST::Issue::UnknownStaticFunction>(
                payload.context.code_ref(funcname_token),
                funcname_token.value(),
                lookup.static_owner.get_type_desciption()
            );
            return nullptr;
        }

        if (!constructed.is_unknown()) {
            payload.collector.collect_issue<AST::Issue::CannotConstructType>(
                payload.context.code_ref(funcname_token),
                constructed.get_type_desciption()
            );
            return nullptr;
        }

        if (AST::report_unreachable_function(
            payload.collector,
            payload.context.code_ref(funcname_token),
            funcall,
            payload.reach()
        )) {
            return nullptr;
        }

        // a name with no declarations anywhere is a different error from a name whose declarations
        // do not answer this call, and only the first one is UnknownFunction
        payload.collector.collect_issue<AST::Issue::UnknownFunction>(payload.context.code_ref(funcname_token), funcname_token.value());
        return nullptr;

    case AST::CallResolver::Result::t_failed:
        return nullptr;

    // settled or pending - either way this is the call, and a pending one is finished by the fixpoint
    default:
        return &funcall;
    }
}

AST::FunctionCallExprNode *Parser::build_operator_call(
    Parser::Payload &payload,
    const AST::Operator &op,
    AST::OpFixity fixity,
    const TokenReference &at,
    std::vector<AST::ExprNode *> operands
)
{
    for (const auto *operand : operands) {
        if (operand == nullptr) {
            return nullptr;
        }
    }

    // the node itself is AST::build_operator_call_node's, shared with AST::OperatorRewriter - the
    // decorated name, the virtual token and the root namespace are one operator use site's shape,
    // whichever moment builds it
    auto &call = AST::build_operator_call_node(
        payload.context.module,
        payload.collector,
        op.spelling,
        fixity,
        at,
        std::move(operands)
    );

    // driven, but not judged. an unresolved operator call is a legitimate intermediate state for the
    // reason the header gives, and the fixpoint's finalizing sweep reports whatever is still
    // unresolved when it runs out of rounds
    resolve_funccall(payload, call);

    return &call;
}

AST::FunctionCallExprNode *Parser::build_named_call(
    Parser::Payload &payload,
    const AST::Namespace &ns,
    const std::string &name,
    const TokenReference &at,
    std::vector<AST::ExprNode *> args
)
{
    for (const auto *arg : args) {
        if (arg == nullptr) {
            return nullptr;
        }
    }

    auto &call = payload.context.emplace_node<AST::FunctionCallExprNode>(
        payload.context.make_virtual_token(name, Token::Type::t_identifier, at),
        std::move(args)
    );
    call.lookup_namespace = &ns;

    resolve_funccall(payload, call);

    return &call;
}

AST::FunctionCallExprNode *Parser::try_parse_filed_law_call(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;
    const AST::FunctionDeclNode *enclosing = payload.context.current_function_ptr;

    if (enclosing == nullptr || !enclosing->is_proof()) {
        return nullptr;
    }

    const size_t length = law_name_length(cursor, 0);

    if (length < 3 || !cursor.peek_is_type(length, Token::Type::t_open_paren)) {
        return nullptr;
    }

    std::vector<std::string> segments;

    for (size_t offset = 0; offset < length; offset += 2) {
        segments.push_back(cursor.peek(offset).value());
    }

    const auto joined = [&](size_t from) {
        std::string out;

        for (size_t k = from; k < segments.size(); k++) {
            out += (k == from ? "" : "::") + segments[k];
        }

        return out;
    };

    const std::string spelled = joined(0);

    CallLookup lookup;
    lookup.law_name = AST::law_function_name(spelled);
    lookup.law_namespace = payload.context.current_namespace;

    // a law of this namespace or one around it first, then one the proof's type inherits, then one of a
    // namespace its leading segments name, as `str::lpad::widens` is `lpad::widens` in `str`
    if (payload.collector.functions.overloads(lookup.law_name, *lookup.law_namespace, payload.reach()).empty()) {
        const AST::FunctionDeclNode *inherited = enclosing->law_owner != nullptr
            ? AST::find_inherited_law(*enclosing->law_owner, spelled)
            : nullptr;

        if (inherited != nullptr) {
            lookup.law_namespace = inherited->ast_namespace;
        }
        else {
            const AST::Namespace *found = nullptr;

            // the namespace written before the target, outward from the proof's as a qualified name is
            for (size_t split = 1; found == nullptr && split + 1 < segments.size(); split++) {
                const std::string name = AST::law_function_name(joined(split));

                for (const AST::Namespace *from = payload.context.current_namespace; found == nullptr && from != nullptr;
                     from = from->parent()) {
                    const AST::Namespace *ns = from;

                    for (size_t k = 0; ns != nullptr && k < split; k++) {
                        ns = payload.collector.namespaces.get(*ns, segments[k]);
                    }

                    if (ns != nullptr && !payload.collector.functions.declared_overloads(name, *ns, payload.reach()).empty()) {
                        found = ns;
                        lookup.law_name = name;
                    }
                }
            }

            // a law an interface states, applied by the interface's name: `contract::comparable::transitive`
            for (const AST::Namespace *from = payload.context.current_namespace;
                 found == nullptr && segments.size() >= 2 && from != nullptr; from = from->parent()) {
                const AST::Namespace *ns = from;

                for (size_t k = 0; ns != nullptr && k + 1 < segments.size(); k++) {
                    ns = payload.collector.namespaces.get(*ns, segments[k]);
                }

                const std::string name = AST::law_function_name(segments.back());

                if (ns == nullptr) {
                    continue;
                }

                for (const AST::FunctionDeclNode *stated : payload.collector.functions.declared_overloads(name, *ns, payload.reach())) {
                    if (stated->law_owner != nullptr && stated->law_owner->is_interface_kind()) {
                        found = ns;
                        lookup.law_name = name;
                    }
                }
            }

            if (found == nullptr) {
                return nullptr;
            }

            lookup.law_namespace = found;
        }
    }

    // parse_funccall reads the last segment and its arguments
    cursor.skip(length - 1);

    return parse_funccall(payload, nullptr, nullptr, lookup);
}

AST::FunctionCallExprNode *Parser::parse_member_call(
    Parser::Payload &payload,
    AST::ExprNode *receiver,
    const TokenReference &member_token,
    bool &is_call
)
{
    auto &cursor = payload.cursor;

    is_call = false;

    // explicit type arguments are speculative here. a member is a legitimate comparison operand, so
    // `$a->count < 3` reaches this with the cursor on a `<` that is not a type argument list at all -
    // the only thing that settles it is whether a `(` follows the close
    std::vector<AST::TypeNode *> explicit_type_args;
    if (cursor.is_type(Token::Type::t_open_angle)) {
        const auto before_type_args = cursor.snapshot();

        // the list has to be followed immediately by the call itself. anything else and this was a
        // comparison, so the tokens go back exactly as they were - including the '>>' split state,
        // which is why this restores a cursor snapshot rather than counting tokens back
        if (!parse_explicit_type_args(payload, member_token, explicit_type_args, true)
            || !cursor.is_type(Token::Type::t_open_paren)) {
            cursor.restore(before_type_args);
            return nullptr;
        }
    }

    // the caller only enters on a `(` or a `<`, and the `<` branch above either returned or left the
    // cursor on the `(` it required
    assert(cursor.is_type(Token::Type::t_open_paren));

    // committed: from here on this is a call, and a failure is reported rather than reinterpreted
    is_call = true;

    cursor.skip(); // the '('

    // the receiver, as an address. taken here rather than left to the borrow coercion in
    // resolve_funccall because that rule reads a *value* against a borrow parameter - a `ptr<Foo>`
    // receiver would rank as no fit at all, and `$p->m()` would fail where `$p->x` works. `->`
    // reaches through every pointer level, so AST::address_member_receiver spells the derefs -
    // and the type that walk lands on is the receiver's target type, which is what the member
    // lookup below wants
    AST::ExprNode *addr = AST::address_member_receiver(payload.context.module.nodes, receiver);
    AST::ExprNode *self_arg = static_cast<AST::AddrOfExprNode *>(addr)->operand;
    AST::ValueType receiver_type = AST::target_type_of(receiver->result_type());

    // a receiver needs storage. OwnershipPass binds a temporary for a call result
    // (`$o->get()->size()`). skip a ConstRef: ConstantExpander has not cloned it yet
    if (self_arg->get_node_type() != AST::NodeType::n_expr_const_ref
        && AST::storage_of(*self_arg) == AST::StorageClass::t_addressless) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(member_token),
            fmt::format(
                "'{}' needs a receiver with storage to be called on - a method takes the address of "
                "the value it is called on, and this expression has none to take",
                member_token.value()
            )
        );
        cursor.try_skip_to_next_statement();
        return nullptr;
    }

    std::vector<AST::ExprNode *> args;
    args.push_back(addr);

    std::vector<AST::CallArgumentName> names;
    if (!parse_call_arguments(payload, member_token, args, &names)) {
        cursor.try_skip_to_next_statement();
        return nullptr;
    }

    auto &funcall = payload.context.emplace_node<AST::FunctionCallExprNode>(member_token, args);
    funcall.argument_names = std::move(names);
    funcall.explicit_type_args = explicit_type_args;

    // **an undetermined receiver is "ask again later", not an error.** the type may be a parameter
    // nothing has substituted, an unsettled call's void, or - the case that made this matter - an
    // element access whose contract AST::OperatorRewriter attaches inside the fixpoint, so
    // `$views[0]->count()` has no receiver type at all while the parser is looking at it
    //
    // the same standing a pending free call already has, and the same reason: `resolve_funccall`'s
    // header says a null `decl` between here and codegen is legitimate, and the fixpoint's
    // finalizing sweep reports whatever never resolved. reporting at parse time is one round too
    // early for every receiver whose type a later round answers
    const bool receiver_is_undetermined = AST::is_undetermined_type(receiver_type);

    // the receiver's type says where to look - the type the deref walk above landed on, which is
    // AST::target_type_of by construction: `->` follows every pointer level, the same rule
    // MemberAccessNode resolves its base with
    if (!receiver_type.has_complex_type() && !receiver_is_undetermined) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(member_token),
            fmt::format(
                "'{}' has no members to call - only a struct or a class has member functions",
                receiver_type.get_type_desciption()
            )
        );
        return nullptr;
    }

    // no lookup_namespace is stamped: a member call's candidates come from its receiver, which is
    // argument 0 of the node itself, so the resolver can re-derive them in a later round from what
    // the tree already holds
    switch (resolve_funccall(payload, funcall)) {
    case AST::CallResolver::Result::t_unknown_name:
        // retryable when the receiver is not typed yet - CallResolver::settle says so itself, and
        // keeping the node is what lets the fixpoint try again
        if (receiver_is_undetermined) {
            return &funcall;
        }

        // a type that declares no such member at all is a different error from one whose overloads do
        // not answer this call, exactly as UnknownFunction is for a free call
        AST::report_unknown_member(
            payload.collector,
            payload.context.code_ref(member_token),
            member_token.value(),
            receiver_type.get_type_desciption(),
            AST::place_root_of(self_arg)
        );
        return nullptr;

    case AST::CallResolver::Result::t_failed:
        return nullptr;

    default:
        return &funcall;
    }
}

static AST::CallResolver::Result resolve_funccall(Parser::Payload &payload, AST::FunctionCallExprNode &funcall)
{
    // resolution is attempted *here* because the call's type is needed here - `$x = f(1);` takes the
    // variable's type from it, so there is no later pass to leave it to. it is only *finished* here
    // when the arguments' types are already known; when they are not, the monomorphizer's fixpoint
    // finishes it, and that is the same fixpoint that answers what they are
    //
    // so a pending call is kept rather than discarded, and the callers return the node. a null `decl`
    // between here and codegen is a legitimate intermediate state: result_type() answers unknown, which
    // is_undetermined_type reads as "no information", and TypeChecker, PointerAdjuster and
    // OwnershipPass all already guard the pointer. nothing reaches codegen unsettled, because the
    // finalizing sweep at the end of the fixpoint reports whatever never resolved
    AST::CallResolver resolver(payload.collector);
    if (funcall.enclosing_function == nullptr) {
        funcall.enclosing_function = payload.context.current_function_ptr;
    }

    // the deferrable diagnostic belongs to the fixpoint, which reports it once when it is out of
    // rounds. reporting it here would reject a program that is perfectly well typed
    return resolver.settle(
        funcall,
        payload.context.module.nodes,
        payload.context.code_ref(funcall.token_function_name),
        false,
        payload.reach()
    );
}
