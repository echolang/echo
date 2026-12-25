#include "AST/ASTLiteralTyping.h"

#include "AST/ASTArgumentFit.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCast.h"
#include "AST/ASTCollectionLiteral.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTNullability.h"
#include "AST/ASTCodeRef.h"
#include "AST/ASTCollector.h"
#include "AST/ASTFile.h"
#include "AST/ASTIssue.h"
#include "AST/ASTModule.h"
#include "AST/ASTNode.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTOps.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRegion.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/MatchExprNode.h"
#include "AST/ReturnNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <string>

namespace AST
{

    bool token_is_integer_literal(Token::Type type)
    {
        return type == Token::Type::t_integer_literal
            || type == Token::Type::t_hex_literal
            || type == Token::Type::t_binary_literal;
    }

    std::optional<IntegerTokenBits> integer_token_bits(const TokenReference &token)
    {
        if (!token_is_integer_literal(token.type())) {
            return std::nullopt;
        }

        const std::string &written = token.value();
        int base = 10;
        const char *digits = written.c_str();
        bool negative = false;

        if (*digits == '-') {
            negative = true;
            digits++;
        }

        if (token.type() == Token::Type::t_hex_literal) {
            base = 16;
        } else if (token.type() == Token::Type::t_binary_literal) {
            base = 2;
            // `0b` is not a prefix strtoull accepts at base 2
            if (written.size() < 3) {
                return std::nullopt;
            }
            digits = written.c_str() + 2;
            if (*digits == '-') {
                return std::nullopt;
            }
        }

        if (*digits == '\0') {
            return std::nullopt;
        }

        errno = 0;
        char *end = nullptr;
        const unsigned long long parsed = std::strtoull(digits, &end, base);

        if (errno == ERANGE || end == nullptr || *end != '\0') {
            return std::nullopt;
        }

        // a negative whose magnitude does not fit int64 cannot be stored as two's complement bits
        if (negative && parsed > (1ULL << 63)) {
            return std::nullopt;
        }

        IntegerTokenBits value;
        value.magnitude = static_cast<uint64_t>(parsed);
        value.negative = negative && parsed != 0;
        return value;
    }

    uint64_t integer_token_stored_bits(const IntegerTokenBits &value)
    {
        return value.negative ? (0ull - value.magnitude) : value.magnitude;
    }

    // ---------------------------------------------------------------------------
    // the spellings, and the defaults read off them
    // ---------------------------------------------------------------------------

    // trailing zeros off, at least one digit after the dot. the rendering an autocast writes into
    // override_literal_value, kept byte for byte with the parser's rendering
    static std::string trimmed_float_literal(std::string value)
    {
        value.erase(value.find_last_not_of('0') + 1, std::string::npos);

        if (value.back() == '.') {
            value += '0';
        }

        return value;
    }

    // what a decimal spelling names. every integer type fits in __int128; anything longer is out of range
    class DecimalLiteral
    {
    public:
        explicit DecimalLiteral(const std::string &spelling)
        {
            size_t at = 0;

            if (at < spelling.size() && (spelling[at] == '-' || spelling[at] == '+')) {
                _negative = spelling[at] == '-';
                at++;
            }

            while (at < spelling.size() && spelling[at] == '0') {
                at++;
            }

            unsigned __int128 magnitude = 0;
            size_t digits = 0;

            for (; at < spelling.size(); at++) {
                if (spelling[at] < '0' || spelling[at] > '9') {
                    continue;
                }

                if (++digits > 38) {
                    _beyond_any_width = true;
                    break;
                }

                magnitude = magnitude * 10 + static_cast<unsigned>(spelling[at] - '0');
            }

            _value = _negative ? -static_cast<__int128>(magnitude) : static_cast<__int128>(magnitude);
        }

        bool above(uint64_t bound) const { return !_negative && (_beyond_any_width || _value > bound); }
        bool below(int64_t bound) const { return _negative && (_beyond_any_width || _value < bound); }
        bool equals(int64_t value) const { return !_beyond_any_width && _value == value; }

    private:
        bool _negative = false;
        bool _beyond_any_width = false;
        __int128 _value = 0;
    };

    static std::string f64_literal(double value)
    {
        return trimmed_float_literal(std::to_string(value));
    }

    static std::string f32_literal(float value)
    {
        return trimmed_float_literal(std::to_string(value)) + "f";
    }

    // **both bounds, because the sign is part of the token**: the lexer folds a leading `-` into the
    // literal, so `-3000000000` is one spelling, and asking only for the upper bound left it an int32
    // that codegen truncated to 1294967296
    std::optional<ValueTypePrimitive> LiteralIntExprNode::decimal_width(const std::string &spelling)
    {
        const DecimalLiteral value(spelling);

        for (const ValueTypePrimitive width : {
                ValueTypePrimitive::t_int32, ValueTypePrimitive::t_int64, ValueTypePrimitive::t_uint64 }) {
            const IntegerSize size = get_integer_size(width);

            if (!value.below(size.get_max_negative_value()) && !value.above(size.get_max_positive_value())) {
                return width;
            }
        }

        return std::nullopt;
    }

    ValueTypePrimitive LiteralIntExprNode::spelled_width(const TokenReference &token)
    {
        const std::optional<ValueTypePrimitive> width = decimal_width(token.value());

        // a written spelling no type holds is refused by Parser::make_integer_literal before a node is
        // minted, and every other caller mints a small virtual token
        assert(width.has_value() && "an integer literal no integer type holds reached a node");

        return width.value_or(ValueTypePrimitive::t_uint64);
    }

    // ---------------------------------------------------------------------------
    // is this literal's type a default nobody chose
    // ---------------------------------------------------------------------------

    // a number or bool literal, whoever decided its type
    static bool is_literal_primitive(const ExprNode *expr)
    {
        if (expr == nullptr) {
            return false;
        }

        switch (expr->get_node_type()) {
            case NodeType::n_literal_int:
            case NodeType::n_literal_float:
            case NodeType::n_literal_bool:
                return true;

            default:
                return false;
        }
    }

    bool is_untyped_literal(const ExprNode *expr)
    {
        return is_literal_primitive(expr)
            && !static_cast<const LiteralPrimitiveExprNode *>(expr)->type_was_chosen();
    }

    const TokenReference &literal_token_of(const ExprNode *expr)
    {
        assert(expr != nullptr && "asked for the token of a literal that is not there");

        switch (expr->get_node_type()) {
            case NodeType::n_literal_int:
            case NodeType::n_literal_float:
            case NodeType::n_literal_bool:
                return static_cast<const LiteralPrimitiveExprNode *>(expr)->token_literal;

            default:
                assert(false && "asked for the token of an expression that is not a literal");
                return static_cast<const LiteralPrimitiveExprNode *>(expr)->token_literal;
        }
    }

    // ---------------------------------------------------------------------------
    // what a literal becomes at a destination
    // ---------------------------------------------------------------------------

    static LiteralTyping unchanged(ExprNode *node)
    {
        LiteralTyping out;
        out.result = LiteralTyping::Result::t_unchanged;
        out.node = node;
        return out;
    }

    static LiteralTyping typed(ExprNode *node)
    {
        LiteralTyping out;
        out.result = LiteralTyping::Result::t_typed;
        out.node = node;
        return out;
    }

    static LiteralTyping refused(ExprNode *node, LiteralRefusal kind, std::string sentence)
    {
        LiteralTyping out;
        out.result = LiteralTyping::Result::t_refused;
        out.node = node;
        out.refusal_kind = kind;
        out.refusal = std::move(sentence);
        return out;
    }

    // **a bool is not a width, but 0 and 1 are the two values one holds.** Echo converts a *variable*
    // by comparing against zero - `bool $b = $n;` is `icmp ne 0` at runtime, exactly as `int32 $t = $f;`
    // truncates one - but a written literal is a compile-time question. `1` and `0` are what `echo`
    // prints for `true` and `false`; `3` is not either of those, and reading it as `true` would be
    // truthiness. the reverse is refused outright: there is no number `true` means
    static std::string bool_family_refusal(const ValueType &from, const ValueType &to)
    {
        return fmt::format(
            "a literal of type '{}' cannot be written where a '{}' is expected - Echo has no truthiness "
            "in a written literal, so say which of the two you meant",
            from.get_type_desciption(),
            to.get_type_desciption()
        );
    }

    // does this decimal spelling sit inside `type`'s range. the two sentences are the ones the parser has
    // always produced, so the goldens that pin them do not move.
    //
    // `digits` is the value and `written` is what the author typed, and they are two arguments because a
    // radix spelling carries its decimal rendering in the override: an overflow reported as "the literal
    // '511'" about a line that says `0x1FF` names a number nobody wrote
    static std::optional<LiteralTyping> integer_range_refusal(
        ExprNode *node,
        const ValueType &type,
        const std::string &digits,
        const std::string &written
    )
    {
        const DecimalLiteral value(digits);
        const auto size = get_integer_size(type.get_primitive_type());

        if (value.above(size.get_max_positive_value())) {
            return refused(node, LiteralRefusal::t_overflow, fmt::format(
                "The literal '{}' is too large for the integer type '{}'. The maximum value is '{}'.",
                written,
                get_primitive_name(type.get_primitive_type()),
                size.get_max_positive_value()
            ));
        }

        if (value.below(size.get_max_negative_value())) {
            return refused(node, LiteralRefusal::t_underflow, fmt::format(
                "The literal '{}' is too small for the integer type '{}'. The minimum value is '{}'.",
                written,
                get_primitive_name(type.get_primitive_type()),
                size.get_max_negative_value()
            ));
        }

        return std::nullopt;
    }

    static LiteralTyping type_int_literal_at(
        LiteralIntExprNode &node,
        const ValueType &destination,
        NodeCollection &nodes
    )
    {
        const TokenReference token = node.token_literal;

        if (destination.is_floating_type()) {
            auto &casted = nodes.emplace_back<LiteralFloatExprNode>(token, destination.get_primitive_type());

            // seeded with the **effective** value, not the token: a hex or binary spelling carries its
            // decimal rendering in the override, and reading `0xFF` back as a float parses nothing
            casted.override_literal_value.emplace(node.effective_token_literal_value());

            // @TODO a very large integer loses precision as a float and nothing says so yet
            if (destination.get_primitive_type() == ValueTypePrimitive::t_float32) {
                casted.override_literal_value.emplace(f32_literal(casted.float_value()));
            }
            else {
                casted.override_literal_value.emplace(f64_literal(casted.double_value()));
            }

            return typed(&casted);
        }

        if (destination.is_integer_type()) {
            const DecimalLiteral value(node.effective_token_literal_value());

            if (destination.is_unsigned_integer() && value.below(0)) {
                return refused(&node, LiteralRefusal::t_invalid_conversion, fmt::format(
                    "The integer literal '{}' cannot be implicitly converted to an unsigned integer "
                    "because it is negative.",
                    node.effective_token_literal_value()
                ));
            }

            if (auto out_of_range = integer_range_refusal(
                &node,
                destination,
                node.effective_token_literal_value(),
                token.value()
            )) {
                return *out_of_range;
            }

            auto &casted = nodes.emplace_back<LiteralIntExprNode>(token, destination.get_primitive_type());
            casted.override_literal_value = node.override_literal_value;

            return typed(&casted);
        }

        if (destination.is_boolean_type()) {
            const DecimalLiteral value(node.effective_token_literal_value());

            if (value.equals(0) || value.equals(1)) {
                auto &casted = nodes.emplace_back<LiteralBoolExprNode>(token);
                casted.override_literal_value.emplace(value.equals(1) ? "true" : "false");
                casted.expected_primitive_type = ValueTypePrimitive::t_bool;

                return typed(&casted);
            }

            return refused(&node, LiteralRefusal::t_invalid_conversion, bool_family_refusal(node.result_type(), destination));
        }

        return refused(&node, LiteralRefusal::t_invalid_conversion, fmt::format(
            "The integer literal '{}' cannot be implicitly converted to the expected type '{}'.",
            node.effective_token_literal_value(),
            destination.get_type_desciption()
        ));
    }

    static LiteralTyping type_float_literal_at(
        LiteralFloatExprNode &node,
        const ValueType &destination,
        NodeCollection &nodes
    )
    {
        const TokenReference token = node.token_literal;

        if (destination.is_floating_type()) {
            // the value survives either way - a narrowing only loses precision, which is a warning and
            // not a refusal, so the node is minted before the check rather than after it
            auto &casted = nodes.emplace_back<LiteralFloatExprNode>(token, destination.get_primitive_type());
            LiteralTyping out = typed(&casted);

            if (node.result_type().will_fit_into(destination) == false) {
                const double as_double = std::stod(node.get_fvalue_string());
                const float as_float = (float) as_double;

                // no warning where the round trip is exact - there is no point telling somebody that
                // 1.0 is still 1.0 in 32 bits
                if (as_double != (double) as_float) {
                    out.warning = fmt::format(
                        "The literal '{}' is stored in 32bit float which will result in the effective value {}",
                        node.get_fvalue_string(),
                        as_float
                    );

                    casted.override_literal_value.emplace(f32_literal(as_float));
                }
                else {
                    casted.override_literal_value.emplace(node.get_fvalue_string() + "f");
                }
            }

            // a float64 destination takes the value without the `f` suffix, if the spelling carried one
            if (destination.get_primitive_type() == ValueTypePrimitive::t_float64
                && node.effective_token_literal_value().back() == 'f') {
                casted.override_literal_value.emplace(node.get_fvalue_string());
            }

            return out;
        }

        if (destination.is_integer_type()) {
            const std::string spelling = node.get_fvalue_string();
            const double as_double = std::stod(spelling);

            // a non-zero decimal is an error rather than a warning: the author wrote a value this
            // destination cannot hold, and truncating it silently is the whole of B37
            if (as_double != (double) (long long) as_double) {
                return refused(&node, LiteralRefusal::t_invalid_conversion, fmt::format(
                    "The floating point number literal '{}' cannot be implicitly converted to an integer "
                    "type due to non zero decimal values.",
                    spelling
                ));
            }

            const std::string digits = spelling.substr(0, spelling.find('.'));

            if (auto out_of_range = integer_range_refusal(&node, destination, digits, digits)) {
                return *out_of_range;
            }

            auto &casted = nodes.emplace_back<LiteralIntExprNode>(token, destination.get_primitive_type());
            casted.override_literal_value.emplace(digits);

            return typed(&casted);
        }

        if (destination.is_boolean_type()) {
            return refused(&node, LiteralRefusal::t_invalid_conversion, bool_family_refusal(node.result_type(), destination));
        }

        return refused(&node, LiteralRefusal::t_invalid_conversion, fmt::format(
            "The floating point number literal '{}' cannot be implicitly converted to the expected type '{}'.",
            node.get_fvalue_string(),
            destination.get_type_desciption()
        ));
    }

    static LiteralTyping type_bool_literal_at(LiteralBoolExprNode &node, const ValueType &destination)
    {
        if (destination.is_boolean_type()) {
            return unchanged(&node);
        }

        // the mirror of the arm above, and refused for its reason: `int32 $k = true;` names no number
        return refused(&node, LiteralRefusal::t_invalid_conversion, bool_family_refusal(node.result_type(), destination));
    }

    LiteralTyping type_literal_at(ExprNode *literal, const ValueType &destination, NodeCollection &nodes)
    {
        if (literal == nullptr) {
            return unchanged(literal);
        }

        // **deliberately not AST::can_type_a_literal.** that one is the parse-time operand hint,
        // and the two differ by `bool` and by this peel. a wrapped `T?` is a layout, so without
        // it `int64? $x = 42` stays int32; handing `int64?` down would retype the `3` and `4`
        // of `int64? $x = 3 < 4`
        if (destination.is_wrapped_optional()) {
            return type_literal_at(literal, destination.optional_payload(), nodes);
        }

        if (!destination.is_primitive() || destination.is_void()) {
            return unchanged(literal);
        }

        switch (literal->get_node_type()) {
            case NodeType::n_literal_int:
                return type_int_literal_at(static_cast<LiteralIntExprNode &>(*literal), destination, nodes);

            case NodeType::n_literal_float:
                return type_float_literal_at(static_cast<LiteralFloatExprNode &>(*literal), destination, nodes);

            case NodeType::n_literal_bool:
                return type_bool_literal_at(static_cast<LiteralBoolExprNode &>(*literal), destination);

            default:
                return unchanged(literal);
        }
    }

    // ---------------------------------------------------------------------------
    // reporting, for the four askers that all hold a collector
    // ---------------------------------------------------------------------------

    CodeRef code_ref_at_literal(const CodeRef &within, const ExprNode *literal)
    {
        return CodeRef { within.module, literal_token_of(literal).make_slice() };
    }

    void report_literal_refusal(
        Collector &collector,
        const CodeRef &at,
        LiteralRefusal kind,
        const std::string &sentence
    )
    {
        switch (kind) {
            case LiteralRefusal::t_overflow:
                collector.collect_issue<Issue::IntegerOverflow>(at, sentence);
                break;

            case LiteralRefusal::t_underflow:
                collector.collect_issue<Issue::IntegerUnderflow>(at, sentence);
                break;

            case LiteralRefusal::t_invalid_conversion:
                collector.collect_issue<Issue::InvalidTypeConversion>(at, sentence);
                break;
        }
    }

    void report_literal_refusal(Collector &collector, const CodeRef &at, const LiteralTyping &typing)
    {
        assert(typing.result == LiteralTyping::Result::t_refused
            && "reporting a literal that was not refused");

        report_literal_refusal(collector, at, typing.refusal_kind, typing.refusal);
    }

    void report_literal_warning(
        Collector &collector,
        const CodeRef &at,
        const std::optional<std::string> &warning
    )
    {
        if (!warning.has_value()) {
            return;
        }

        collector.collect_issue<Issue::LossOfPrecision>(at, *warning);
    }

    void report_literal_warning(Collector &collector, const CodeRef &at, const LiteralTyping &typing)
    {
        report_literal_warning(collector, at, typing.warning);
    }

    // ---------------------------------------------------------------------------
    // what two operands of one binary expression agree on
    // ---------------------------------------------------------------------------

    bool same_numeric_family(const ValueType &a, const ValueType &b)
    {
        return (a.is_integer_type() && b.is_integer_type())
            || (a.is_floating_type() && b.is_floating_type());
    }

    // would reconciling `typed` into `common` reinterpret the value rather than widen it - the
    // same-width signedness flip that made `uint32 $u; $u / 2` read as a negative number
    static bool reinterprets(const ValueType &typed_side, const ValueType &common)
    {
        if (!typed_side.is_integer_type() || !common.is_integer_type()) {
            return false;
        }

        if (typed_side.get_primitive_type() == common.get_primitive_type()) {
            return false;
        }

        const size_t typed_size = get_primitive_size(typed_side.get_primitive_type());
        const size_t common_size = get_primitive_size(common.get_primitive_type());

        // a same-width signedness flip rereads the bits; a narrowing drops high ones.
        // widening is neither - `uint8 $u + 256` is int32 arithmetic and value-preserving
        if (common_size < typed_size) {
            return true;
        }

        return common_size == typed_size
            && typed_side.is_signed_integer() != common.is_signed_integer();
    }

    BinaryReconciliation reconcile_binary_operands(
        const Operator *op,
        ExprNode *lhs,
        ExprNode *rhs,
        NodeCollection &nodes
    )
    {
        BinaryReconciliation out;
        out.lhs = lhs;
        out.rhs = rhs;

        if (lhs == nullptr || rhs == nullptr) {
            return out;
        }

        // a shift's right operand is a *count* and not a second value, so there is nothing to reconcile
        if (!binary_reconciles_operands(op)) {
            return out;
        }

        // a borrow of a number is a number once it is read. PointerAdjuster peels it later; asked
        // here so `$i == 0` over a range element (`const usize&`) retypes the literal instead of
        // reaching codegen as i64 vs i32. a `ptr<T>` is nullable and is an address, not a width -
        // leave it, so `$p + n` and `$p:$ + n` stay pointer arithmetic
        const auto operand_type = [](const ExprNode &expr) {
            const ValueType raw = expr.result_type();

            if (raw.is_pointer() && !raw.is_nullable()) {
                return value_type_of(raw);
            }

            return raw;
        };

        const ValueType left = operand_type(*lhs);
        const ValueType right = operand_type(*rhs);

        const bool left_defers = is_untyped_literal(lhs);
        const bool right_defers = is_untyped_literal(rhs);

        // **the literal has no opinion.** exactly one side defers and both are the same kind of number,
        // so the typed side is the answer and the literal is retyped rather than the variable cast
        if (left_defers != right_defers && same_numeric_family(left, right)) {
            ExprNode *literal = left_defers ? lhs : rhs;
            const ValueType &decided = left_defers ? right : left;

            const LiteralTyping typing = type_literal_at(literal, decided, nodes);

            if (typing.result == LiteralTyping::Result::t_typed) {
                (left_defers ? out.lhs : out.rhs) = typing.node;
                out.result = BinaryReconciliation::Result::t_reconciled;
                out.warning = typing.warning;
                out.warned_operand = typing.node;

                return out;
            }

            // it did not fit. fall through to the ordinary reconciliation, which is right whenever it
            // only *widens* the typed side - `int32 $n + 3000000000` is int64 arithmetic and always was
            const auto common = common_numeric_type(left, right);

            if (common.has_value() && reinterprets(decided, *common)) {
                out.result = BinaryReconciliation::Result::t_refused;
                out.refusal_kind = LiteralRefusal::t_invalid_conversion;
                out.refused_operand = static_cast<LiteralPrimitiveExprNode *>(literal);
                out.refusal = fmt::format(
                    "the literal '{}' does not fit a '{}', and reconciling the two would read that "
                    "operand as a '{}' instead - write the conversion if that is what you meant",
                    out.refused_operand->effective_token_literal_value(),
                    decided.get_type_desciption(),
                    common->get_type_desciption()
                );

                return out;
            }
        }

        const auto common = common_numeric_type(left, right);

        if (!common.has_value()) {
            return out;
        }

        // exactly one side differs: the common type is always one of the two
        const bool left_loses = left.get_primitive_type() != common->get_primitive_type();
        ExprNode *loser = left_loses ? lhs : rhs;

        // **a literal is still retyped rather than cast, even where it did not decide the answer.** the
        // step above is about which side the answer comes *from*; this is about how the other side gets
        // there, and a literal gets there by being written at the type instead of converted to it. that is
        // what keeps `2 * 3.14f` two float32 literals rather than a cast around an int32 one - and it is
        // the one thing the parser's destination typing did that AST::OperatorRewriter's copy never could
        if (is_literal_primitive(loser)) {
            const LiteralTyping typing = type_literal_at(loser, *common, nodes);

            if (typing.result == LiteralTyping::Result::t_refused) {
                out.result = BinaryReconciliation::Result::t_refused;
                out.refusal_kind = typing.refusal_kind;
                out.refused_operand = static_cast<LiteralPrimitiveExprNode *>(loser);
                out.refusal = typing.refusal;

                return out;
            }

            (left_loses ? out.lhs : out.rhs) = typing.node;
            out.result = BinaryReconciliation::Result::t_reconciled;
            out.warning = typing.warning;
            out.warned_operand = typing.node;

            return out;
        }

        // a borrow of a number takes the same cast a value does. PointerAdjuster peels the operand
        (left_loses ? out.lhs : out.rhs) = &nodes.emplace_back<TypeCastNode>(*common, loser, true);

        out.result = BinaryReconciliation::Result::t_reconciled;

        return out;
    }

    void report_binary_reconciliation(
        Collector &collector,
        const Module *module,
        const BinaryReconciliation &reconciled
    )
    {
        const auto at = [&](const ExprNode *literal) {
            return CodeRef { module, literal_token_of(literal).make_slice() };
        };

        if (reconciled.warning.has_value()) {
            report_literal_warning(collector, at(reconciled.warned_operand), reconciled.warning);
        }

        if (reconciled.result == BinaryReconciliation::Result::t_refused) {
            report_literal_refusal(
                collector,
                at(reconciled.refused_operand),
                reconciled.refusal_kind,
                reconciled.refusal
            );
        }
    }

    // ---------------------------------------------------------------------------
    // the post-parse moment, on the live tree
    // ---------------------------------------------------------------------------

    class DestinationLiteralTyping : public RecursiveVisitor
    {
    public:
        DestinationLiteralTyping(Module &module, Collector &collector)
            : RecursiveVisitor(WrittenTypes::t_passed_over), _module(module), _collector(collector)
        {}

        File *file = nullptr;
        bool changed = false;

        void visitFunctionDecl(FunctionDeclNode &node) override
        {
            if (!function_needs_typing(node)) {
                return;
            }

            walk_unless_quiet(node, node.literals_quiet, [&]() {
                const bool changed_before = std::exchange(changed, false);
                _waiting = false;
                const ValueType enclosing = _return;
                _return = value_type_of(node.get_return_type());

                RecursiveVisitor::visitFunctionDecl(node);

                _return = enclosing;
                const bool changed_here = changed;
                changed = changed || changed_before;
                return changed_here || _waiting;
            });
        }

        void visitVarDecl(VarDeclNode &node) override
        {
            // a guard's binding is not this walk's: its declared type is deliberately one level
            // less nullable than what the initializer produces
            if (node.has_type() && node.init_expr != nullptr && !node.binds_unwrapped) {
                write_at(node.init_expr, value_type_of(node.type()), node.token_varname);
            }

            RecursiveVisitor::visitVarDecl(node);
        }

        void visit_assign(AssignNode &node) override
        {
            if (node.target != nullptr && node.value_expr != nullptr) {
                // the *storage's* type, peeled through the borrow an element operator hands back -
                // AST::value_result_type, the same peel Parser::parse_varexpr makes for a written
                // assignment. an index that has not resolved yet answers unknown and waits a round
                write_at(
                    node.value_expr,
                    value_result_type(*node.target),
                    node.token_assign
                );
            }

            RecursiveVisitor::visit_assign(node);
        }

        void visitReturn(ReturnNode &node) override
        {
            if (node.expr != nullptr && node.token_return.has_value()) {
                write_at(node.expr, _return, *node.token_return);
            }

            RecursiveVisitor::visitReturn(node);
        }

        // **a `??` RHS takes the unwrapped left type**, which is the destination the form itself
        // names. stopping at the three shallow slots would leave `$o ?? -1` over a `uint32?`
        // untyped at codegen, and `coerce_value` would bit-cast it
        void visit_null_coalesce(NullCoalesceExprNode &node) override
        {
            if (node.lhs != nullptr && node.rhs != nullptr) {
                const ValueType dest = unwrapped_type_of(node.lhs->result_type());

                if (is_undetermined_type(dest)) {
                    _waiting = true;
                } else {
                    write_at(node.rhs, dest, node.token);
                }
            }

            RecursiveVisitor::visit_null_coalesce(node);
        }

        // **a match arm's value takes the unified type**, once resolution has one. the same hole
        // as `??`: `match { .a => 300 }` at an `int8` destination would otherwise wrap in coerce_value
        void visit_match(MatchExprNode &node) override
        {
            if (node.patterns_decided && !is_undetermined_type(node.result)) {
                const ValueType dest = node.yields_a_place
                    ? value_type_of(node.result)
                    : node.result;

                for (MatchExprNode::Arm &arm : node.arms) {
                    if (arm.value != nullptr) {
                        write_at(arm.value, dest, arm.token);
                    }
                }
            } else {
                _waiting = true;
            }

            RecursiveVisitor::visit_match(node);
        }

        // **an indirect call's arguments take the signature's parameter types**, once the callee
        // has one. a typed `$f(1)` already dest-typed at parse; `$fn(3)` over a foreach binding
        // did not, and coerce_value would wrap or refuse a defaulted int32 at an int64 parameter
        void visit_indirect_call_expr(IndirectCallExprNode &node) override
        {
            const ValueType callee_type = node.callee_type();

            if (callee_type.has_signature()) {
                const auto &signature = callee_type.signature();

                for (size_t i = 0; i < node.arguments.size() && i < signature.parameter_types.size(); i++) {
                    write_at(node.arguments[i], signature.parameter_types[i], node.token);
                }
            } else {
                _waiting = true;
            }

            RecursiveVisitor::visit_indirect_call_expr(node);
        }

        // a written `$x as T` is a destination for its operand, the same rule a declaration is.
        // implicit casts are not: the site that inserted them already typed the literal
        void visitTypeCast(TypeCastNode &node) override
        {
            if (!node.is_implcit && node.expr != nullptr && node.token.has_value()) {
                write_at(node.expr, node.cast_to, *node.token);
            }

            RecursiveVisitor::visitTypeCast(node);
        }

    private:
        void write_at(ExprNode *&slot, const ValueType &destination, const TokenReference &at)
        {
            if (slot == nullptr) {
                return;
            }

            // a destination that has no type yet may get one in a later round - an arrow
            // closure's return is bound from outside its own body
            if (is_undetermined_type(destination)) {
                _waiting = true;
                return;
            }

            // wrappers that are transparent for a destination: the written type belongs
            // on the arm / the fallback, not on the form. without this `int8 $x = match
            // { => 300 }` unifies as int32 and coerce_value wraps, while `return 300`
            // from int8 is refused
            if (slot->get_node_type() == NodeType::n_expr_match) {
                auto *match = static_cast<MatchExprNode *>(slot);

                for (MatchExprNode::Arm &arm : match->arms) {
                    if (arm.value != nullptr) {
                        write_at(arm.value, destination, arm.token);
                    }
                }

                return;
            }

            if (slot->get_node_type() == NodeType::n_expr_null_coalesce) {
                write_at(static_cast<NullCoalesceExprNode *>(slot)->rhs, destination, at);
                return;
            }

            // a written `null` has no type of its own. parse-time binding covers a declaration
            // (`T? $x = null`) and CallResolver covers a direct-call argument (`push(null)`).
            // an assignment through a place that was untyped at parse - `$a[] = null` after
            // operator [] has resolved to `T&` - is this walk's, the same destination it
            // already uses for a number literal. AST::bind_null_to is the one writer
            if (bind_null_to(slot, destination)) {
                changed = true;
                return;
            }

            // a shorthand chain has no type of its own; the destination names `.of()`'s owner.
            // `Queue::into(...)` names the template; dest `Queue<int32>` is L
            if (bind_shorthand_to(slot, destination)) {
                changed = true;
            }

            // `$list[0] = &$a` over weak elements
            if (bind_weak_reference_to(slot, destination)) {
                changed = true;
            }

            if (bind_arrow_closure_to(slot, destination, _module.nodes)) {
                changed = true;
            }

            // collection literals have no type of their own. a return, a match arm, a `??` fallback
            // and a written `as` are destinations the declaration walk never sees, so this is the
            // round that tells `['a' => [1, 2]]` it fills a `map<string, array<int32>>`
            if (collection_literal_of(slot)
                && bind_collection_literal_to(slot, destination, _collector)) {
                changed = true;
            }

            // `$row[] = 'Desk'` is a write through a place, not a call, so CallResolver never
            // sees it. emit_declared_conversion is the one mint; the rank is retrieval
            const ValueType from = slot->result_type();

            if (is_undetermined_type(from)) {
                _waiting = true;
            } else if (argument_fit(from, slot, destination) == ArgumentFit::t_declared_conversion) {
                FunctionDeclNode *conversion = implicit_conversion_for(from, slot, destination);
                assert(conversion != nullptr && "the fit rank promised a declared conversion");
                slot = emit_declared_conversion(_module.nodes, slot, conversion, destination, at);
                changed = true;
                return;
            }

            if (!is_untyped_literal(slot)) {
                return;
            }

            const LiteralTyping typing = type_literal_at(slot, destination, _module.nodes);

            if (typing.result == LiteralTyping::Result::t_unchanged) {
                return;
            }

            const CodeRef here = code_ref_at_literal(CodeRef{&_module, at.make_slice()}, slot);

            report_literal_warning(_collector, here, typing);

            if (typing.result == LiteralTyping::Result::t_refused) {
                report_literal_refusal(_collector, here, typing);
                return;
            }

            slot = typing.node;
            changed = true;
        }

        Module &_module;
        Collector &_collector;
        ValueType _return = ValueType::void_type();

        // the current function's walk skipped a site still waiting on a type
        bool _waiting = false;
    };

    bool type_destination_literals(Bundle &bundle)
    {
        bool progressed = false;

        for (auto &module_ptr : bundle.modules) {
            DestinationLiteralTyping walker(*module_ptr, bundle.collector);

            for_each_semantic_root(*module_ptr, [&](File &file, ScopeNode &root) {
                walker.file = &file;
                root.accept(walker);
            });

            progressed |= walker.changed;
        }

        return progressed;
    }

};  // namespace AST
