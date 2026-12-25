#include "Parser/ExprParser.h"
#include "Parser/MatchParser.h"
#include "Parser/TypeParser.h"

#include "AST/ConstRefExprNode.h"
#include "AST/GenericValueExprNode.h"
#include "AST/ASTImport.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTSymbol.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTOps.h"
#include "AST/ASTNullability.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTCFunction.h"
#include "AST/ASTConstantExpander.h"
#include "AST/ExprNode.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTSourceToken.h"
#include "AST/VarRefNode.h"
#include "AST/VarNode.h"
#include "AST/OperatorNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/ASTStringLiteral.h"
#include "AST/StringInterpolationNode.h"
#include "AST/TypeCastNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ASTMemberLookup.h"
#include "AST/NullNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/ASTConstness.h"
#include "AST/ASTTypeParam.h"
#include "AST/ASTVisibility.h"
#include "AST/ASTIssue.h"

#include "External/infint.h"

#include "Parser/CaptureParser.h"
#include "Parser/CollectionLiteralParser.h"
#include "Parser/ForeachParser.h"
#include "Parser/FuncCallParser.h"
#include "Parser/FuncDeclParser.h"
#include "Parser/NamespaceParser.h"
#include "Parser/TypeParser.h"
#include "AST/TypeNode.h"
#include "AST/ConstExprNode.h"

#include <fmt/core.h>
#include <stack>

bool Parser::starts_const_expr(const Parser::Cursor &cursor)
{
    return cursor.is_type_sequence(0, { Token::Type::t_const, Token::Type::t_open_paren });
}

// **report what AST::type_literal_at decided**, and hand back whatever the literal became.
//
// the rule itself is AST::ASTLiteralTyping's. a helper living here would leave the five
// positions that are not this parser to grow their own answer or none at all. what stays
// behind is the half that has a CodeRef, the same split AST::ArrayLiteralLookup and
// AST::interface_erasure_refusal both make
//
// this is the rule. apply_literal_typing_if_wanted is the operand-hint gate
// (AST::can_type_a_literal); parse_expr_ref calls this directly so a bool destination
// still types 0/1 and refuses everything else
AST::NodeReference Parser::apply_literal_typing(
    Parser::Payload &payload,
    AST::ExprNode *literal,
    const AST::ValueType &destination
)
{
    const AST::LiteralTyping typing =
        AST::type_literal_at(literal, destination, payload.context.module.nodes);

    const AST::CodeRef at = payload.context.code_ref(AST::literal_token_of(literal));

    AST::report_literal_warning(payload.collector, at, typing);

    if (typing.result == AST::LiteralTyping::Result::t_refused) {
        AST::report_literal_refusal(payload.collector, at, typing);

        return AST::make_void_ref();
    }

    // the node type is on the node - the literal may have become a *different* kind of literal,
    // and the shape of what came back is exactly what it decided
    return AST::NodeReference(typing.node->get_node_type(), typing.node);
}

// the same, for a destination that may be anything at all - the shape every literal parse arm wants
AST::NodeReference apply_literal_typing_if_wanted(
    Parser::Payload &payload,
    AST::ExprNode *literal,
    AST::TypeNode *expected_type
)
{
    if (expected_type == nullptr || !AST::can_type_a_literal(expected_type->type)) {
        return AST::NodeReference(literal->get_node_type(), literal);
    }

    return Parser::apply_literal_typing(payload, literal, expected_type->type);
}

// an interpolated string literal, cursor on its `t_string_interp_begin`. answers null having reported
// when the token run does not close, which cannot happen for a run this lexer produced but can for one
// a conditional filter cut in half.
//
// the shape it reads is exactly what LexerFunction::StringLiteral emits:
//
//     begin("a")  <hole tokens>  [spec(">4")]  middle("b")  <hole tokens>  end("c")
//
// so the loop is "chunk, then a hole, then the chunk that closed it", and the `end` chunk is the one
// that stops it. that keeps `chunks.size() == holes.size() + 1` true by construction rather than by
// a check afterwards
AST::StringInterpolationExprNode *parse_string_interpolation(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    const auto begin_token = cursor.current();
    auto &node = payload.context.emplace_node<AST::StringInterpolationExprNode>(begin_token);

    // the type the literal *is*, stamped for LiteralStringExprNode's reason. with no stdlib there is
    // nothing to stamp and AST::InterpolationLowering is what says so, in a sentence about the
    // standard library rather than about this token
    if (payload.collector.core_types.has(AST::CoreTypeKind::t_string)) {
        node.core_string_type = payload.collector.core_types.string_type();
    }

    // decoded through AST::decode_string_chunk rather than decode_string_literal: the lexer already
    // cut the quotes off, and there is no second escape vocabulary
    auto take_chunk = [&payload, &node](const TokenReference &token) {
        std::string bytes;

        if (auto error = AST::decode_string_chunk(token.value(), bytes)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(token),
                error->message
            );
        }

        if (auto snippet = AST::interpolation_lookalike(token.value())) {
            payload.collector.collect_issue<AST::Issue::InterpolationWithoutDollar>(
                payload.context.code_ref(token),
                *snippet
            );
        }

        node.chunks.push_back(std::move(bytes));
    };

    take_chunk(begin_token);
    cursor.skip();

    while (true) {
        AST::StringInterpolationExprNode::Hole hole { nullptr, std::nullopt, cursor.current() };

        hole.expr = Parser::parse_expr(payload, nullptr);

        if (hole.expr == nullptr) {
            return nullptr;
        }

        if (cursor.is_type(Token::Type::t_string_interp_spec)) {
            hole.spec = cursor.current().value();
            cursor.skip();
        }

        node.holes.push_back(hole);

        if (cursor.is_type(Token::Type::t_string_interp_middle)) {
            take_chunk(cursor.current());
            cursor.skip();
            continue;
        }

        if (cursor.is_type(Token::Type::t_string_interp_end)) {
            take_chunk(cursor.current());
            cursor.skip();
            break;
        }

        payload.collect_unexpected_token(Token::Type::t_string_interp_end);
        return nullptr;
    }

    return &node;
}

/**
 * FLOAT LITERAL
 * ----------------------------------------------------------------------------
 *
 * Parse a float literal and return a node reference to it.
 */
const AST::NodeReference parse_literal_float(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto &cursor = payload.cursor;

    auto current_token = cursor.current();
    auto &node = payload.context.emplace_node<AST::LiteralFloatExprNode>(current_token);
    cursor.skip();

    return apply_literal_typing_if_wanted(payload, &node, expected_type);
}

// the decimal rendering of a `0x` or `0b` spelling, and the width its digit count defaults to.
// **one function for the two**, because the only thing that differs is the base and the prefix - and
// they had drifted already: the hex arm ignored its destination entirely, so `int32 $x = 0xFF;` was a
// uint8 node and `uint8 $y = 0x1FF;` silently stored 255
AST::LiteralIntExprNode *make_radix_literal(
    Parser::Payload &payload,
    const TokenReference &token,
    int base,
    size_t digits_per_byte
)
{
    const std::string spelling = token.value();
    const size_t digits = spelling.length() - 2;  // the `0x` / `0b` prefix

    if (digits == 0) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(token),
            fmt::format("The literal '{}' needs a digit after the prefix.", spelling)
        );
        return nullptr;
    }

    // the width the *spelling* asks for, which is a default and not a choice: a destination still
    // decides, and only where there is none does this stand
    AST::ValueTypePrimitive width = AST::ValueTypePrimitive::t_uint64;

    if (digits <= digits_per_byte) {
        width = AST::ValueTypePrimitive::t_uint8;
    } else if (digits <= digits_per_byte * 2) {
        width = AST::ValueTypePrimitive::t_uint16;
    } else if (digits <= digits_per_byte * 4) {
        width = AST::ValueTypePrimitive::t_uint32;
    }

    auto &node = payload.context.emplace_node<AST::LiteralIntExprNode>(
        token,
        AST::LiteralIntExprNode::DefaultWidth { width }
    );

    // everything downstream reads a literal's value as decimal, so the radix spelling is carried in
    // the override the way an autocast's rewritten value is
    try {
        node.override_literal_value.emplace(
            std::to_string(std::stoull(spelling.substr(2), nullptr, base))
        );
    }
    catch (const std::exception &) {
        payload.collector.collect_issue<AST::Issue::IntegerOverflow>(
            payload.context.code_ref(token),
            fmt::format(
                "The literal '{}' does not fit any integer type - the largest is 'uint64'.",
                spelling
            )
        );

        return nullptr;
    }

    return &node;
}

AST::LiteralIntExprNode *Parser::make_integer_literal(Parser::Payload &payload, const TokenReference &token)
{
    if (token.type() == Token::Type::t_hex_literal) {
        return make_radix_literal(payload, token, 16, 2);
    }

    if (token.type() == Token::Type::t_binary_literal) {
        return make_radix_literal(payload, token, 2, 8);
    }

    // which width a bare integer defaults to is AST::LiteralIntExprNode's own question now - it used
    // to be decided here and *stamped* as though a destination had chosen it, which is precisely what
    // left every later rule unable to tell a default apart from an answer.
    //
    // a spelling no integer type holds is refused here rather than minted, because there is no width to
    // mint it at and codegen would read it with a `stoull` that throws
    if (!AST::LiteralIntExprNode::decimal_width(token.value()).has_value()) {
        const bool negative = !token.value().empty() && token.value().front() == '-';

        payload.collector.collect_issue<AST::Issue::IntegerOverflow>(
            payload.context.code_ref(token),
            negative
                ? fmt::format(
                    "The literal '{}' does not fit any integer type - the smallest is 'int64', whose minimum "
                    "is '{}'.",
                    token.value(),
                    AST::get_integer_size(AST::ValueTypePrimitive::t_int64).get_max_negative_value()
                )
                : fmt::format(
                    "The literal '{}' does not fit any integer type - the largest is 'uint64'.",
                    token.value()
                )
        );

        return nullptr;
    }

    return &payload.context.emplace_node<AST::LiteralIntExprNode>(token);
}

/**
 * INTEGER LITERAL
 * ----------------------------------------------------------------------------
 *
 * Parse a integer literal and return a node reference to it.
 */
const AST::NodeReference parse_literal_integer(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto &cursor = payload.cursor;

    AST::LiteralIntExprNode *node = Parser::make_integer_literal(payload, cursor.current());
    cursor.skip();

    if (node == nullptr) {
        return AST::make_void_ref();
    }

    return apply_literal_typing_if_wanted(payload, node, expected_type);
}

/**
 * BOOLEAN LITERAL
 * ----------------------------------------------------------------------------
 *
 * Parse a boolean literal and return a node reference to it.
 */
const AST::NodeReference parse_literal_boolean(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto &cursor = payload.cursor;
    auto current_token = cursor.current();

    if (current_token.type() != Token::Type::t_bool_literal) {
        payload.collect_unexpected_token(Token::Type::t_bool_literal);
        return AST::make_void_ref();
    }

    auto &node = payload.context.emplace_node<AST::LiteralBoolExprNode>(current_token);
    cursor.skip();

    return apply_literal_typing_if_wanted(payload, &node, expected_type);
}

/**
 * BINARY EXPRESSION
 * ----------------------------------------------------------------------------
 *
 * Parse a binary expression, handles special cases like implicit casting
 * and returns a node reference to the resulting expression node.
 */
const AST::NodeReference parse_binary_expr(Parser::Payload &payload, AST::OperatorNode *op_node, AST::NodeReference lhs, AST::NodeReference rhs);

// the ordinary operator `op` standing where a law operator was written, so a diagnostic still points there
static AST::OperatorNode &stand_in_operator(Parser::Payload &payload, const AST::OperatorNode &written, Token::Type op)
{
    const TokenReference token = payload.context.make_virtual_token(
        token_lit_symbol_string(op),
        op,
        written.token_literal
    );

    return payload.context.emplace_node<AST::OperatorNode>(token, payload.collector.operators.get_operator(token));
}

static AST::NodeReference ref_to(AST::ExprNode &expr)
{
    return AST::NodeReference(expr.get_node_type(), &expr);
}

// `!operand`, minted at the law operator that implies it
static AST::ExprNode &negation_of(Parser::Payload &payload, const AST::OperatorNode &written, AST::ExprNode *operand)
{
    const TokenReference token = payload.context.make_virtual_token(
        token_lit_symbol_string(Token::Type::t_exclamation),
        Token::Type::t_exclamation,
        written.token_literal
    );

    return payload.context.emplace_node<AST::UnaryExprNode>(token, operand);
}

// `===`, `!==`, `==>` and `<==>`, lowered to the tree a law already reads: `law::same(a, b)`, its
// negation, `!p || q` and `p == q`. so the translator, the kernel statement and a specification
// identity see exactly what the spelled-out form gave them
static const AST::NodeReference lower_law_operator(
    Parser::Payload &payload,
    AST::OperatorNode &written,
    AST::ExprNode *lhs,
    AST::ExprNode *rhs
)
{
    const Token::Type type = written.op->type;
    const AST::FunctionDeclNode *enclosing = payload.context.current_function_ptr;

    if (enclosing == nullptr || !enclosing->is_law_or_proof()) {
        const char *instead = type == Token::Type::t_implies
            ? "write '!p || q' here"
            : type == Token::Type::t_iff ? "compare the two with '==' here" : "compare them with '==' here";

        payload.collector.collect_issue<AST::Issue::LawSameOutsideALaw>(
            payload.context.code_ref(written.token_literal),
            fmt::format(
                "'{}' belongs to a law's claim, and only a law or a proof can state one - {}.",
                written.op->spelling,
                instead
            )
        );
        return AST::make_void_ref();
    }

    if (type == Token::Type::t_implies) {
        AST::ExprNode &premise = negation_of(payload, written, lhs);

        return parse_binary_expr(
            payload,
            &stand_in_operator(payload, written, Token::Type::t_logical_or),
            ref_to(premise),
            ref_to(*rhs)
        );
    }

    if (type == Token::Type::t_iff) {
        return parse_binary_expr(
            payload,
            &stand_in_operator(payload, written, Token::Type::t_logical_eq),
            ref_to(*lhs),
            ref_to(*rhs)
        );
    }

    const AST::Namespace *law_namespace = payload.collector.namespaces.get("law");

    if (law_namespace == nullptr) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(written.token_literal),
            fmt::format(
                "'{}' compares two values through 'law::same', which the standard library declares.",
                written.op->spelling
            )
        );
        return AST::make_void_ref();
    }

    AST::FunctionCallExprNode *same = Parser::build_named_call(
        payload,
        *law_namespace,
        "same",
        written.token_literal,
        { lhs, rhs }
    );

    if (same == nullptr) {
        return AST::make_void_ref();
    }

    if (type == Token::Type::t_not_identical) {
        return ref_to(negation_of(payload, written, same));
    }

    return AST::make_ref(*same);
}

const AST::NodeReference parse_binary_expr(Parser::Payload &payload, AST::OperatorNode *op_node, AST::NodeReference lhs, AST::NodeReference rhs)
{
    // they have to be expr nodes
    auto lhs_expr = lhs.unsafe_ptr<AST::ExprNode>();
    auto rhs_expr = rhs.unsafe_ptr<AST::ExprNode>();

    if (lhs_expr == nullptr || rhs_expr == nullptr) {
        return AST::make_void_ref();
    }

    // read once, and read here: both the declared-operator gate below and every built-in arm under it
    // want them, and result_type() walks the operand's subtree - a member access resolves its property
    // by name - so asking twice is asking a question that cannot answer differently
    if (op_node != nullptr && op_node->op != nullptr && op_node->op->is_law_operator()) {
        return lower_law_operator(payload, *op_node, lhs_expr, rhs_expr);
    }

    auto lhs_type = lhs_expr->result_type();
    auto rhs_type = rhs_expr->result_type();

    // **`??` is not a binary operator**, though it is spelled and parsed as one. it short-circuits, so it
    // cannot be a function of two already-evaluated operands the way every other infix symbol here is -
    // the right side must not run when the left is there. it gets its own node and its own lowering
    //
    // ahead of the declared-operator gate below because `??` is not declarable: it is spelled by the
    // language, and letting an overload set claim the symbol would make the short circuit optional
    if (op_node != nullptr && op_node->op != nullptr
        && op_node->op->type == Token::Type::t_qmark_qmark) {

        // the weak upgrade, through the one function all three forms share. after this the left side is an
        // ordinary nullable and everything below knows nothing about weak references
        AST::ExprNode *left = AST::optional_operand_of(
            lhs_expr,
            payload.context.module,
            op_node->token_literal
        );

        // the form tests the value a read of the left yields, same peel `?->` uses
        const std::string refusal = AST::certainly_present_refusal(
            AST::OptionalForm::t_null_coalesce,
            AST::value_result_type(*left)
        );

        if (!refusal.empty()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(op_node->token_literal),
                refusal
            );
            return AST::make_void_ref();
        }

        auto &node = payload.context.emplace_node<AST::NullCoalesceExprNode>(
            left,
            rhs_expr,
            op_node->token_literal
        );

        return AST::make_ref(node);
    }

    // **a declared operator, before the built-in arms below.** an operator is a function, so all this
    // does is hand the operands to the same overload resolution every call goes through - which is
    // why nothing downstream of here has an operator case at all
    //
    // the gate is asked of the *operator table*, filled by the type-name pass, rather than of the
    // overload set, filled by the declaration pass: this function runs during the declaration pass
    // too, for a struct property's `= ...` initializer, and asking a half-filled overload set there
    // would answer differently depending on which file was walked first
    if (op_node != nullptr && op_node->op != nullptr
        && op_node->op->has_fixity(AST::OpFixity::t_infix)
        && !AST::expression_produces_no_value(*lhs_expr)
        && !AST::expression_produces_no_value(*rhs_expr)
        && !AST::binary_has_builtin_meaning(
            op_node->op,
            AST::parse_time_operand(lhs_expr, lhs_type),
            AST::parse_time_operand(rhs_expr, rhs_type)
        )) {

        auto *call = Parser::build_operator_call(
            payload,
            *op_node->op,
            AST::OpFixity::t_infix,
            op_node->token_literal,
            {lhs_expr, rhs_expr}
        );

        if (call == nullptr) {
            return AST::make_void_ref();
        }

        return AST::make_ref(*call);
    }

    // **the numeric reconciliation, and it is AST::reconcile_binary_operands' whole answer** - the same
    // one AST::OperatorRewriter asks for the operands only a later pass gives a type to. a second
    // copy here would have no notion of which side *knows* what it is, so a literal's default
    // would cast the variable beside it down to meet it
    const AST::Operator *reconcile_op = op_node != nullptr ? op_node->op : nullptr;

    const AST::BinaryReconciliation reconciled = AST::reconcile_binary_operands(
        reconcile_op,
        lhs_expr,
        rhs_expr,
        payload.context.module.nodes
    );

    AST::report_binary_reconciliation(
        payload.collector,
        &payload.context.module,
        reconciled
    );

    if (reconciled.result == AST::BinaryReconciliation::Result::t_refused) {
        return AST::make_void_ref();
    }

    auto &node = payload.context.emplace_node<AST::BinaryExprNode>(
        op_node,
        reconciled.lhs,
        reconciled.rhs
    );

    return AST::make_ref(node);
}

AST::ExprNode *Parser::parse_expr(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto ref = parse_expr_ref(payload, expected_type);

    // probably a bad idea, but it should never be not a expr node
    return ref.unsafe_ptr<AST::ExprNode>();
}

// a declared operator matching at the cursor, or {} - the sequence lookup the yard, the prefix
// position and the suffix chain all go through, so "is there an operator here" is asked one way
//
// bounded by the cursor's range, because a module's token collection holds every one of its files
// back to back and a multi-token symbol at the end of one would otherwise match into the next
AST::OperatorRegistry::Match operator_match_at(Parser::Payload &payload, Parser::Cursor &cursor)
{
    if (cursor.is_done()) {
        return {};
    }

    return payload.collector.operators.match_at(cursor.current(), cursor.remaining());
}

// the **declared** operator with this fixity at the cursor, or {}. the fixity is part of the question
// because the three positions are different: a suffix-only `mm` must not be tried as an infix
// operator, and a bare identifier must not become an operator just because some symbol somewhere is
// spelled that way
//
// answers with the match rather than a bool because a caller that goes on to consume the symbol needs
// its token_count, and asking twice means matching twice - a sequence scan per declared symbol, at a
// position the parser is already standing on
AST::OperatorRegistry::Match declared_operator_at(
    Parser::Payload &payload,
    Parser::Cursor &cursor,
    AST::OpFixity fixity
)
{
    const auto match = operator_match_at(payload, cursor);

    // has_fixity implies is_declared - the fixities *are* the declarations, so asking both reads as
    // two facts where there is one
    if (!match.has() || !match.op->has_fixity(fixity)) {
        return {};
    }

    return match;
}

// the same question where only the answer's existence is wanted, asked of **either expression
// position in one match**: is_expr_token wants a symbol that could *begin* an expression or *continue*
// one, and those are two fixities over the one symbol - so asking per fixity at an unmoved cursor runs
// the sequence scan twice for a single answer, at the token that ends every expression in the program
bool starts_declared_operator_in_expression(Parser::Payload &payload, Parser::Cursor &cursor)
{
    const auto match = operator_match_at(payload, cursor);

    return match.has()
        && (match.op->has_fixity(AST::OpFixity::t_prefix) || match.op->has_fixity(AST::OpFixity::t_infix));
}

bool Parser::starts_shorthand_call(Parser::Cursor &cursor)
{
    // **a `.` glued to an identifier, and that is the whole test** - the argument list is no longer
    // part of it, because `.cannot_connect` is a case of an enum the destination names and has no
    // arguments to write.
    //
    // the declared `..` is what the old shape guard was protecting, and it is still untouched: a range
    // is two adjacent `t_dot` tokens, so the token after the first is a `.` and never an identifier.
    // nor can a range reach here at all - it is infix, so it is read where an *operator* is expected
    // and this runs where an operand is
    return cursor.is_type(Token::Type::t_dot)
        && cursor.peek_is_type(1, Token::Type::t_identifier);
}

bool Parser::shorthand_call_has_arguments(Parser::Cursor &cursor)
{
    return cursor.peek_is_type(2, Token::Type::t_open_paren)
        || cursor.peek_is_type(2, Token::Type::t_open_angle);
}

bool is_expr_token(Parser::Payload &payload, Parser::Cursor &cursor)
{
    if (cursor.is_done()) {
        return false;
    }

    return cursor.is_type(Token::Type::t_floating_literal) ||
           cursor.is_type(Token::Type::t_integer_literal) ||
           cursor.is_type(Token::Type::t_hex_literal) ||
           cursor.is_type(Token::Type::t_binary_literal) ||
           cursor.is_type(Token::Type::t_bool_literal) ||
           cursor.is_type(Token::Type::t_varname) ||
           cursor.is_type(Token::Type::t_open_paren) ||
           cursor.is_type(Token::Type::t_close_paren) ||
           cursor.is_type(Token::Type::t_identifier) ||
           cursor.is_type(Token::Type::t_namespace_sep) ||
           cursor.is_type(Token::Type::t_string_literal) ||
           // **only the opening chunk.** the middle, end and spec tokens are what *close* a hole, and
           // an expression must stop dead at one - a hole holding `$a` has to end there rather than
           // reading the chunk after it as a second operand
           cursor.is_type(Token::Type::t_string_interp_begin) ||
           cursor.is_type(Token::Type::t_ref) ||
           cursor.is_type(Token::Type::t_ptr_of) ||
           cursor.is_type(Token::Type::t_null) ||
           // `ptr<T>(...)` is a cast, so a type keyword can begin an expression
           cursor.is_type(Token::Type::t_ptr) ||
           // and `weak($obj)` / `strong($w)` for the same reason. without these the shunting-yard loop
           // never enters, the expression comes back empty, and parse_expr_ref's sanity assert fires -
           // which is the trap `mv` and the closure literal below already document
           cursor.is_type(Token::Type::t_weak) ||
           cursor.is_type(Token::Type::t_strong) ||
           // `const(E)` - a value the compiler is required to work out. named for the reason the closure
           // literal below is: this and the production that reads one must agree on what admits it
           Parser::starts_const_expr(cursor) ||
           // `mv E` is a prefix operator, so it begins one too. without this the shunting-yard loop
           // never enters and the expression comes back empty
           cursor.is_type(Token::Type::t_mv) ||
           // a closure literal, `function(...) { ... }`. the same trap as `mv` above: without this the
           // loop does not enter and the expression comes back empty. guarded on the `(` so the
           // callable *type* `function<...>` - which is not an expression - cannot get in here
           Parser::starts_closure_literal(cursor) ||
           // `.ok(5)` - the shorthand static call, whose owner its destination names. exactly the trap
           // `mv` and the closure literal above document: without this the loop never enters, expr_parts
           // comes back empty and parse_expr_ref's sanity assert takes the compiler down with no
           // location at all. guarded on the whole shape by the predicate, so `..` - two t_dot, matched
           // as a declared infix symbol by the last arm - is untouched
           Parser::starts_shorthand_call(cursor) ||
           // `match ($u) { ... }` - an expression that produces the value one of its arms chose. the
           // same trap `mv`, the closure literal and the shorthand above document: without this the
           // shunting-yard loop never enters, expr_parts comes back empty and parse_expr_ref's sanity
           // assert takes the compiler down with no location at all
           Parser::starts_match(cursor) ||
           // `$a instanceof Foo` continues an expression that already began, so the loop must not
           // stop at the keyword - parse_postfix_chain is what actually consumes it
           cursor.is_type(Token::Type::t_instanceof) ||
           cursor.is_type(Token::Type::t_open_bracket) ||
           // if the token has a operator precendence, it is a valid expression token
           AST::Operator::get_precedence_for_token(cursor.current().type()).sequence > 0 ||
           // a prefix-only symbol, which the test above cannot answer for: it carries no precedence tier,
           // there being nothing to order it against. without this the loop below never enters for
           // `if (!$b)`, expr_parts holds nothing but the `(` and parse_expr_ref's single-part reporter
           // fires on an operator with no operand
           AST::Operator::is_prefix_only_token(cursor.current().type()) ||
           // a declared operator in **prefix or infix** position, either of which may be spelled out of
           // tokens nothing else in this list admits. a prefix one *begins* an expression - `!!` is two
           // t_exclamation and neither carries a precedence, so without it the loop below never enters
           // for `echo !!'hello';`, `expr_parts` stays empty and the sanity assert at the end of
           // parse_expr_ref takes the compiler down. an infix one *continues* one, the same gap on the
           // other side: `..`, the range operator, would otherwise end the expression at its first
           // token and `0 .. 10` reports an unexpected `.`
           //
           // gated to those two fixities so a bare identifier - which is already admitted above, as the
           // start of a call - does not change meaning just because some suffix operator is spelled
           // that way somewhere in the program. neither arm changes anything for a symbol spelled as a
           // word, and the shunting yard's `expects_operand` still refuses an infix one written in
           // operand position
           //
           // **last**, because it is the only arm that costs a lookup: the precedence test above is a
           // switch on the token type and answers for every built-in operator token, so only a token
           // that is nothing else in this list reaches the symbol trie
           starts_declared_operator_in_expression(payload, cursor);
}

// `( expr )`, the shape every call-like form here is written in - `weak(...)`, `strong(...)`, a pointer
// cast. one helper rather than three copies, so the recovery is the same wherever the parens are: a
// located issue at whichever bracket was missing, and nullptr for the caller to recover from
AST::ExprNode *parse_parenthesized_operand(Parser::Payload &payload, AST::TypeNode *expected_type = nullptr)
{
    auto &cursor = payload.cursor;

    if (!cursor.is_type(Token::Type::t_open_paren)) {
        payload.collect_unexpected_token(Token::Type::t_open_paren);
        return nullptr;
    }
    cursor.skip();

    auto *operand = Parser::parse_expr(payload, expected_type);
    if (operand == nullptr) {
        return nullptr;
    }

    if (!cursor.is_type(Token::Type::t_close_paren)) {
        payload.collect_unexpected_token(Token::Type::t_close_paren);
        return nullptr;
    }
    cursor.skip();

    return operand;
}

AST::ExprNode *Parser::parse_weak_expr(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;
    auto weak_token = cursor.current();

    // the explicit form goes through **Parser::parse_type**, the one owner of the type grammar, rather
    // than re-reading `< type >` here. so `weak<a::b::Foo>` and `weak<Box<int32>>` mean the same in an
    // expression as in a declaration, including the `>>` split, and the class-only rule is enforced once
    std::optional<AST::ValueType> written_target;
    if (cursor.is_type_sequence(0, { Token::Type::t_weak, Token::Type::t_open_angle })) {
        AST::TypeNode *written = Parser::parse_type(payload);
        if (written == nullptr) {
            return nullptr;
        }

        // parse_type already reported anything that is not a weak - a `weak<int32>` collects its issue at
        // the type and answers nullopt there, so reaching here with something else is not possible
        if (!written->type.is_weak()) {
            return nullptr;
        }

        written_target = written->type.weak_target();
    }
    else {
        cursor.skip(); // `weak`
    }

    auto *operand = parse_parenthesized_operand(payload);
    if (operand == nullptr) {
        return nullptr;
    }

    const AST::ValueType operand_type = operand->result_type();

    // a weak reference needs the object's *handle*, which means somewhere to read it from. a temporary
    // would be released the moment the statement ended, so the weak would be dead before it was named -
    // refusing here says that, rather than letting the program discover it at runtime
    if (!AST::is_place_expression(*operand)) {
        payload.collector.collect_issue<AST::Issue::AddressOfTemporary>(
            payload.context.code_ref(weak_token),
            "'weak' needs an expression with storage to reference - a value nothing owns is already "
            "gone by the time a weak reference to it could be read"
        );
        return nullptr;
    }

    // an undetermined operand is "ask again later", the standing rule for a type no round has answered.
    // the node's own result_type() re-asks after substitution, so a `&$t` inside a template needs no
    // decision here either
    if (!operand_type.is_class() && !AST::is_undetermined_type(operand_type)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(weak_token),
            fmt::format(
                "'weak' needs a class, not '{}' - only a class is reference counted, so only a class "
                "has a count to opt out of",
                operand_type.get_type_desciption()
            )
        );
        return nullptr;
    }

    // checked against the operand, never used to change it: the target of a weak reference is whatever
    // the operand already is. so a mismatch is a claim the program got wrong rather than a conversion
    if (written_target.has_value() && operand_type.is_class()
        && !(written_target.value() == operand_type)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(weak_token),
            fmt::format(
                "'weak<{}>' does not match its operand's type '{}' - a weak reference names the class "
                "it was taken of, so the two cannot differ",
                written_target->get_type_desciption(), operand_type.get_type_desciption()
            )
        );
        return nullptr;
    }

    // **the same node a `&` with a weak destination builds.** `weak($obj)` is not a second operation, it is
    // the same one saying so itself instead of reading it off a destination - so ownership, lowering and the
    // dump all follow one path and cannot come apart. it is also the spelling for the case the destination
    // rule cannot serve: an *inferred* `$w = weak($a)` has no declared type to ask
    return &payload.context.emplace_node<AST::AddrOfExprNode>(operand, true);
}

AST::ExprNode *Parser::parse_strong_expr(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;
    auto strong_token = cursor.current();
    cursor.skip(); // `strong`

    auto *operand = parse_parenthesized_operand(payload);
    if (operand == nullptr) {
        return nullptr;
    }

    // no place requirement and no type check here: the operand is read as a *value*, so a weak a call
    // returned upgrades as readily as one in a variable, and the "is it a weak" question belongs to
    // AST::TypeChecker - which asks it after the monomorphizer has settled every type
    return &payload.context.emplace_node<AST::StrongExprNode>(operand, strong_token);
}

namespace
{
    // what the shape scan below found: where the owner's spelling ends, which identifier names the
    // type, and the namespace segments written ahead of it. the last two are what let the owner be
    // *resolved* before any of it is parsed - see try_parse_static_call
    struct StaticCallShape
    {
        size_t split = 0;
        size_t name_offset = 0;
        std::vector<std::string> namespace_parts;
    };

    // **where the owner's spelling ends in `Type::f(`** - the index of the `::` that separates the type
    // from the static's name, or nullopt when these tokens are not a static call at all.
    //
    // scanned rather than parsed because the two readings of one token run - `a::b::f()` as a namespaced
    // free call and `A::B::f()` as a static on a nested type - are told apart by what the *names* denote
    // and not by their shape. so the shape is measured first, cheaply, and only a run that could be either
    // is looked up. the last `::` wins: everything before it is the owner, which is what makes
    // `game::Session::active()` name a type in a namespace rather than a namespace of that name
    std::optional<StaticCallShape> static_call_split(Parser::Cursor &cursor, bool want_property)
    {
        // the cheap early-out: an owner is a type name, so it opens with an identifier and continues
        // with either a `::` or the `<` of a generic application. anything else cannot be one, and this
        // runs at every operand position
        if (!cursor.is_type(Token::Type::t_identifier)
            || !(cursor.peek_is_type(1, Token::Type::t_namespace_sep)
                || cursor.peek_is_type(1, Token::Type::t_open_angle))) {
            return std::nullopt;
        }

        std::optional<StaticCallShape> found;
        const size_t base = cursor.snapshot().index;

        // every identifier walked so far. when a split is recorded, the one at that iteration names the
        // owner and the ones before it are the namespace it is written in - which is what
        // try_parse_static_call resolves before it parses anything
        std::vector<std::string> walked;

        // **walks the qualified name and stops where it ends** - it does not scan for a `::` anywhere
        // ahead. an unbounded search reads the next statement's `::` as this expression's, which turns
        // any `a::b()` in a file that later mentions a type into a mis-split
        size_t offset = 0;

        while (cursor.peek_is_type(offset, Token::Type::t_identifier)) {
            const std::string name = cursor.peek(offset).value();
            const size_t name_offset = base + offset;
            // a generic owner: `result<int32, E>::ok(...)`. the angles are counted rather than matched
            // by a parser, this being a shape measurement - and `>>` closes two, which is the same
            // token the type grammar splits by hand
            if (cursor.peek_is_type(offset + 1, Token::Type::t_open_angle)) {
                size_t depth = 0;
                size_t scan = offset + 1;

                // **bounded by the statement, not by the file.** a `<` that opens no type argument list
                // is the common case here - `MAX < $n` reaches this on exactly the shape an owner does,
                // a compile-time constant being a bare identifier - and an unbounded scan for a closer
                // that is not coming walks every remaining token in the file, once per such comparison.
                // parse_explicit_type_args already had this and was already fixed; a type argument list
                // cannot span a `;`, so that is the honest bound
                for (; cursor.is_valid_offset(scan) && !cursor.peek_is_type(scan, Token::Type::t_semicolon); scan++) {
                    if (cursor.peek_is_type(scan, Token::Type::t_open_angle)) {
                        depth++;
                    }
                    else if (cursor.peek_is_type(scan, Token::Type::t_close_angle)) {
                        depth--;
                        if (depth == 0) break;
                    }
                    else if (cursor.peek_is_type(scan, Token::Type::t_op_shr)) {
                        if (depth <= 2) { depth = 0; break; }
                        depth -= 2;
                    }
                }

                if (depth != 0 || !cursor.is_valid_offset(scan)) {
                    break;
                }

                offset = scan + 1;
            }
            else {
                offset++;
            }

            // not a `::`, so the qualified name ended at the identifier before it - and this was a
            // plain call, a constant or a comparison rather than anything with an owner
            if (!cursor.peek_is_type(offset, Token::Type::t_namespace_sep)) {
                break;
            }

            // **what may follow the `::` is the whole of what tells the two forms apart**: a `$name` is
            // a static property and there is nothing else it could be, while a call's name is an
            // identifier - and then, for everything but an enum's case, a `(` or the `<` of a type
            // argument list. the angle is enough to record the split - whether the list closes is
            // parse_funccall's speculation to run, and it puts the tokens back untouched when it declines
            //
            // **a bare `Type::name` is recorded too, and only try_parse_static_call can say what it is.**
            // `DistanceUnit::meter` is a case, `Point::MAX` is a constant, and `std::math::PI` is a
            // constant in a namespace - all three the same three tokens, told apart by what the *owner*
            // declares and not by what follows. so the shape scan widens and the commit narrows: a name
            // whose owner is not a type never reaches an owner at all, and one whose owner is a type
            // is planted as the case call or the ConstRef
            //
            // the *last* such `::` in the run wins, which is what lets `game::Session::active()` name
            // a type inside a namespace rather than a namespace called Session
            const bool follows = want_property
                ? cursor.peek_is_type(offset + 1, Token::Type::t_varname)
                : cursor.peek_is_type(offset + 1, Token::Type::t_identifier);

            if (follows) {
                found = StaticCallShape { base + offset, name_offset, walked };
            }

            walked.push_back(name);
            offset++; // past the `::`
        }

        return found;
    }
}

bool Parser::starts_static_property(Parser::Cursor &cursor)
{
    return static_call_split(cursor, /*want_property=*/true).has_value();
}

namespace
{
    // **the owner both static forms are written after**, or nothing - with the cursor left just past
    // the `::` on success and exactly as it was found on every failure.
    //
    // one function because `Type::f(...)` and `Type::$x` differ only in what comes *after* the `::`:
    // the owner is the same grammar, resolved the same way, and speculating on it has the same rule -
    // report nothing, since a name that turns out to be a namespace is not a mistake
    AST::TypeNode *parse_static_owner(Parser::Payload &payload, const StaticCallShape &shape)
    {
        auto &cursor = payload.cursor;

        // **the owner is resolved before it is parsed**, and that order is the whole of what keeps this
        // speculation silent. parse_namespace mints what it does not find, so handing parse_type
        // `std::math` out of `std::math::sqrt(16.0)` would build a type node for a spelling that is
        // not a type at all. one symbol lookup instead, without minting
        //
        // one symbol lookup instead, on exactly the name the shape scan says is the owner: outward
        // from the enclosing namespace for a bare name, the way every use site resolves one, and exact
        // within a written namespace path for a qualified one. a path that does not exist answers null
        // rather than being created, which is the second half of staying silent
        {
            const auto &parts = shape.namespace_parts;
            const std::string owner_name = cursor.tokens[shape.name_offset].value();

            // `self::$n` / `self::f()`: the enclosing type, not a type named self. statement
            // `self::$n = 5` goes through try_parse_static_property, which used to skip the
            // whole statement because `self` is not a type name
            if (parts.empty() && owner_name == "self") {
                AST::ComplexType *enclosing = Parser::enclosing_type_at(payload);

                if (enclosing == nullptr) {
                    payload.collector.collect_issue<AST::Issue::GenericError>(
                        payload.context.code_ref(cursor.current()),
                        "'self' names the enclosing type."
                    );
                    return nullptr;
                }

                cursor.skip(2);
                return &payload.context.emplace_node<AST::TypeNode>(
                    AST::ValueType::make_complex(enclosing)
                );
            }

            AST::Symbol *symbol = nullptr;

            if (parts.empty()) {
                // a type parameter is an owner too: `T::from(...)` inside `make<T>`. a type
                // parameter is not a Symbol, so skip the type-symbol lookup and let parse_type
                // below build the node, the same way a type in type position does
                if (payload.context.find_type_param(owner_name) == nullptr) {
                    // a bare `Point::origin` after `use geometry::Point` - the same lookup a
                    // type in type position uses, so the two spellings cannot drift
                    symbol = Parser::find_unqualified_type(
                        payload,
                        owner_name,
                        *payload.context.current_namespace
                    );

                    if (symbol == nullptr || !symbol->names_type()) {
                        // a primitive is an owner too: `usize::max()`. it is not a Symbol
                        if (!Parser::is_primitive_type_name(owner_name)) {
                            return nullptr;
                        }
                    }
                }
            }
            else {
                // `geometry::Point::origin` after `use geometry` - the same path walk
                // parse_namespace uses, without minting, so a name that is a type stays silent
                const AST::Namespace *in = AST::namespace_from_written_path(
                    AST::file_of(payload.context),
                    payload.collector,
                    parts,
                    /*mint=*/false,
                    payload.context.current_namespace
                );

                if (in == nullptr) {
                    return nullptr;
                }

                symbol = payload.collector.namespaces.find_symbol(owner_name, *in, payload.reach());

                if (symbol == nullptr || !symbol->names_type()) {
                    return nullptr;
                }
            }
        }

        const auto start = cursor.snapshot();

        // **the owner is read by the real type grammar, bounded to its own tokens.** narrowing the
        // cursor's end is what lets parse_type answer here at all: unbounded it would read
        // `Point::norm` as a nested type, report that `Point` has no nested `norm`, and leave a
        // diagnostic behind for a spelling that is not an error. bounded, the `::` is simply past the
        // end and the type ends where it should
        //
        // and it is parse_type rather than a walk of identifiers because the owner is a *type*:
        // `Box<int32>`, `game::Session`, `string::view` are all one grammar, and a second one here
        // would drift from it
        auto narrowed = start;
        narrowed.end = shape.split;
        cursor.restore(narrowed);

        if (!Parser::can_parse_type(payload)) {
            cursor.restore(start);
            return nullptr;
        }

        AST::TypeNode *owner_node = Parser::parse_type(payload);

        // the owner did not parse, or did not consume its whole run - `a::b` where those are
        // namespaces reaches here, and must go back untouched for the namespace walk to read. nothing
        // is reported: this is speculation, and a name that is not a type is not yet a mistake
        const bool consumed_owner = cursor.is_done();

        // a type parameter is a legitimate owner - `T::from(...)` - and has no ComplexType until
        // substitution. anything else that is not a named type goes back for the namespace walk
        if (owner_node == nullptr || !consumed_owner
            || !(owner_node->type.has_complex_type()
                || owner_node->type.is_type_param()
                || (owner_node->type.is_primitive() && !owner_node->type.is_void()))) {
            cursor.restore(start);
            return nullptr;
        }

        // back to the real range, keeping the position: the owner is behind us, the `::` is next
        auto resumed = cursor.snapshot();
        resumed.end = start.end;
        cursor.restore(resumed);

        cursor.skip(); // the `::` the split named

        return owner_node;
    }
}

AST::TypeNode *Parser::try_parse_static_owner(Parser::Payload &payload, bool want_property)
{
    const auto shape = static_call_split(payload.cursor, want_property);

    if (!shape.has_value()) {
        return nullptr;
    }

    return parse_static_owner(payload, shape.value());
}

AST::ExprNode *Parser::try_parse_static_call(Parser::Payload &payload)
{
    auto &cursor = payload.cursor;

    const auto start = cursor.snapshot();
    const AST::TypeNode *owner_node = Parser::try_parse_static_owner(payload, /*want_property=*/false);

    if (owner_node == nullptr) {
        return nullptr;
    }

    const AST::ValueType owner = owner_node->type;

    // **a nested type wins over a static of the same name**, and it has to be asked before committing:
    // `string::view($b, $n)` is a *constructor* call, which resolves through the member surface
    // namespace exactly as it always has. the two spellings are identical, so the only thing that can
    // tell them apart is what the owner declares - and a nested type is the older meaning
    //
    // asked of the template, a nested type inside a generic owner being refused where it is declared.
    // an alias is not a namespace, so restoring here would mint one; the member surface is the same
    // path `string::view(...)` already takes
    if (owner.has_complex_type()
        && cursor.is_type(Token::Type::t_identifier)
        && owner.get_complex_type()->template_or_self()->find_member_type_decl(cursor.current().value()) != nullptr) {
        const auto at_nested = cursor.snapshot();
        cursor.skip();
        const bool constructing = Parser::skip_type_arguments(cursor)
            && cursor.is_type(Token::Type::t_open_paren);
        cursor.restore(at_nested);

        if (constructing) {
            const AST::Namespace *surface = AST::member_surface_namespace(
                payload.collector.namespaces,
                *owner.get_complex_type()->template_or_self()
            );

            bool is_call = false;
            auto *call = parse_funccall(payload, surface, &is_call, Parser::CallLookup {});

            if (call == nullptr && !is_call) {
                cursor.restore(start);
            }

            return call;
        }
    }

    // **`Type::name` with no argument list.** an enum case is the call that builds it; anything else
    // on a type's member surface is a constant. `Point::MAX` and `DistanceUnit::meter` are the same
    // three tokens, told apart by what the owner declares. a namespace-qualified `std::math::PI`
    // never reaches here: try_parse_static_owner failed and parse_namespace reads it
    if (!cursor.peek_is_type(1, Token::Type::t_open_paren)
        && !cursor.peek_is_type(1, Token::Type::t_open_angle)) {
        if (!owner.has_complex_type() || !cursor.is_type(Token::Type::t_identifier)) {
            cursor.restore(start);
            return nullptr;
        }

        const AST::ComplexType *ct = owner.get_complex_type()->template_or_self();

        // an enum case is the call that builds it. pass 2 of this file may run before pass 2
        // of the file that lists the cases, so find_enum_case can still miss: mint the call
        // anyway and let CallResolver settle it. a name that is not a case is UnknownFunction
        // there, which is the sentence for an enum. constants in an enum body are already
        // refused at the declaration
        if (ct->is_enum_kind()) {
            const TokenReference case_token = cursor.current();
            cursor.skip();

            auto &call = payload.context.emplace_node<AST::FunctionCallExprNode>(
                case_token,
                std::vector<AST::ExprNode *>{}
            );
            call.static_owner = owner;

            return &call;
        }

        AST::Namespace *surface = AST::member_surface_namespace(payload.collector.namespaces, *ct);

        if (surface == nullptr) {
            cursor.restore(start);
            return nullptr;
        }

        auto &const_ref = payload.context.emplace_node<AST::ConstRefExprNode>(
            cursor.current(),
            surface,
            /*is_qualified=*/true
        );
        cursor.skip();

        return &const_ref;
    }

    // **committed.** from here the owner is known to be a type, so a name it does not declare is a
    // real diagnostic and not a reason to try the namespace path - falling through at this point is
    // what would recreate the outward walk that lets `Foo::f()` mean an enclosing free `f`
    bool is_call = false;
    auto *call = parse_funccall(payload, nullptr, &is_call, Parser::CallLookup { nullptr, owner, std::nullopt });

    if (call != nullptr) {
        return call;
    }

    // parse_funccall declined the speculative `<` - so `Point::MAX < $n` is a comparison, not a call
    // on a type. put everything back and let the constant path read it
    if (!is_call) {
        cursor.restore(start);
    }

    return nullptr;
}

// cursor on `$name`. plants the access against `owner`, which is already a type
static AST::StaticPropertyExprNode *finish_static_property(
    Parser::Payload &payload,
    const AST::ValueType &owner
)
{
    auto &cursor = payload.cursor;
    const auto name_token = cursor.current();
    cursor.skip();

    // a type-parameter owner has no static-property table to search. `T::$x` is not a not-yet the
    // way `T::f(...)` is: a static property has no call-settlement chassis, so a pending one would
    // sit unresolved until codegen. refused here, at the `$`
    if (!owner.has_complex_type()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(name_token),
            "a static property cannot be read through a type parameter"
        );
        return &payload.context.emplace_node<AST::StaticPropertyExprNode>(
            name_token,
            owner,
            nullptr,
            0
        );
    }

    // **committed from here**, exactly as the call form is, and for the same reason: `Type::$x` where
    // `Type` is a type has no second reading to fall back to. a namespace has no `$` names in it
    const AST::ComplexType *owner_type = owner.get_complex_type()->template_or_self();
    auto found = owner_type->find_static_property(name_token.value());

    // `static int32 $x = A::$x + 1`: pass 3 has already added `$x`, so the lookup would find
    // the one being declared. only statics strictly before it are named, and only of its own type
    AST::ComplexType *enclosing = Parser::enclosing_type_at(payload);

    if (found.has_value() && !payload.hiding_static_property.empty()
        && enclosing != nullptr && enclosing->template_or_self() == owner_type) {
        const auto &props = owner_type->static_properties();
        size_t cutoff = props.size();

        for (size_t i = 0; i < props.size(); i++) {
            if (props[i] != nullptr && props[i]->name_full() == payload.hiding_static_property) {
                cutoff = i;
                break;
            }
        }

        if (found->first >= cutoff) {
            found.reset();
        }
    }

    if (!found.has_value()) {
        // the declaration pass has not reached every file yet. `Cfg::$limit` in a default
        // parsed before `Cfg` itself is a not-yet; pass 3 re-parses the parameter list
        if (payload.pass != Parser::Pass::t_declarations) {
            payload.collector.collect_issue<AST::Issue::UnknownStaticProperty>(
                payload.context.code_ref(name_token),
                name_token.value(),
                owner.get_type_desciption()
            );
        }

        // **a node with no declaration is handed back anyway.** the alternatives both cost a
        // second, unrelated diagnostic: recovering to the next statement leaves parse_varexpr
        // mid-declaration, and returning null sends these tokens to the namespace walk
        return &payload.context.emplace_node<AST::StaticPropertyExprNode>(
            name_token,
            owner,
            nullptr,
            0
        );
    }

    // **a `private` static is reachable only from inside its own type**, which is the same rule and the
    // same question an instance property answers - AST::can_reach_private_member, off the enclosing
    // declaration rather than off the file. `internal` is the module axis, AST::refuse_invisible_property
    if (found->second->is_private()
        && !AST::can_reach_private_member(enclosing, owner_type)) {
        payload.collector.collect_issue<AST::Issue::PrivateMember>(
            payload.context.code_ref(name_token),
            found->second->name(),
            owner.get_type_desciption()
        );
    }

    AST::refuse_invisible_property(
        payload.collector,
        payload.context.code_ref(name_token),
        found->second->visibility,
        owner_type->declared_in,
        AST::origin_at(payload.context),
        fmt::format("{}::${}", owner_type->namespaced_name(), found->second->name()),
        std::optional<TokenReference>(found->second->token_varname)
    );

    auto &node = payload.context.emplace_node<AST::StaticPropertyExprNode>(
        name_token,
        owner,
        found->second,
        found->first
    );

    node.resolved = AST::static_property_stored_type(
        owner,
        found->second,
        payload.collector.type_registry
    );

    return &node;
}

AST::StaticPropertyExprNode *Parser::try_parse_static_property(Parser::Payload &payload)
{
    const AST::TypeNode *owner_node = Parser::try_parse_static_owner(payload, /*want_property=*/true);

    if (owner_node == nullptr) {
        return nullptr;
    }

    return finish_static_property(payload, owner_node->type);
}

// **postfix on a node that has not already been through the chain.** grouping and prefix
// unary apply postfix after the operand is finished. a second wrap is a no-op when the
// chain already consumed the suffix
const AST::NodeReference with_postfix(Parser::Payload &payload, AST::NodeReference node)
{
    if (!node.has() || !node.is_expression_node()) {
        return node;
    }

    return Parser::parse_postfix_chain(payload, node);
}

const AST::NodeReference Parser::parse_postfix_chain(Parser::Payload &payload, AST::NodeReference base)
{
    auto &cursor = payload.cursor;
    auto current_ref = base;

    // **the `?->` links opened in this chain, innermost last.** each one swaps the marker in for the base
    // and records what it has to wrap; the whole lot is unwound after the loop, in reverse
    //
    // deferred rather than wrapped on the spot, and that is what makes `$a?->b->c` mean what a reader
    // expects: everything after the `?->` becomes part of *one* short circuit, so an absent `$a` skips the
    // `->c` as well. wrapping immediately would have left `->c` applied to a `B?`, which is refused - and
    // would have forced a `?->` at every link whether or not that link could be absent
    struct PendingOptionalLink
    {
        AST::ExprNode *base;
        AST::ChainBaseNode *marker;
        TokenReference token;
    };
    std::vector<PendingOptionalLink> optional_links;

    // one loop for every suffix that binds tighter than any operator. `->`, `?->` and `:$` live here
    // rather than in the shunting yard, which has no notion of a postfix operator and pops two
    // operands for everything it sees. `[...]` joins them later. `as` is instanceof's twin: its
    // right operand is a type, so there is nothing for the yard to pop
    while (cursor.is_type(Token::Type::t_accessorlr)
        || cursor.is_type(Token::Type::t_optional_arrow)
        || cursor.is_type(Token::Type::t_ptr_of)
        || cursor.is_type(Token::Type::t_instanceof)
        || cursor.is_type(Token::Type::t_as)
        || cursor.is_type(Token::Type::t_open_bracket)) {

        // `?->` opens a short circuit and then reads a member exactly as `->` does. so it is handled by
        // *substitution* rather than by a second member-access implementation: the base is replaced with a
        // marker standing for its unwrapped self, and the `->` arm below carries on unchanged
        if (cursor.is_type(Token::Type::t_optional_arrow)) {
            auto optional_token = cursor.current();
            auto *base = current_ref.unsafe_ptr<AST::ExprNode>();

            // the weak upgrade, through the one function all three forms share
            base = AST::optional_operand_of(base, payload.context.module, optional_token);

            // the form tests the value a read of the base yields. a `T?&` foreach binding is the
            // optional, so `?->` is legal; judging the borrow slot itself would refuse it as always
            // present
            const std::string refusal = AST::certainly_present_refusal(
                AST::OptionalForm::t_optional_chain,
                AST::value_result_type(*base)
            );

            if (!refusal.empty()) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(optional_token),
                    refusal
                );
                return AST::make_void_ref();
            }

            auto &marker = payload.context.emplace_node<AST::ChainBaseNode>(
                AST::chain_base_type_of(*base),
                optional_token
            );

            optional_links.push_back({base, &marker, optional_token});

            // from here the loop reads an ordinary `->` off the marker. the token is *not* consumed:
            // the arm below consumes it, and both spellings mean the same thing to it
            current_ref = AST::make_ref(marker);
        }

        // `E instanceof T`. here rather than in the shunting yard for a reason the other suffixes only
        // share by accident: its right operand is a *type*, not an expression, so there is no operand
        // for the yard to pop. binding as tightly as `->` also makes `$a instanceof Foo == true` read
        // the way it looks, with the comparison applied to the answer
        if (cursor.is_type(Token::Type::t_instanceof)) {
            auto instanceof_token = cursor.current();
            cursor.skip();

            auto *queried = Parser::parse_type(payload);
            if (queried == nullptr) {
                return AST::make_void_ref();
            }

            auto &check = payload.context.emplace_node<AST::InstanceOfExprNode>(
                current_ref.unsafe_ptr<AST::ExprNode>(),
                queried,
                instanceof_token
            );

            current_ref = AST::make_ref(check);
            continue;
        }

        // `$x as T`. foreach's binding `as` stays in the stream so parse_foreach still sees it
        if (cursor.is_type(Token::Type::t_as)) {
            if (Parser::starts_foreach_as_binding(cursor)) {
                break;
            }

            auto as_token = cursor.current();
            cursor.skip();

            auto *cast_type = Parser::parse_type(payload);
            if (cast_type == nullptr) {
                return AST::make_void_ref();
            }

            auto &cast = payload.context.emplace_node<AST::TypeCastNode>(
                cast_type->type,
                current_ref.unsafe_ptr<AST::ExprNode>(),
                false,
                as_token
            );
            cast.written_to = cast_type;

            current_ref = AST::make_ref(cast);
            continue;
        }

        if (cursor.is_type(Token::Type::t_open_bracket)) {
            auto bracket_token = cursor.current();
            cursor.skip();

            auto *base = current_ref.unsafe_ptr<AST::ExprNode>();

            // **an element is addressed, so the container has to have storage or be able to be given
            // some.** a place has it; `$p:$` names an address directly; and anything materializable can
            // be bound to a temporary and indexed out of that, which is what makes `make()[0]` read the
            // way it looks. the container is operand 0 of the element call, so it is an
            // ordinary borrow argument from there on and AST::argument_fit ranks it t_borrow_temporary
            //
            // **an empty `[]` is legal here**, and means the slot after the last one. it is not read
            // as "an index that failed to parse": AST::OperatorRewriter resolves it against the
            // container's one-operand `operator []`, and Parser refuses it anywhere but an
            // assignment target - see AST::IndexExprNode::is_append
            //
            // the list is parsed *before* the addressless refusal so `$i]` is not left in the
            // stream as a second UnexpectedToken when `MONTH_DAYS[$i]` is still a ConstRef
            std::vector<AST::ExprNode *> indices;

            if (!Parser::parse_bracketed_expr_list(payload, indices)) {
                return AST::make_void_ref();
            }

            // a constant reference is transient: ConstantExpander replaces it with a clone of the
            // initializer, and that clone answers storage. `:$` names an address directly. what is
            // left is genuinely addressless - a bare `null`, an array literal
            if (AST::storage_of(*base) == AST::StorageClass::t_addressless
                && base->get_node_type() != AST::NodeType::n_expr_peel
                && base->get_node_type() != AST::NodeType::n_expr_const_ref) {
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(bracket_token),
                    "only a place can be indexed - a variable, a field or an element. Bind this "
                    "expression to a name first, then index that."
                );
                return AST::make_void_ref();
            }

            auto &index_expr = payload.context.emplace_node<AST::IndexExprNode>(
                base,
                std::move(indices),
                bracket_token
            );

            // the `:$` marker is erased by AST::PointerAdjuster long before the pass that has to
            // know, so whether one was written is recorded here, where it is still in the tree
            index_expr.base_was_peeled = base->get_node_type() == AST::NodeType::n_expr_peel;

            current_ref = AST::make_ref(index_expr);
            continue;
        }

        if (cursor.is_type(Token::Type::t_ptr_of)) {
            auto peel_token = cursor.current();
            cursor.skip();

            auto *operand = current_ref.unsafe_ptr<AST::ExprNode>();

            // `:$` walks one level outward each time. applied to an already peeled expression
            // there is no transparency left to strip, so it means the address of the slot -
            // which makes `$out:$:$` identical to `&$out` rather than a special case
            // (`$out:$:$` is `&$out`)
            if (operand->get_node_type() == AST::NodeType::n_expr_peel) {
                // no weak reading here, and it needs no destination to decide: `:$` requires a pointer
                // operand, and a class handle is not one - so `$out:$:$` is always the slot's address,
                // which is exactly the `&$out` it is documented to be identical to
                auto &addr = payload.context.emplace_node<AST::AddrOfExprNode>(
                    static_cast<AST::PointerValueNode *>(operand)->operand
                );
                current_ref = AST::make_ref(addr);
                continue;
            }

            if (!AST::is_place_expression(*operand)) {
                payload.collector.collect_issue<AST::Issue::AddressOfTemporary>(
                    payload.context.code_ref(peel_token),
                    "':$' needs an expression with storage to reach the pointer of"
                );
                return AST::make_void_ref();
            }

            auto &peel = payload.context.emplace_node<AST::PointerValueNode>(operand, peel_token);
            current_ref = AST::make_ref(peel);
            continue;
        }

        auto accessor_token = cursor.current();
        cursor.skip(); // skip the '->' token

        // `->` already reaches through every pointer level, so `$p:$->x` could only ever mean what
        // `$p->x` means. it is rejected rather than aliased: `:$` marks an operation *on the
        // address*, and the pointer object itself has no members
        // (`:$` names the pointer, which has no members)
        if (current_ref.type() == AST::NodeType::n_expr_peel) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(accessor_token),
                "':$' names the pointer itself, which has no members - drop the ':$' and write '->' directly"
            );
            return AST::make_void_ref();
        }

        // **a reserved word is a member name here.** a property is declared through its varname, so
        // `$function` and `$match` are legal fields. nothing starts after `->`, so the word has no
        // keyword meaning to collide with. a method can never be spelled like this (FuncDeclParser
        // refuses the declaration), so the lookup below answers an unknown member for a call rather
        // than this arm guessing
        const bool names_a_member = cursor.is_type(Token::Type::t_identifier)
            || (!cursor.is_done() && token_spells_a_word(cursor.current().value()));

        if (!names_a_member) {
            payload.collect_unexpected_token(Token::Type::t_identifier);
            return AST::make_void_ref();
        }

        auto member_token = cursor.current();
        cursor.skip(); // skip the member name

        // a method may have such a name. a slot that is called is no callable property (callable_property_of)
        const std::string refusal = cursor.is_type(Token::Type::t_open_paren) ? std::string {} : AST::compiler_slot_refusal(member_token.value());

        if (!refusal.empty()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(payload.context.code_ref(member_token), refusal);
        }

        // `->name(` where `name` is a *property* of callable type is a call through that value, not a
        // method call: `$h->op(21)` on a `function<int32(int32)> $op`.
        //
        // tried before the member-call attempt below, and gated on the type having no member function of
        // that name, so no existing call changes meaning. it has to come first rather than as a fallback,
        // because parse_member_call *commits* once a `(` follows - it reports an unknown member instead of
        // restoring, which is the right behaviour for a name that was meant to be a method
        if (cursor.is_type(Token::Type::t_open_paren)) {
            const AST::ValueType base_type =
                AST::target_type_of(current_ref.unsafe_ptr<AST::ExprNode>()->result_type());

            // AST::callable_property_of: a property of callable type, and no method of that name.
            // rewrite_callable_property_calls retries the same question once an untyped index
            // receiver becomes concrete - `$a[0]->fn(1)` is a pending member call until then
            if (AST::callable_property_of(base_type, member_token.value()) != nullptr) {
                auto &member_access =
                    payload.context.emplace_node<AST::MemberAccessNode>(current_ref, member_token);

                auto *call = Parser::parse_indirect_call(payload, &member_access, member_token);

                if (call == nullptr) {
                    return AST::make_void_ref();
                }

                current_ref = AST::make_ref(*call);
                continue;
            }
        }

        // `->name(` is a method call rather than a member read. `->name<` may be either: unlike a
        // free call, where a bare identifier can never be a comparison operand because values carry
        // a `$`, a member *is* a legitimate operand and `$a->count < 3` has to keep working. so the
        // type argument list is parsed speculatively and only committed when a `(` follows it
        if (cursor.is_type(Token::Type::t_open_paren) || cursor.is_type(Token::Type::t_open_angle)) {
            bool is_call = false;
            auto *call = Parser::parse_member_call(
                payload,
                current_ref.unsafe_ptr<AST::ExprNode>(),
                member_token,
                is_call
            );

            if (call != nullptr) {
                current_ref = AST::make_ref(*call);
                continue;
            }

            // a call that failed to resolve has already reported. reinterpreting its tokens as a
            // member read would report the same name a second time, from the type checker
            if (is_call) {
                return AST::make_void_ref();
            }

            // otherwise the `<` was a comparison: the cursor is back on it and this falls through to
            // the member read below, which is what `$a->count < 3` needs
        }

        auto &member_access = payload.context.emplace_node<AST::MemberAccessNode>(current_ref, member_token);
        current_ref = AST::make_ref(member_access);
    }

    // **the short circuits close here, innermost first.** everything the loop built after a `?->` is that
    // link's continuation, so unwinding in reverse puts each chain node around exactly the part of the
    // expression its base guards - and `$a?->b?->c` nests, stopping at whichever link is absent first
    for (auto link = optional_links.rbegin(); link != optional_links.rend(); ++link) {
        auto *continuation = current_ref.unsafe_ptr<AST::ExprNode>();

        auto &chain = payload.context.emplace_node<AST::OptionalChainExprNode>(
            link->base,
            continuation,
            link->marker,
            link->token,
            AST::optional_chain_result_type(continuation, payload.collector.type_registry)
        );

        current_ref = AST::make_ref(chain);
    }

    return current_ref;
}

// consumes every declared **suffix** operator following an operand, innermost first, so
// `1m + 50cm` reads its units before the addition and `"x"_handle` is the whole operand
//
// here rather than in the shunting yard for parse_postfix_chain's reason - the yard pops two operands
// for everything it sees - and its own function rather than an arm of that chain because it has a
// second caller: a literal does not route through the postfix chain, and `1m` needs it to
//
// binding tighter than every binary operator is what the chapter's "the precedence of unary operators
// is higher than that of binary operators" means, and it is structural here rather than a number
const AST::NodeReference parse_suffix_operator_chain(Parser::Payload &payload, AST::NodeReference base)
{
    auto &cursor = payload.cursor;
    auto current_ref = base;

    while (current_ref.has()) {
        // one match per turn: the loop both decides on the symbol and consumes it, and those were two
        // separate lookups of the same position
        const auto match = declared_operator_at(payload, cursor, AST::OpFixity::t_suffix);

        if (!match.has()) {
            break;
        }

        const TokenReference symbol_token = cursor.current();

        auto *operand = current_ref.unsafe_ptr<AST::ExprNode>();
        if (operand == nullptr) {
            return AST::make_void_ref();
        }

        cursor.skip(match.token_count);

        auto *call = Parser::build_operator_call(
            payload,
            *match.op,
            AST::OpFixity::t_suffix,
            symbol_token,
            {operand}
        );

        if (call == nullptr) {
            return AST::make_void_ref();
        }

        current_ref = AST::make_ref(*call);
    }

    return current_ref;
}

// `&name` - a C function pointer. the grammar is free: a glued `&` cannot be a
// variable, variables carry `$`. spelling refusals stay here (`&f(...)` is a
// call result; `&CONST` is the bitwise-and hint). resolution does not: a unique
// candidate is bound even when it cannot be addressed, an empty set is left
// unresolved, and TypeChecker is the only reporter of either
const AST::NodeReference parse_function_ref(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto &cursor = payload.cursor;

    const TokenReference amp = cursor.current();
    cursor.skip();

    const auto start = cursor.snapshot();

    // `&Type::$name` is the address of a static property, not a function reference. tried first
    // because `try_parse_static_owner(..., false)` only accepts an identifier after `::`, so
    // `&Type::$empty` would otherwise fall through to "'&' expected a function name"
    if (auto *prop = Parser::try_parse_static_property(payload)) {
        const bool weak_wanted = expected_type != nullptr && expected_type->type.is_weak();

        auto &addr = payload.context.emplace_node<AST::AddrOfExprNode>(prop, weak_wanted);
        return AST::make_ref(addr);
    }

    cursor.restore(start);
    AST::TypeNode *owner = Parser::try_parse_static_owner(payload, /*want_property=*/false);

    const AST::Namespace *ns = payload.context.current_namespace;
    bool qualified = false;
    AST::ValueType static_owner;

    if (owner != nullptr && cursor.is_type(Token::Type::t_identifier)) {
        static_owner = owner->type;
    }
    else {
        cursor.restore(start);

        if (cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_namespace_sep })) {
            auto *ns_node = parse_namespace(payload);
            ns = ns_node != nullptr ? ns_node->ast_namespace : ns;
            qualified = true;
        }

        if (!cursor.is_type(Token::Type::t_identifier)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(amp),
                "'&' expected a function name."
            );
            cursor.try_skip_to_next_statement();
            return AST::make_void_ref();
        }
    }

    auto &ref = payload.context.emplace_node<AST::FunctionRefExprNode>(amp, cursor.current());
    ref.lookup_namespace = ns;
    ref.is_qualified = qualified;
    ref.static_owner = static_owner;

    if (!qualified && !ref.is_static()) {
        if (AST::apply_item_import(
            AST::file_of(payload.context),
            payload.collector,
            cursor.current().value(),
            ref.lookup_namespace,
            ref.imported_name
        )) {
            ref.is_qualified = true;
        }
    }

    cursor.skip();

    const auto candidates = AST::function_ref_candidates(ref, payload.collector, payload.reach());

    if (!ref.is_static()
        && AST::find_constant(
            payload.collector.namespaces,
            ref.token_name.value(),
            ns,
            qualified,
            payload.reach(),
            AST::file_of(payload.context).private_namespace
        ) != nullptr
        && candidates.empty())
    {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(amp),
            fmt::format(
                "a constant has no address - '&{}' cannot be taken. Write '& {}' with a "
                "space if you meant bitwise and.",
                ref.token_name.value(),
                ref.token_name.value()
            )
        );
        ref.resolved = true;
        return AST::make_ref(ref);
    }

    if (expected_type != nullptr) {
        ref.destination = expected_type->type;
    }

    // before the bodies a name's set is still being collected, so it is settled after the last file
    if (payload.pass == Parser::Pass::t_bodies) {
        AST::settle_function_ref(ref, payload.collector, payload.reach());
    }

    auto chained = Parser::parse_postfix_chain(payload, AST::make_ref(ref));

    // `&add(41)` is the function-ref plus a postfix call, the same `$f(...)` shape a
    // variable of callable type already has. parse_postfix_chain does not consume `(`
    if (cursor.is_type(Token::Type::t_open_paren) && chained.is_expression_node()) {
        // called right here, it never is a C function pointer: it takes and answers what the function does
        if (chained.node() == &ref) {
            ref.as_callable = true;
        }

        if (auto *call = Parser::parse_indirect_call(
            payload,
            chained.unsafe_ptr<AST::ExprNode>(),
            amp
        )) {
            return Parser::parse_postfix_chain(payload, AST::make_ref(*call));
        }
    }

    return chained;
}

const AST::NodeReference parse_expr_node(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto &cursor = payload.cursor;

    if (cursor.is_type(Token::Type::t_floating_literal)) {
        return parse_literal_float(payload, expected_type);
    }

    else if (AST::token_is_integer_literal(cursor.current().type())) {
        return parse_literal_integer(payload, expected_type);
    }

    else if (cursor.is_type(Token::Type::t_bool_literal)) {
        return parse_literal_boolean(payload, expected_type);
    }

    // `[1, 2, 3]` or `["k" => v]`. the entries are parsed with no expected type of their own:
    // each one is typed where it lands, by the append or the index-write the rewriter expands
    // this into
    else if (cursor.is_type(Token::Type::t_open_bracket)) {
        AST::ExprNode *literal = Parser::parse_collection_literal(payload);

        if (literal == nullptr) {
            return AST::make_void_ref();
        }

        return AST::make_ref(literal);
    }

    // `match ($u) { ... }` - the value one of its arms chose. an operand like any other from here on,
    // which is what lets it sit anywhere a value may: an argument, a return, the right of an `=`, or
    // alone as a statement
    else if (Parser::starts_match(cursor)) {
        AST::MatchExprNode *node = Parser::parse_match(payload, expected_type);

        if (node == nullptr) {
            return AST::make_void_ref();
        }

        return Parser::parse_postfix_chain(payload, AST::make_ref(*node));
    }

    // **`.name(...)`, a static call whose owner its destination names.** beside the `null` arm below
    // because it is the same shape of thing: a value with no type of its own, which the place it is
    // going says. the difference is only which question the destination answers - `null`'s is "may
    // absence arrive here", this one's is "which type declares this"
    //
    // it is an ordinary FunctionCallExprNode with no owner rather than a node of its own, and that is
    // what makes the rest free: `result_type()` already answers `unknown` for a call with no decl, which
    // is_undetermined_type accepts - so argument_fit scores it t_undetermined at its first arm,
    // strictly_better skips it on both sides, and **a shorthand can never take part in choosing an
    // overload**, enforced by construction with no rule anywhere saying so
    else if (Parser::starts_shorthand_call(cursor)) {
        const auto dot_token = cursor.current();

        // `.cannot_connect` - a case of the enum the destination names, written without an argument
        // list because it has no payload. the paren-free `DistanceUnit::meter` read one line of
        // machinery differently: there the owner is written and the case can be checked against it
        // here and now, while here the owner is exactly what nothing has said yet - so this builds the
        // same undetermined shorthand the argument form does and lets AST::bind_shorthand_to and then
        // AST::CallResolver answer, which is where "does that type declare this name" already lives
        const bool has_arguments = Parser::shorthand_call_has_arguments(cursor);

        cursor.skip(); // the `.`

        if (!has_arguments) {
            const auto case_token = cursor.current();
            cursor.skip();

            auto &call = payload.context.emplace_node<AST::FunctionCallExprNode>(
                case_token,
                std::vector<AST::ExprNode *>{}
            );
            call.token_shorthand_dot.emplace(dot_token);

            if (expected_type != nullptr) {
                AST::bind_shorthand_to(&call, expected_type->type);
            }

            return Parser::parse_postfix_chain(payload, AST::make_ref(call));
        }

        bool is_call = false;
        Parser::CallLookup lookup;
        lookup.shorthand_dot.emplace(dot_token);

        // a declared variable or a return names the owner, so parse-time resolve dest-types
        // the arguments. an argument still cannot: the parameter sits on a declaration nobody
        // has chosen yet
        if (expected_type != nullptr) {
            lookup.static_owner = AST::static_owner_of_destination(expected_type->type);
        }

        auto *call = parse_funccall(payload, nullptr, &is_call, lookup);

        if (call == nullptr) {
            return AST::make_void_ref();
        }

        return Parser::parse_postfix_chain(payload, AST::make_ref(*call));
    }

    else if (cursor.is_type(Token::Type::t_null)) {
        // null has no type of its own - it takes the one the position expects. an unbound null
        // stays untyped here and is reported by the checker, which has the context to say so
        auto &node = payload.context.emplace_node<AST::NullNode>(cursor.current());

        // **any destination that admits absence**, which is one question rather than a list of kinds:
        // a `ptr<T>`, a `weak<T>`, and any `T?` whatever T is. `is_pointer() || is_class()` would
        // miss `int32? $x = null;` and leave it untyped at codegen, and would accept
        // `Foo $x = null;` whether the author asked for absence or not
        //
        // a *class* is no longer on the list on its own, and that is the flip: `Foo $x = null;` leaves this
        // unbound and is reported against the destination, naming `Foo?`
        //
        // asked of AST::bind_null_to, which is the same call AST::CallResolver makes for an argument this
        // position cannot reach: a direct call's parameter types sit on a declaration nobody has chosen
        // yet, so `expected_type` is null there and the binding happens once the callee is known
        if (expected_type != nullptr) {
            AST::bind_null_to(&node, expected_type->type);
        }
        cursor.skip();
        return AST::make_ref(node);
    }

    else if (cursor.is_type(Token::Type::t_string_literal)) {
        auto token = cursor.current();
        auto &node = payload.context.emplace_node<AST::LiteralStringExprNode>(token);

        // decoded here, at the one place a string literal is built, because reporting a bad escape needs
        // the collector and the node has none. the node keeps the *bytes* from this moment on; the token
        // stays verbatim for the code excerpt a diagnostic prints
        if (auto error = AST::decode_string_literal(token.value(), node.decoded_value)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(token),
                error->message
            );
        }

        // a `'` string is verbatim and is not scanned. a `"` string with no `{$` is one token, so
        // `{twice($n)}` and `{LIMIT}` would otherwise print as source with no diagnostic
        const std::string &spelling = token.value();
        if (spelling.size() >= 2 && spelling.front() == '"') {
            if (auto snippet = AST::interpolation_lookalike(spelling.substr(1, spelling.size() - 2))) {
                payload.collector.collect_issue<AST::Issue::InterpolationWithoutDollar>(
                    payload.context.code_ref(token),
                    *snippet
                );
            }
        }

        // the type the literal *is*. stamped rather than looked up later, because result_type() has no
        // way to reach the collector - see the field's comment
        if (payload.collector.core_types.has(AST::CoreTypeKind::t_string)) {
            node.core_string_type = payload.collector.core_types.string_type();
        }

        cursor.skip();
        return AST::make_ref(node);
    }

    else if (cursor.is_type(Token::Type::t_string_interp_begin)) {
        auto *node = parse_string_interpolation(payload);

        if (node == nullptr) {
            return AST::NodeReference();
        }

        return AST::make_ref(*node);
    }

    // `mv E` - take the value out of E. one parse site covers every position a move can appear in
    // (`$b = mv $a`, `consume(mv $a)`, `return mv $a`), because all three arrive here through
    // parse_expr
    //
    // the operand is parsed by recursing into this function rather than by requiring a variable, so
    // `mv $doc->body` reaches AST::OwnershipPass as a real tree and gets the "partial moves are not
    // supported" diagnostic there - where the type is known - instead of an unexpected-token here
    else if (cursor.is_type(Token::Type::t_mv)) {
        auto move_token = cursor.current();
        cursor.skip();

        // the expected type flows through unchanged: `mv` says nothing about what E is, only about
        // who owns it afterwards
        auto operand_ref = parse_expr_node(payload, expected_type);

        if (!operand_ref.has() || !operand_ref.is_expression_node()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(move_token),
                "'mv' expects a value to move out of"
            );
            return AST::make_void_ref();
        }

        auto *operand = operand_ref.unsafe_ptr<AST::ExprNode>();

        // only a place can be moved *out of*: there has to be storage left behind for the move to
        // empty. a non-place is already a move - a call result is nobody else's - so writing `mv` on
        // one is not an error to work around but a sign the author expected a copy to be happening
        if (!AST::is_place_expression(*operand)) {
            payload.collector.collect_issue<AST::Issue::MoveOfTemporary>(
                payload.context.code_ref(move_token),
                "'mv' needs an expression with storage to move out of - this value is already a temporary, so it moves on its own"
            );
            return AST::make_void_ref();
        }

        auto &move_expr = payload.context.emplace_node<AST::MoveExprNode>(operand, move_token);
        return AST::make_ref(move_expr);
    }

    else if (cursor.is_type(Token::Type::t_ref)
        && cursor.peek_is_type(1, Token::Type::t_identifier))
    {
        return parse_function_ref(payload, expected_type);
    }

    else if (
        cursor.is_type(Token::Type::t_varname) ||
        cursor.is_type_sequence(0, { Token::Type::t_ref, Token::Type::t_varname })
    ) {
        // if the token is a reference operator we have to handle it
        bool is_creating_ptr = cursor.is_type(Token::Type::t_ref);
        if (is_creating_ptr) {
            cursor.skip();
        }

        auto var_token = cursor.current();
        auto found = payload.context.scope().lookup_variable(var_token.value());

        if (!found.decl) {
            payload.collector.collect_issue<AST::Issue::UnknownVariable>(payload.context.code_ref(cursor.current()), cursor.current().value());
            cursor.skip();
            return AST::make_void_ref();
        }

        // the name resolves, but to storage in a frame this one cannot reach. inside a closure that is a
        // *capture*: the value is copied into the closure's environment at the creation site, and the body
        // reads the copy. anywhere else - a plain nested `function`, which has no environment - it is an
        // error, because lowering it would load from an alloca belonging to a different llvm::Function
        AST::ExprNode *captured_read = nullptr;

        if (found.crossed_function_boundary()) {
            if (payload.context.current_closure() == nullptr) {
                // a file-scope declaration is one frame out like any other - its storage is a local of
                // the implicit entry point - but saying "an enclosing function" about it names a
                // function the source does not contain, so it gets its own phrasing
                payload.collector.collect_issue<AST::Issue::GenericError>(
                    payload.context.code_ref(var_token),
                    found.declared_at_file_scope
                        ? fmt::format(
                            "'{}' is declared at file scope, which is the implicit entry point's own "
                            "frame - a function body cannot reach it. Pass it as a parameter, or write "
                            "a closure.",
                            var_token.value()
                        )
                        : fmt::format(
                            "'{}' is declared in an enclosing function. A plain nested function captures "
                            "nothing - pass it as a parameter, or write a closure.",
                            var_token.value()
                        )
                );
                cursor.skip();
                return AST::make_void_ref();
            }

            captured_read =
                Parser::capture_variable(payload, found.decl, var_token, found.boundaries_crossed);

            if (captured_read == nullptr) {
                // still consume `$this->hits` so the capture refusal is the only diagnostic
                cursor.skip();
                auto &varnode = payload.context.emplace_node<AST::VarNode>(found.decl, var_token);
                return Parser::parse_postfix_chain(
                    payload,
                    AST::make_ref(payload.context.emplace_node<AST::VarRefNode>(&varnode))
                );
            }
        }

        auto vardecl = found.decl;

        cursor.skip(); // skip the variable name

        // the base is either the variable itself, or the read of the environment's copy of it
        AST::NodeReference current_ref = AST::make_void_ref();

        if (captured_read != nullptr) {
            current_ref = AST::make_ref(captured_read);
        }
        else {
            auto &varnode = payload.context.emplace_node<AST::VarNode>(vardecl, var_token);
            current_ref = AST::make_ref(payload.context.emplace_node<AST::VarRefNode>(&varnode));
        }

        // wrap the base in a MemberAccessNode for each `->member` in the chain
        current_ref = Parser::parse_postfix_chain(payload, current_ref);
        if (!current_ref.has()) {
            return AST::make_void_ref();
        }

        // `$f(...)` - a call through a callable *value*. only a `(` directly after the chain can mean
        // this: a place expression is never followed by one otherwise, so there is nothing to
        // disambiguate against and no need to snapshot
        if (!is_creating_ptr && cursor.is_type(Token::Type::t_open_paren)) {
            auto *callee = current_ref.unsafe_ptr<AST::ExprNode>();

            if (auto *call = Parser::parse_indirect_call(payload, callee, var_token)) {
                return Parser::parse_postfix_chain(payload, AST::make_ref(*call));
            }

            return AST::make_void_ref();
        }

        if (is_creating_ptr) {
            // `&` applies to whatever the postfix chain produced, so `&$s->field` works and is
            // not an assert: taking the address of a VarRefNode that has already been replaced
            // with a MemberAccessNode is the wrong node to ask about
            auto *target = current_ref.unsafe_ptr<AST::ExprNode>();
            if (!AST::is_place_expression(*target)) {
                payload.collector.collect_issue<AST::Issue::AddressOfTemporary>(
                    payload.context.code_ref(var_token),
                    "Cannot take the address of an expression that has no storage"
                );
                return AST::make_void_ref();
            }

            // `&$a[]` borrows the slot an append just grew, to be filled field by field - it does
            // not read what is in it. IndexExprNode::bind_slot is the one writer
            if (target->get_node_type() == AST::NodeType::n_expr_index) {
                static_cast<AST::IndexExprNode *>(target)->bind_slot();
            }

            // **the destination decides.** a `weak<T>` slot, parameter, field or return type is asking for
            // a weak reference, and this `&` is how it is spelled; anything else is asking for an address
            // and gets one, whatever the operand's type happens to be. see AddrOfExprNode's header for why
            // it cannot be keyed on the operand instead - the stdlib's generic accessors are the reason
            const bool weak_wanted = expected_type != nullptr && expected_type->type.is_weak();

            auto &ptr_expr = payload.context.emplace_node<AST::AddrOfExprNode>(target, weak_wanted);
            return AST::make_ref(ptr_expr);
        }

        return current_ref;
    }

    // a closure literal, `function(int32 $a) : int32 { ... }`. a value, so it belongs here rather than
    // in the statement dispatch - `starts_funcdecl` is what keeps a *declaration* out of this arm
    else if (Parser::starts_closure_literal(cursor)) {
        auto *closure = Parser::parse_closure_literal(payload);

        if (closure == nullptr) {
            return AST::make_void_ref();
        }

        return AST::make_ref(*closure);
    }

    // `weak($obj)` and `weak<Foo>($obj)` - the written spelling of what `&$obj` on a class already means.
    // both forms build exactly the node the `&` arm builds, so there is one lowering and one ownership
    // rule for the operation however it was written
    //
    // the explicit type argument is accepted and *checked*, not used: the target is whatever the operand
    // already is, so `weak<Bar>($aFoo)` is a mistake worth naming rather than a coercion. it exists so a
    // reader can say what they mean at a site where the operand's type is not obvious
    //
    // unlike `&`, a non-class operand is an error here rather than falling back to a borrow. `&` has to
    // stay total - it is the address-of operator for every type - but nobody writes `weak(...)` meaning
    // "take an address"
    else if (
        cursor.is_type_sequence(0, { Token::Type::t_weak, Token::Type::t_open_paren }) ||
        cursor.is_type_sequence(0, { Token::Type::t_weak, Token::Type::t_open_angle })
    ) {
        return AST::make_ref(Parser::parse_weak_expr(payload));
    }

    // `strong($w)` - the upgrade back, and the only way to read through a weak reference
    else if (cursor.is_type_sequence(0, { Token::Type::t_strong, Token::Type::t_open_paren })) {
        return AST::make_ref(Parser::parse_strong_expr(payload));
    }

    // `const(E)` - a demand rather than a hint: AST::ConstFolding replaces it with the literal it folded
    // to, and refuses with a location when it could not. written like `weak(...)` and `strong(...)` and
    // parsed through the same parenthesised-operand reader, so the three keyword-call forms have one shape
    else if (Parser::starts_const_expr(cursor)) {
        auto const_token = cursor.current();

        cursor.skip(); // `const`

        // **the destination reaches through the marker.** a `const(...)` becomes the literal it folds to,
        // and the type that literal has to have is the destination's - so the operand is parsed with the
        // same hint it would have been given had the marker not been written. without it `255 + 1` at a
        // `uint8` destination folds as int32 256 and the assignment narrows it to 0, silently, which is
        // precisely the answer AST::const_fold's overflow refusal exists to prevent
        auto *operand = parse_parenthesized_operand(payload, expected_type);

        if (operand == nullptr) {
            return AST::make_void_ref();
        }

        return AST::make_ref(&payload.context.emplace_node<AST::ConstExprNode>(const_token, operand));
    }

    // an explicit pointer cast, `ptr<uint8>($ints:$)` or `int32&($p:$)`. it reinterprets an
    // address as pointing at a different type, so its argument is almost always a `:$`
    // expression
    //
    // `ptr` always starts one; a plain identifier only does when a `&` and a `(` follow, which
    // no other production spells - `Foo(...)` is a constructor call and `Foo &$x` a declaration
    else if (
        cursor.is_type_sequence(0, { Token::Type::t_ptr, Token::Type::t_open_angle }) ||
        cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_ref, Token::Type::t_open_paren }) ||
        cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_and, Token::Type::t_open_paren })
    ) {
        auto cast_token = cursor.current();

        auto *cast_type = Parser::parse_type(payload);
        if (cast_type == nullptr) {
            return AST::make_void_ref();
        }

        if (!cast_type->type.is_pointer()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cast_token),
                "Only a pointer type can be written as a cast"
            );
            return AST::make_void_ref();
        }

        auto *inner = parse_parenthesized_operand(payload, cast_type);
        if (inner == nullptr) {
            return AST::make_void_ref();
        }

        auto &cast = payload.context.emplace_node<AST::TypeCastNode>(cast_type->type, inner, false, cast_token);
        cast.written_to = cast_type;
        return Parser::parse_postfix_chain(payload, AST::make_ref(cast));
    }

    // `self::MAX` - a constant of the type this expression is written inside.
    // `self::$n` is a static property: peek `$` and leave it for try_parse_static_property.
    //
    // a soft keyword, the precedent being `constructor` and `type` in a struct body: `self` is an ordinary
    // identifier to the lexer, and it is recognised here by value. It has to be claimed *before* the
    // namespace walk below, because NamespaceManager::retrieve creates what it does not find - a namespace
    // literally called `self` would be minted and then never resolve to anything.
    //
    // which type it means is not decided here: AST::FunctionBodyScope deliberately carries no self type, so
    // a method body has no way back to its owner at parse time. The expander answers it from the enclosing
    // declaration instead
    if (cursor.is_type(Token::Type::t_identifier) && cursor.current().value() == "self"
        && cursor.peek_is_type(1, Token::Type::t_namespace_sep)
        && !cursor.peek_is_type(2, Token::Type::t_varname)) {
        const auto self_token = cursor.current();
        cursor.skip(2); // `self` and the `::`

        if (!cursor.is_type(Token::Type::t_identifier)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(self_token),
                "'self::' names a constant of the type it is written inside - write `self::NAME`."
            );
            cursor.try_skip_to_next_statement();
            return AST::make_void_ref();
        }

        auto &const_ref = payload.context.emplace_node<AST::ConstRefExprNode>(
            cursor.current(),
            payload.context.current_namespace,
            /*is_qualified=*/true
        );
        const_ref.is_self_qualified = true;
        cursor.skip();

        return Parser::parse_postfix_chain(payload, AST::make_ref(const_ref));
    }

    // **a static call, `Type::f(...)` / `Type::CONST`, and a static property, `Type::$x`** - claimed
    // before the namespace walk below: parse_namespace mints what it does not find, so by the time
    // it has consumed `Point::` there is a namespace called `Point` and the type is out of reach.
    // a `$name` after the `::` matches no arm in parse_operand
    const auto before_static = cursor.snapshot();

    // a law filed under its target, `halve::below($x)`, in a proof
    if (auto *law_call = Parser::try_parse_filed_law_call(payload)) {
        return AST::make_ref(*law_call);
    }

    if (cursor.snapshot().index != before_static.index) {
        cursor.try_skip_to_next_statement();
        return AST::make_void_ref();
    }

    if (auto *static_call = Parser::try_parse_static_call(payload)) {
        return Parser::parse_postfix_chain(payload, AST::make_ref(static_call));
    }

    // committed (`S::nope(1)`), already reported. leftover `+ 2` is not a new statement
    if (cursor.snapshot().index != before_static.index) {
        cursor.try_skip_to_next_statement();
        return AST::make_void_ref();
    }

    if (auto *static_property = Parser::try_parse_static_property(payload)) {
        return Parser::parse_postfix_chain(payload, AST::make_ref(*static_property));
    }

    // there might be a namespace used
    // like
    //   std::math::sin(1.0)
    //   std::math::PI
    //   std::math::$foo
    const AST::Namespace *ast_namespace = nullptr;
    if (cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_namespace_sep })) {
        auto ns_node = parse_namespace(payload);
        assert(ns_node != nullptr && "expected a namespace node");
        ast_namespace = ns_node->ast_namespace;
    }

    // potential function call - `name(...)` or, with explicit type arguments, `name<...>(...)`
    //
    // `name<` is only a call if a `(` follows the type argument list. a bare identifier can be a
    // comparison operand - a compile-time constant is one - so `LIMIT < $n` would otherwise be
    // read as a call to `LIMIT<$n>`. parse_funccall speculates for us and hands the tokens back
    // untouched when it declines
    const AST::TypeParamDecl *bare_type_param = nullptr;
    if (ast_namespace == nullptr && cursor.is_type(Token::Type::t_identifier)) {
        bare_type_param = payload.context.find_type_param(cursor.current().value());
    }

    if (
        (bare_type_param == nullptr || !bare_type_param->is_value_param())
        && (
            cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_open_paren }) ||
            cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_open_angle })
        )
    ) {
        bool is_call = false;
        Parser::CallLookup lookup;

        // `T(...)` where T is a type parameter: constructing that type, not looking up a function
        // named T. only the bare `T(` spelling - `T<...>(` is a generic application, which a type
        // parameter is not. a qualified name is never a type parameter. a value parameter is a
        // compile-time integer: `N(...)` is postfix on GenericValueExprNode, not a constructor
        if (bare_type_param != nullptr
            && cursor.is_type_sequence(0, { Token::Type::t_identifier, Token::Type::t_open_paren })) {
            lookup.constructed_type = AST::ValueType::make_type_param(bare_type_param);
        }

        auto fcall = parse_funccall(payload, ast_namespace, &is_call, lookup);

        if (fcall != nullptr) {
            // **and then the suffixes**, which every other operand producer in this function already does.
            // without it a `->` after a free call was `Unexpected token '->'` - not a decision about
            // reading a member off a call result, just the one arm that forgot to continue the chain
            return Parser::parse_postfix_chain(payload, AST::make_ref(*fcall));
        }

        // committed to a call and it did not parse - the diagnostic is already collected
        if (is_call) {
            return AST::make_void_ref();
        }

        // not a call after all - fall through and read the identifier as an operand in its own right
    }

    // a bare identifier that is not a call names a **compile-time constant**: `MAX`, `std::math::PI`,
    // `buffer::MAX`. It is the one operand shape whose meaning cannot be settled here - a constant's name is
    // published by the declaration pass, which runs over every file, and a use site written above the
    // declaration or in another module is the ordinary case rather than the exception. So the node records
    // the name and where to look for it, and AST::ConstantExpander replaces it with a clone of the
    // constant's value - or reports an unknown constant, at this token
    //
    // a value parameter in the same position is the sibling: `return N;` inside
    // `struct sized<const usize N>`. claimed ahead of the constant, because the parameter is in
    // scope and a constant of the same name would be a different thing
    if (cursor.is_type(Token::Type::t_identifier)) {
        if (ast_namespace == nullptr) {
            if (const AST::TypeParamDecl *param = payload.context.find_type_param(cursor.current().value())) {
                if (param->is_value_param()) {
                    auto &value = payload.context.emplace_node<AST::GenericValueExprNode>(
                        cursor.current(),
                        param
                    );
                    cursor.skip();
                    return Parser::parse_postfix_chain(payload, AST::make_ref(value));
                }
            }
        }

        const AST::Namespace *lookup = ast_namespace != nullptr
            ? ast_namespace
            : payload.context.current_namespace;
        bool qualified = ast_namespace != nullptr;
        std::string imported_name;

        if (!qualified) {
            if (AST::apply_item_import(
                AST::file_of(payload.context),
                payload.collector,
                cursor.current().value(),
                lookup,
                imported_name
            )) {
                qualified = true;
            }
        }

        auto &const_ref = payload.context.emplace_node<AST::ConstRefExprNode>(
            cursor.current(),
            lookup,
            qualified
        );
        const_ref.imported_name = std::move(imported_name);

        cursor.skip();

        return Parser::parse_postfix_chain(payload, AST::make_ref(const_ref));
    }

    // `&` reached here means it was not followed by a variable name, so there is no storage to
    // take the address of - `&5` and `&get()` are the two ways to spell that. reported with the
    // same message the place check further up uses, rather than falling into the catch-all
    // (`&5` and `&get()` have no storage)
    if (cursor.is_type(Token::Type::t_ref) || cursor.is_type(Token::Type::t_and)) {
        payload.collector.collect_issue<AST::Issue::AddressOfTemporary>(
            payload.context.code_ref(cursor.current()),
            "Cannot take the address of an expression that has no storage"
        );
        cursor.try_skip_to_next_statement();
        return AST::make_void_ref();
    }

    // nothing in the grammar starts an operand with this token. an assert here aborted the whole
    // compiler with no location and no message the user could act on - and in a release build,
    // where the assert is compiled out, it fell off the end of a function that has to return
    payload.collect_unexpected_token(Token::Type::t_varname);
    cursor.try_skip_to_next_statement();
    return AST::make_void_ref();
}

// **the two operand positions share this**: declared suffix operators (`1m`) first, then
// postfix (`as`, `instanceof`, `->`). postfix after suffix is what makes `1m as T` and
// `7 as T` the same wrap. a variable already went through the postfix chain; wrapping
// again is a no-op
const AST::NodeReference parse_operand(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    return with_postfix(
        payload,
        parse_suffix_operator_chain(payload, parse_expr_node(payload, expected_type))
    );
}

// parse an operand appearing in prefix position, consuming any leading unary
// '-' / '+' operators and wrapping negations in a UnaryExprNode. unary '+' is
// a no-op and returns the operand unchanged
const AST::NodeReference parse_prefix_unary(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto &cursor = payload.cursor;

    // the prefix position: the built-in `-` / `+`, and any symbol a user declared prefix. consumed
    // here rather than in the shunting yard, which has no notion of a one-operand operator - and that
    // placement is also what gives the chapter's "the precedence of unary operators is higher than
    // that of binary operators" for free, since the symbol and its operand are already one operand by
    // the time the yard sees them
    const auto match = operator_match_at(payload, cursor);

    const bool builtin_prefix = match.has()
        && (match.op->type == Token::Type::t_op_sub || match.op->type == Token::Type::t_op_add
            || match.op->is_prefix_only());
    const bool declared_prefix = match.has() && match.op->has_fixity(AST::OpFixity::t_prefix);

    if (builtin_prefix || declared_prefix) {
        auto op_token = cursor.current();
        cursor.skip(match.token_count);

        // recurse so chained prefixes like `- -$x` and `!!-$x` resolve right to left
        auto operand = parse_prefix_unary(payload, expected_type);
        if (!operand.has()) {
            return AST::make_void_ref();
        }

        auto *operand_expr = operand.unsafe_ptr<AST::ExprNode>();

        // **which meaning applies is decided here, not at the symbol** - it takes the operand's type,
        // and that is not known until the operand has been parsed. so a declared `operator -(Point)`
        // does not stop `-$x` over an int32 from being an ordinary negation
        if (declared_prefix
            && !AST::unary_has_builtin_meaning(match.op, AST::parse_time_operand(operand_expr))) {

            auto *call = Parser::build_operator_call(
                payload,
                *match.op,
                AST::OpFixity::t_prefix,
                op_token,
                {operand_expr}
            );

            if (call == nullptr) {
                return AST::make_void_ref();
            }

            return Parser::parse_postfix_chain(payload, AST::make_ref(*call));
        }

        // unary plus carries no semantics
        if (match.op->type == Token::Type::t_op_add) {
            return operand;
        }

        auto &unary = payload.context.emplace_node<AST::UnaryExprNode>(op_token, operand_expr);
        return with_postfix(payload, AST::make_ref(unary));
    }

    // `(int32 $a) => $a + 1` - asked before grouping, which otherwise consumes the `(`
    if (Parser::starts_arrow_closure(cursor)) {
        auto *closure = Parser::parse_arrow_closure(payload, expected_type);

        if (closure == nullptr) {
            return AST::make_void_ref();
        }

        return with_postfix(payload, AST::make_ref(*closure));
    }

    // a grouped subexpression. postfix (`as`, `instanceof`, `->`) is applied after the
    // close paren. dest does not enter: `($h / 2) as float64` used to dest-type `2`
    // as float64. a lone `(2)` is dest-typed by parse_expr_ref after postfix.
    // grouping is an operand, not a shunting-yard operator: putting `(` on the
    // operator stack stopped the collection loop at `as` while the outer `(` was
    // still open. `const(...)` still forwards dest, through parse_parenthesized_operand
    if (cursor.is_type(Token::Type::t_open_paren)) {
        cursor.skip();
        auto inner = Parser::parse_expr_ref(payload, nullptr);
        if (!cursor.is_type(Token::Type::t_close_paren)) {
            payload.collect_unexpected_token(Token::Type::t_close_paren);
            return inner.has() ? with_postfix(payload, inner) : AST::make_void_ref();
        }
        cursor.skip();
        return with_postfix(payload, inner);
    }

    return parse_operand(payload, expected_type);
}

// an aggregate, so it is appended with `push_back({...})` rather than `emplace_back(a, b)`: the
// two-argument emplace needs C++20 parenthesized aggregate initialization (P0960), which AppleClang
// does not implement. the braced temporary costs a copy of two words - do not "fix" it back
struct ExprPart
{
    // val node
    const AST::NodeReference node;
    // operator node
    AST::OperatorNode *opnode;
};

// dest-type a collected untyped literal once a reconciling infix is known.
// parse_expr_parts cannot dest-type the first operand up front: grouping
// forwards dest, and `(8 >> $n) as float32` would type `8` as float32.
// `float $b = 2 * 3.14` still dest-types `2` here, when `*` is collected
bool dest_type_collected_literal(Parser::Payload &payload, std::vector<ExprPart> &expr_parts, AST::TypeNode *expected_type)
{
    if (expected_type == nullptr || expr_parts.empty() || expr_parts.back().opnode != nullptr) {
        return true;
    }

    AST::ExprNode *prev = expr_parts.back().node.unsafe_ptr<AST::ExprNode>();
    if (prev == nullptr || !AST::is_untyped_literal(prev)) {
        return true;
    }

    const AST::NodeReference typed = apply_literal_typing_if_wanted(payload, prev, expected_type);
    if (!typed.has()) {
        return false;
    }

    expr_parts.pop_back();
    expr_parts.push_back({typed, nullptr});
    return true;
}

#define O1Prec part.opnode->op->precedence
#define O2Prec operator_stack.top()->op->precedence

std::vector<ExprPart> shunting_yard(const std::vector<ExprPart> &expr_parts)
{
    auto output = std::vector<ExprPart>();
    auto operator_stack = std::stack<AST::OperatorNode *>();

    for (auto part : expr_parts) {
        // if its a literal, variable etc. (not an operator)
        if (part.opnode == nullptr) {
            output.push_back(part);
        }
        else {
            // grouping is an operand, so a leaked paren is reported at rebuild
            while (
                !operator_stack.empty() &&
                (
                    O2Prec.sequence < O1Prec.sequence ||
                    (
                        O1Prec.sequence == O2Prec.sequence &&
                        O1Prec.assoc == AST::OpAssociativity::left
                    )
                )
            ) {
                output.push_back({AST::make_void_ref(), operator_stack.top()});
                operator_stack.pop();
            }

            operator_stack.push(part.opnode);
        }
    }

    while (!operator_stack.empty()) {
        output.push_back({AST::make_void_ref(), operator_stack.top()});
        operator_stack.pop();
    }

    return output;
}

const AST::NodeReference parse_expr_parts(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    auto &cursor = payload.cursor;

    // **`guard` is not an expression, and is deliberately not an `is_expr_token` either.** so the loop
    // below never enters and the single-part reporter at the end would say "this expression could not
    // be read as a single value", which describes the shape and not the mistake. reported here instead,
    // ahead of everything, because this is the one function every value position routes through
    //
    // it is not an expression on purpose: a guard's else arm may hold a bare `return` precisely because
    // AST::scope_always_exits refuses an arm that rejoins, so the arm can never produce a value. an
    // expression form would make that `return` read two ways at once. the statement form is a statement
    // head, claimed by Parser::parse_scope, not here
    if (cursor.is_type(Token::Type::t_guard)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(cursor.current()),
            "'guard' is not an expression - it unwraps as a statement, or as a declaration's "
            "initializer. Write 'guard <value> else { ... }' or 'T $x = guard <value> else { ... }' "
            "and read the name here."
        );
        cursor.try_skip_to_next_statement();
        return AST::make_void_ref();
    }

    if (cursor.is_type(Token::Type::t_try)) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(cursor.current()),
            "'try' stands where 'guard' does: on its own, or as the value of a declaration. "
            "declare the value first, then use it"
        );
        cursor.try_skip_to_next_statement();
        return AST::make_void_ref();
    }

    std::vector<ExprPart> expr_parts;

    auto token = cursor.here();

    while (is_expr_token(payload, cursor)) {
        // grouping is an operand, so a close paren always ends this expression - the
        // matching open was consumed by parse_prefix_unary, which is waiting for this token
        if (cursor.is_type(Token::Type::t_close_paren)) {
            break;
        }

        // try to parse an operator. a *sequence* lookup, not a single-token one: a declared symbol may
        // be spelled out of several ordinary tokens (`!!`, `<=>`), and the lexer knows nothing about
        // any of them
        const auto match = operator_match_at(payload, cursor);
        const AST::Operator *op = match.op;

        // a '-' or '+' in operand position is a prefix unary operator, not a
        // binary one. detect it and parse the operand it applies to, otherwise
        // the shunting yard would hand parse_binary_expr a null lhs and crash
        // a grouped `(...)` is one operand, so a close paren never sits in `expr_parts`.
        // after a group the last part is the inner expression and the next token is infix
        bool expects_operand = expr_parts.empty() || expr_parts.back().opnode != nullptr;

        // dest is the expression's result, not every operand's. a shift's count is
        // AST::binary_reconciles_operands. a first plain operand is dest-typed when a
        // reconciling infix is collected, or by parse_expr_ref if the expression is
        // just that literal. grouping does not take dest: `as` is postfix on the
        // group. prefix still takes dest. `*` still wants the hint so
        // `float $b = $a * 3.14` dest-types the literal
        AST::TypeNode *operand_hint = expected_type;
        if (!expr_parts.empty()
            && expr_parts.back().opnode != nullptr
            && !AST::binary_reconciles_operands(expr_parts.back().opnode->op)) {
            operand_hint = nullptr;
        }

        // ...and the same is true of any symbol declared in *prefix* position. without this arm a word
        // operator in operand position - the plain call `avg(1.0, 2.0)`, where `avg` is also declared
        // infix - would be read as an operator with nothing on its left
        if (op != nullptr && expects_operand &&
            (op->type == Token::Type::t_op_sub || op->type == Token::Type::t_op_add
                || op->type == Token::Type::t_open_paren
                || op->is_prefix_only() || op->has_fixity(AST::OpFixity::t_prefix)))
        {
            // `(` is grouping, parsed by parse_prefix_unary, not a yard operator. without
            // this arm it fell through to parse_operand, which never opens a group
            auto node = parse_prefix_unary(payload, operand_hint);
            if (!node.has()) {
                return AST::make_void_ref();
            }
            expr_parts.push_back({node, nullptr});
            continue;
        }

        // an infix operator, or nothing. a custom prefix/suffix (`500mm`) falls through as an operand.
        // a custom word in operand position (`avg(1.0, 2.0)`) does too. `!` has no infix meaning.
        // grouping parens are operands: `((e) as T)` must not stop at `as` with the outer `(` on the stack
        const bool grouping_paren = op != nullptr
            && (op->type == Token::Type::t_open_paren || op->type == Token::Type::t_close_paren);

        const bool usable_here = op != nullptr && !op->is_prefix_only() && !grouping_paren
            && (!op->is_custom() || (op->has_fixity(AST::OpFixity::t_infix) && !expects_operand));

        if (usable_here) {
            if (AST::binary_reconciles_operands(op)
                && !dest_type_collected_literal(payload, expr_parts, expected_type)) {
                return AST::make_void_ref();
            }

            auto &opnode = payload.context.emplace_node<AST::OperatorNode>(cursor.current(), op);

            cursor.skip(match.token_count);
            expr_parts.push_back({AST::make_void_ref(), &opnode});

            continue;
        }

        // **two operands with nothing joining them**, `echo 1 2`. caught here, where the cursor still
        // says where the second one starts. falling through to a `node_stack.size() == 1`
        // assert at the bottom of this function would take the compiler down instead of reporting
        //
        // the array literal production widened the ways to arrive here, because a `[` that no postfix
        // chain claimed now parses as one operand rather than being an unexpected token - `5[0]` and
        // `[1, 2][0]` reach it, and they are the whole of what is left. a *call* runs the chain, whose
        // bracket arm now indexes it: a call result can be given storage, and only a
        // genuinely addressless base is still refused there. so this needs to be a diagnostic before it
        // is anything else
        if (!expr_parts.empty() && expr_parts.back().opnode == nullptr) {
            const bool looks_like_indexing = cursor.is_type(Token::Type::t_open_bracket);

            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(cursor.current()),
                looks_like_indexing
                    ? "only a place can be indexed - a variable, a field or an element. Bind this "
                      "expression to a name first, then index that."
                    : fmt::format(
                        "unexpected '{}' - two expressions with no operator between them.",
                        cursor.current().value()
                    )
            );

            return AST::make_void_ref();
        }

        // a first numeric/bool literal is dest-typed after a reconciling infix, or
        // by parse_expr_ref when the expression is just that literal. grouping does
        // not take dest, so the `8` of `(8 >> $n) as float32` stays untyped.
        // shorthand and `null` still take dest: `.ok(...)` reads its owner from it
        if (expr_parts.empty()
            && (AST::token_is_integer_literal(cursor.current().type())
                || cursor.is_type(Token::Type::t_floating_literal)
                || cursor.is_type(Token::Type::t_bool_literal))) {
            operand_hint = nullptr;
        }

        auto node = parse_operand(payload, operand_hint);

        // if the node is empty
        if (!node.has()) {
            return AST::make_void_ref();
        }

        expr_parts.push_back({node, nullptr});
    }

    // if we have only one part, we can return it directly
    if (expr_parts.size() == 1) {
        // **an operator with nothing to apply**, which the loop above reaches whenever it stops on a
        // token `is_expr_token` declines: `if (` claims the paren as an operator part and the loop
        // then breaks, leaving it alone. an assert here would abort the compiler naming this
        // function - which is how a missing production reads to whoever hit it, `!` having been one
        if (expr_parts[0].opnode != nullptr) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(expr_parts[0].opnode->token_literal),
                fmt::format("'{}' has no operand - an expression was expected after it.", expr_parts[0].opnode->op->spelling)
            );

            return AST::make_void_ref();
        }

        return expr_parts[0].node;
    }

    auto postfix_expr = shunting_yard(expr_parts);

    // build expressions nodes
    std::stack<AST::NodeReference> node_stack;
    for (auto &part : postfix_expr) {
        if (part.opnode != nullptr) {
            // a binary operator needs two operands. writing one where a value belongs -
            // `&($a + $b)`, or a stray leading `*` - would pop an empty stack and take the
            // compiler down with it, so report it as the syntax error it is
            if (node_stack.size() < 2) {
                payload.collector.collect_issue<AST::Issue::UnexpectedToken>(
                    payload.context.code_ref(part.opnode->token_literal),
                    Token::Type::t_unknown,
                    part.opnode->token_literal.type()
                );
                return AST::make_void_ref();
            }

            auto right = node_stack.top();
            node_stack.pop();

            auto left = node_stack.top();
            node_stack.pop();

            // let our binary expresssion parser take over
            // there is not much to parse here but it will handle type casts
            // and other node transformation to ensure echos expression behavior
            auto combined = parse_binary_expr(payload, part.opnode, left, right);

            // it can fail now that a declared operator is resolved in there, and a void ref pushed
            // back onto this stack would be the *next* operator's null left operand - dereferenced
            // one iteration later, with nothing left to say where it came from
            if (!combined.has()) {
                return AST::make_void_ref();
            }

            node_stack.push(combined);
        }
        else {
            node_stack.push(part.node);
        }
    }

    // the operand-after-operand check in the collection loop above is what guarantees this, so a
    // mismatch here is a parser bug rather than a bad program. reported rather than asserted all the
    // same: an assert takes the compiler down with no location at all, which is the worst of the
    // three possible outcomes even when the cause really is ours
    if (node_stack.size() != 1) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(token),
            "this expression could not be read as a single value."
        );
        return AST::make_void_ref();
    }

    // grouping is an operand, so `(7 + 1) as T` already ran postfix inside
    // parse_prefix_unary. this wrap is for a rebuilt binary that postfix did not
    // see, and is a no-op on a node the chain already consumed
    return with_postfix(payload, node_stack.top());
}

const AST::NodeReference Parser::parse_expr_ref(Parser::Payload &payload, AST::TypeNode *expected_type)
{
    const AST::NodeReference expr = parse_expr_parts(payload, expected_type);

    // **the destination, applied once to the finished expression.**
    //
    // every operand above was parsed with the same hint, because a shunting yard cannot know which
    // operator is coming - so a hint that describes the expression's *result* rather than its operands
    // must not be handed down at all. AST::can_type_a_literal is that filter, and `bool` is the case it
    // exists for: without this step `bool $x = 3 < 4;` retyped both operands and compared two bools,
    // and with the filter alone `bool $a = 3;` would have been coerced in silence via icmp ne 0.
    // `bool $a = 1;` is typed here, as `true`; `3` is refused. a shift is the other hole: neither
    // operand is a value of the result type, so parse_expr_parts dest-types a collected literal
    // only after a reconciling infix (AST::binary_reconciles_operands) and drops the hint after
    // `<<` / `>>`. grouping does not take dest, so `(8 >> $n) as float32` and
    // `($h / 2) as float64` type their operands from the operands, then cast.
    //
    // costs nothing for the destinations the operands *were* given: those literals already carry a
    // chosen type, so AST::is_untyped_literal answers false and this does not fire
    if (expected_type == nullptr || !expr.has() || !AST::is_untyped_literal(expr.unsafe_ptr<AST::ExprNode>())) {
        return expr;
    }

    return apply_literal_typing(payload, expr.unsafe_ptr<AST::ExprNode>(), expected_type->type);
}
