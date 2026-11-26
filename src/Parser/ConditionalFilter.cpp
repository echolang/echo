#include "Parser/ConditionalFilter.h"

#include "Parser/LawDeclParser.h"
#include "Parser/ParserCursor.h"
#include "Parser/TypeDeclParser.h"

#include <fmt/core.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace
{
    using Compiler::TargetFacts;

    void locate(
        const TokenCollection &tokens,
        size_t index,
        const std::string &message,
        AST::TokenFilterRefusal &out)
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

    // a doc names the token after it. a dropped token takes its doc. see `step_over` for directives
    class DocCursor
    {
    public:
        DocCursor(std::vector<DocComment> &docs, size_t from)
            : _docs(docs)
        {
            // an earlier file's docs sit below `from`, and that file's slice never moves
            const auto first = std::lower_bound(_docs.begin(), _docs.end(), from, [](const DocComment &doc, size_t index) {
                return doc.next_token_index < index;
            });
            _read = static_cast<size_t>(first - _docs.begin());
            _write = _read;
        }

        // the token at `original` was kept, and now sits at `kept`
        void keep(size_t original, size_t kept)
        {
            while (_read < _docs.size() && _docs[_read].next_token_index < original) {
                _read++;
            }

            while (_read < _docs.size() && _docs[_read].next_token_index == original) {
                _docs[_read].next_token_index = kept;
                if (_write != _read) {
                    _docs[_write] = std::move(_docs[_read]);
                }
                _write++;
                _read++;
            }
        }

        // [first, after) was a directive. the doc names the token after it
        void step_over(size_t first, size_t after)
        {
            for (size_t at = _read; at < _docs.size() && _docs[at].next_token_index < after; at++) {
                if (_docs[at].next_token_index >= first) {
                    _docs[at].next_token_index = after;
                }
            }
        }

        // drop unread docs so one at end of file does not name the next file's first token
        void finish()
        {
            _docs.erase(_docs.begin() + static_cast<std::ptrdiff_t>(_write), _docs.end());
        }

    private:
        std::vector<DocComment> &_docs;
        size_t _read = 0;
        size_t _write = 0;
    };

    // one directive, located: which of the four it is, where its condition sits, and where the whole thing
    // ends. `condition_end` is exclusive and equals `condition_start` when there is no condition
    struct Directive
    {
        std::string name;
        size_t condition_start = 0;
        size_t condition_end = 0;
        size_t after = 0;          // the first index past the closing `]`
        uint32_t line = 0;
        size_t at = 0;
    };

    // the *name* of a `#[...]` at `index`, or "" when there is no attribute there at all.
    //
    // two token types, because `if` and `else` are keywords - the reason this reads a value rather than
    // matching a type
    std::string attribute_name_at(const TokenCollection &tokens, size_t index)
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
    size_t balanced_group_end(
        const TokenCollection &tokens, size_t index, Token::Type open, Token::Type close)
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
    size_t attribute_end(const TokenCollection &tokens, size_t index)
    {
        return balanced_group_end(
            tokens, index + 1, Token::Type::t_open_bracket, Token::Type::t_close_bracket);
    }

    // could a declaration this build drops begin at this token at all - the token types
    // locate_dropped_declaration below can answer anything but `t_absent` for. Its own predicate so the walk
    // asks the cheap question before the scan, and so the two cannot disagree about which they are
    bool may_start_a_dropped_declaration(
        const TokenCollection &tokens, size_t index, const TargetFacts &facts)
    {
        const auto dropped_head = [&](size_t at) {
            const Token &token = tokens.tokens[at];

            if (!facts.tests && token.is_a(Token::Type::t_test)) {
                return true;
            }

            if (facts.laws) {
                return false;
            }

            // `unsafe law`, a waiver's head
            if (token.is_a(Token::Type::t_unsafe)) {
                at++;

                if (at >= tokens.size()) {
                    return false;
                }
            }

            return tokens.tokens[at].is_a(Token::Type::t_identifier) && tokens.token_values[at] == "law";
        };

        const Token &token = tokens.tokens[index];

        if (token.is_a(Token::Type::t_hash)) {
            return true;
        }

        // a visibility word follows the attributes, so the head it qualifies is the next token
        if (token.is_one_of({ Token::Type::t_public, Token::Type::t_private, Token::Type::t_internal })) {
            return index + 1 < tokens.size() && dropped_head(index + 1);
        }

        return dropped_head(index);
    }

    // the brace a declaration sits directly inside, as far as dropping one needs to know. a type body
    // by its kind, because the parser takes a law, a proof and a waiver in different ones
    enum class Enclosure
    {
        t_file,
        t_interface_body,
        t_extern_interface_body,
        t_type_body,
        t_other
    };

    // what each brace of the kept tokens opened. a type keyword at the head of a statement names the
    // next brace, unless a `;` ends the statement first (`extern struct Handle;`). read where the walk
    // compacted the kept tokens, and only once a test, a law, a proof or a waiver has turned up, so a
    // file with none pays nothing for it
    class EnclosureTracker
    {
    public:
        explicit EnclosureTracker(size_t from)
            : _next(from)
        {
        }

        // the brace the token about to be written at `write` sits directly inside
        Enclosure at(const TokenCollection &tokens, size_t write)
        {
            while (_next < write) {
                // an attribute's interior is data rather than structure, and a kept one is kept whole
                if (!attribute_name_at(tokens, _next).empty()) {
                    const size_t after = attribute_end(tokens, _next);

                    if (after != std::string::npos && after <= write) {
                        _next = after;
                        continue;
                    }
                }

                // `extern interface` is named by its first token, so it waits for its second
                if (tokens.tokens[_next].is_a(Token::Type::t_extern) && _next + 1 >= write) {
                    break;
                }

                step(tokens, _next++);
            }

            return _open.empty() ? Enclosure::t_file : _open.back();
        }

    private:
        void step(const TokenCollection &tokens, size_t index)
        {
            const Token &token = tokens.tokens[index];

            switch (token.type) {
            case Token::Type::t_open_brace:
                _open.push_back(_pending.value_or(Enclosure::t_other));
                _pending.reset();
                _at_head = true;
                return;

            case Token::Type::t_close_brace:
                if (!_open.empty()) {
                    _open.pop_back();
                }
                _pending.reset();
                _at_head = true;
                return;

            case Token::Type::t_semicolon:
                _pending.reset();
                _at_head = true;
                return;

            case Token::Type::t_public:
            case Token::Type::t_private:
            case Token::Type::t_internal:
                return;

            default:
                break;
            }

            if (_at_head && !_pending.has_value() && Parser::starts_typedecl(Parser::Cursor(tokens, index))) {
                switch (Parser::typedecl_kind(Parser::Cursor(tokens, index))) {
                case AST::ComplexTypeKind::t_interface:
                    _pending = Enclosure::t_interface_body;
                    break;

                case AST::ComplexTypeKind::t_extern_interface:
                    _pending = Enclosure::t_extern_interface_body;
                    break;

                default:
                    _pending = Enclosure::t_type_body;
                    break;
                }
            }

            _at_head = token.is_a(Token::Type::t_extern);
        }

        size_t _next;
        std::vector<Enclosure> _open;
        std::optional<Enclosure> _pending;
        bool _at_head = true;
    };

    // what a build may drop, by the head that starts it and, for a law, by what follows its name
    enum class DroppedKind
    {
        t_test,
        t_law,
        t_proof,
        t_waiver,
        t_law_block
    };

    // which law declaration starts at `head`, the parser's `law` or `unsafe law` having matched
    DroppedKind dropped_law_kind(const Parser::Cursor &head)
    {
        switch (Parser::law_declaration_kind(head)) {
        case Parser::LawDeclarationKind::t_statement:
            return DroppedKind::t_law;

        case Parser::LawDeclarationKind::t_proof:
            return DroppedKind::t_proof;

        case Parser::LawDeclarationKind::t_waiver:
            return DroppedKind::t_waiver;

        case Parser::LawDeclarationKind::t_block:
            return DroppedKind::t_law_block;
        }

        return DroppedKind::t_law;
    }

    // is this a place the parser accepts one, mirroring its arms: a test or a law at file scope, a law
    // in an interface, a proof in a type that holds no requirements, a waiver in any type, and a block
    // of laws wherever one of those may stand
    bool belongs_in(DroppedKind kind, Enclosure enclosure)
    {
        switch (kind) {
        case DroppedKind::t_test:
            return enclosure == Enclosure::t_file;

        case DroppedKind::t_law:
            return enclosure == Enclosure::t_file || enclosure == Enclosure::t_interface_body;

        case DroppedKind::t_proof:
            return enclosure == Enclosure::t_type_body;

        case DroppedKind::t_waiver:
            return enclosure == Enclosure::t_type_body || enclosure == Enclosure::t_interface_body
                || enclosure == Enclosure::t_extern_interface_body;

        case DroppedKind::t_law_block:
            return enclosure != Enclosure::t_other;
        }

        return false;
    }

    // four answers, so "there is nothing to drop here" and "there is and it is malformed" are not one value
    enum class DroppedScan
    {
        t_absent,
        t_located,
        t_malformed,

        // one the parser refuses where it stands: kept through its head, `out_after`, for it to
        t_kept
    };

    // `test <name> { ... }` from the `test` at `test_at`
    DroppedScan test_block_end(
        const TokenCollection &tokens,
        size_t test_at,
        size_t &out_after,
        AST::TokenFilterRefusal &out)
    {
        size_t cursor = test_at + 1;

        // `$m->test` and `function test()` are a member / a method, not a test block. only a
        // missing name in front of `{` is a malformed header
        if (cursor >= tokens.size() || !tokens.tokens[cursor].is_a(Token::Type::t_identifier)) {
            if (cursor < tokens.size() && tokens.tokens[cursor].is_a(Token::Type::t_open_brace)) {
                locate(tokens, test_at, "'test' must be followed by the test's name", out);
                return DroppedScan::t_malformed;
            }

            return DroppedScan::t_absent;
        }

        cursor++;

        if (cursor >= tokens.size() || !tokens.tokens[cursor].is_a(Token::Type::t_open_brace)) {
            locate(tokens, test_at, "a test's name must be followed by its body, '{'", out);
            return DroppedScan::t_malformed;
        }

        // counting braces is sound at token level: an interpolated string's holes never produce one, the
        // lexer having consumed them itself while lexing the literal
        const size_t after = balanced_group_end(
            tokens, cursor, Token::Type::t_open_brace, Token::Type::t_close_brace);

        if (after == std::string::npos) {
            locate(tokens, test_at, "this test's body is never closed - add '}'", out);
            return DroppedScan::t_malformed;
        }

        out_after = after;
        return DroppedScan::t_located;
    }

    // a whole law declaration from the `law` or `unsafe law` at `law_at`, ended by the scan the parser's
    // declaration pass walks one with
    DroppedScan law_declaration_end(
        const TokenCollection &tokens,
        size_t law_at,
        size_t &out_after,
        AST::TokenFilterRefusal &out)
    {
        Parser::Cursor cursor(tokens, law_at);

        if (const char *refusal = Parser::skip_law_declaration(cursor)) {
            locate(tokens, law_at, refusal, out);
            return DroppedScan::t_malformed;
        }

        out_after = cursor.snapshot().index;
        return DroppedScan::t_located;
    }

    // is a declaration this build does not compile what starts at `index`, and where does it end? a
    // `test` block when `facts.tests` is false, a law declaration when `facts.laws` is.
    //
    // **the attributes and a visibility word are found by scanning forward from the first of them**, never
    // by rewinding the write cursor back over ones already kept. That is not only cheaper - a
    // `#[group: "..."]` or a `public` left behind by a dropped declaration does not go missing, it attaches
    // to whatever declaration follows and does so in silence, which is the failure this lookahead exists to
    // prevent.
    //
    // a malformed *header* is a located error even in a build that drops the declaration, because the
    // header is the only thing that says where it ends. A malformed *body* is invisible, which is the same
    // price every excluded region pays.
    //
    // **one outside the place the parser takes it is never dropped**: dropped, it was an error under
    // `test` and silence under `run`. `enclosure` is asked only once a head has matched, so a file with
    // none of the four never walks its braces
    DroppedScan locate_dropped_declaration(
        const TokenCollection &tokens,
        size_t index,
        const TargetFacts &facts,
        EnclosureTracker &enclosure,
        size_t write,
        size_t &out_after,
        AST::TokenFilterRefusal &out)
    {
        size_t cursor = index;

        // the attribute run. a directive stops it - `#[if: ...]` belongs to the frame stack and is the
        // outer loop's business, not this declaration's
        while (true) {
            const std::string name = attribute_name_at(tokens, cursor);

            if (name.empty() || Parser::ConditionalDirective::is_directive(name)) {
                break;
            }

            const size_t after = attribute_end(tokens, cursor);

            if (after == std::string::npos) {
                return DroppedScan::t_absent;
            }

            cursor = after;
        }

        if (cursor < tokens.size()
            && tokens.tokens[cursor].is_one_of({ Token::Type::t_public, Token::Type::t_private, Token::Type::t_internal })) {
            cursor++;
        }

        if (cursor >= tokens.size()) {
            return DroppedScan::t_absent;
        }

        // the parser's own predicates, so "does a law start here" keeps one owner. a `test` that is
        // neither followed by a name nor by a `{` is `$m->test` or `function test()`
        const Parser::Cursor head(tokens, cursor);
        std::optional<DroppedKind> kind;

        if (!facts.tests && tokens.tokens[cursor].is_a(Token::Type::t_test)) {
            if (cursor + 1 < tokens.size()
                && tokens.tokens[cursor + 1].is_one_of({ Token::Type::t_identifier, Token::Type::t_open_brace })) {
                kind = DroppedKind::t_test;
            }
        }
        else if (!facts.laws && Parser::starts_lawdecl(head)) {
            kind = dropped_law_kind(head);
        }

        if (!kind.has_value()) {
            return DroppedScan::t_absent;
        }

        if (!belongs_in(*kind, enclosure.at(tokens, write))) {
            out_after = cursor + 1;
            return DroppedScan::t_kept;
        }

        switch (*kind) {
        case DroppedKind::t_test:
            return test_block_end(tokens, cursor, out_after, out);

        case DroppedKind::t_law:
        case DroppedKind::t_proof:
        case DroppedKind::t_waiver:
        case DroppedKind::t_law_block:
            return law_declaration_end(tokens, cursor, out_after, out);
        }

        return DroppedScan::t_absent;
    }

    // reads the directive at `index`, which the caller has already established is one.
    //
    // the condition runs to the first `]`, which is safe because a condition cannot contain one: the
    // grammar is identifiers, comparisons, `&&`, `||`, `!` and parentheses
    bool read_directive(
        const TokenCollection &tokens,
        size_t index,
        Directive &out,
        AST::TokenFilterRefusal &refusal)
    {
        out.name = attribute_name_at(tokens, index);
        out.line = tokens.tokens[index].line;
        out.at = index;

        size_t cursor = index + 3;

        // the `:` when there is one - `#[else]` and `#[end]` carry no condition, and then the condition is
        // the empty range starting here
        if (cursor < tokens.size() && tokens.tokens[cursor].is_a(Token::Type::t_colon)) {
            cursor++;
        }

        out.condition_start = cursor;

        while (cursor < tokens.size() && !tokens.tokens[cursor].is_a(Token::Type::t_close_bracket)) {
            cursor++;
        }

        if (cursor >= tokens.size()) {
            locate(
                tokens,
                out.at,
                fmt::format("'#[{}' is missing its closing ']'", out.name),
                refusal);
            return false;
        }

        out.condition_end = cursor;
        out.after = cursor + 1;

        return true;
    }

    // the condition evaluator: recursive descent over [cursor, end), standard precedence.
    //
    //   or    := and ( '||' and )*
    //   and   := unary ( '&&' unary )*
    //   unary := '!' unary | '(' or ')' | axis '=='|'!=' identifier | identifier
    //
    // its own parser rather than the expression parser's, and it has to be: this runs before pass 1, and
    // `darwin` is not an Echo expression - there is nothing to resolve it against and never will be
    struct ConditionEvaluator
    {
        const TokenCollection &tokens;
        const TargetFacts &facts;
        size_t cursor;
        size_t end;
        std::string error;
        AST::TokenFilterRefusal &out;

        bool at_end() const {
            return cursor >= end;
        }

        bool is(Token::Type type) const {
            return !at_end() && tokens.tokens[cursor].is_a(type);
        }

        bool fail(const std::string &message) {
            size_t at = cursor;
            if (at >= tokens.size() && at > 0) {
                at--;
            }

            return fail_at(at, message);
        }

        bool fail_at(size_t at, const std::string &message) {
            if (error.empty()) {
                locate(tokens, at, message, out);
                error = message;
            }
            return false;
        }

        bool parse_or(bool &out)
        {
            if (!parse_and(out)) {
                return false;
            }

            while (is(Token::Type::t_logical_or)) {
                cursor++;

                bool right = false;
                if (!parse_and(right)) {
                    return false;
                }

                // no short circuit, deliberately: both sides are pure lookups over TargetFacts, and
                // evaluating one of them can never be wrong or expensive. Skipping it would only mean an
                // unknown value on the right went unreported
                out = out || right;
            }

            return true;
        }

        bool parse_and(bool &out)
        {
            if (!parse_unary(out)) {
                return false;
            }

            while (is(Token::Type::t_logical_and)) {
                cursor++;

                bool right = false;
                if (!parse_unary(right)) {
                    return false;
                }

                out = out && right;
            }

            return true;
        }

        bool parse_unary(bool &out)
        {
            if (is(Token::Type::t_exclamation)) {
                cursor++;

                bool inner = false;
                if (!parse_unary(inner)) {
                    return false;
                }

                out = !inner;
                return true;
            }

            if (is(Token::Type::t_open_paren)) {
                cursor++;

                if (!parse_or(out)) {
                    return false;
                }

                if (!is(Token::Type::t_close_paren)) {
                    return fail("a '(' in a condition is missing its ')'");
                }

                cursor++;
                return true;
            }

            return parse_term(out);
        }

        // an axis test or a flag. which it is, is decided by the *name*: the axes are reserved, so a
        // bare `os` is a mistake rather than a flag lookup
        bool parse_term(bool &out)
        {
            if (!is(Token::Type::t_identifier)) {
                if (at_end()) {
                    return fail("a condition ended where a name was expected");
                }

                return fail(fmt::format(
                    "'{}' is not a name a condition can test", tokens.token_values[cursor]));
            }

            const size_t name_at = cursor;
            const std::string name = tokens.token_values[cursor];
            cursor++;

            if (!TargetFacts::is_axis(name)) {
                // **a name followed by a comparison was meant as an axis**, so it is reported as an
                // unknown one rather than read as a flag that happens to be false. Without this the
                // grammar accepts `cpu` as a define, finds a stray `==`, and blames the operator - which
                // tells the author nothing about the mistake they actually made
                if (is(Token::Type::t_logical_eq) || is(Token::Type::t_logical_neq)) {
                    return fail_at(name_at, fmt::format(
                        "unknown condition axis '{}', expected one of: {}",
                        name, TargetFacts::axis_names()));
                }

                // **absent is false, not an error.** A condition has to be able to ask about a flag
                // nobody set, or `#[if: TRACE]` could only be written by someone who had already passed
                // `--define TRACE` - and then it could never take its else arm
                out = facts.has_define(name);
                return true;
            }

            const bool negated = is(Token::Type::t_logical_neq);

            if (!negated && !is(Token::Type::t_logical_eq)) {
                return fail(fmt::format(
                    "'{}' is a condition axis and needs a comparison - write `{} == <value>`",
                    name, name));
            }

            cursor++;

            if (!is(Token::Type::t_identifier)) {
                return fail(fmt::format("'{}' is compared against a bare name, not a literal", name));
            }

            const std::string value = tokens.token_values[cursor];
            cursor++;

            // **both halves of an axis test are checked**, by the type that owns the vocabulary:
            // `#[if: os == darwn]` is a typo that would otherwise be a silently vanishing block, and there
            // is nothing else in the compiler that would ever notice
            bool matched = false;
            std::string reason;

            if (!facts.axis_equals(name, value, matched, reason)) {
                return fail_at(cursor - 1, reason);
            }

            out = negated ? !matched : matched;
            return true;
        }
    };

    bool evaluate_condition(
        const TokenCollection &tokens,
        const Directive &directive,
        const TargetFacts &facts,
        bool &out_value,
        AST::TokenFilterRefusal &out)
    {
        if (directive.condition_start >= directive.condition_end) {
            locate(
                tokens,
                directive.at,
                fmt::format("'#[{}: ...]' needs a condition", directive.name),
                out);
            return false;
        }

        ConditionEvaluator evaluator{
            tokens, facts, directive.condition_start, directive.condition_end, "", out };

        if (!evaluator.parse_or(out_value)) {
            return false;
        }

        // a trailing token means the grammar stopped early - `os == darwin linux` rather than
        // `os == darwin || os == linux`. reported, because a condition read halfway is a condition whose
        // answer is not the one written
        if (!evaluator.at_end()) {
            locate(
                tokens,
                evaluator.cursor,
                fmt::format("unexpected '{}' after the condition", tokens.token_values[evaluator.cursor]),
                out);
            return false;
        }

        return true;
    }

    // one open `#[if]`. `taken` is what makes an `#[elif]` chain exclusive: once an arm has been kept,
    // every later arm is skipped whatever its condition says
    struct Frame
    {
        bool taken = false;
        bool emitting = false;
        bool seen_else = false;
        uint32_t line = 0;
        uint32_t column = 1;
        uint32_t width = 1;
    };
};

bool Parser::ConditionalDirective::is_directive(const std::string &name)
{
    return name == k_if || name == k_elif || name == k_else || name == k_end;
}

bool Parser::filter_conditional_tokens(
    TokenCollection &tokens,
    size_t from,
    const Compiler::TargetFacts &facts,
    AST::TokenFilterRefusal &out
)
{
    std::vector<Frame> frames;

    // **compacted in place, behind the read cursor.** an erase per dropped token is quadratic over a file,
    // and a rebuild into side vectors copies every token of every file - including the overwhelming
    // majority that carry no directive at all and come out byte for byte identical. a write cursor is
    // neither: it is one self-assignment per kept token until something is dropped, and the two parallel
    // vectors still advance at one site, which is what kept a rebuild honest
    size_t write = from;
    DocCursor docs(tokens.doc_comments, from);
    EnclosureTracker enclosure(from);

    // emitting when every open frame is. one predicate rather than a running flag, because an `#[elif]`
    // deep in a nest changes only its own frame and the answer has to be recomputed from all of them
    const auto emitting = [&frames]() {
        for (const Frame &frame : frames) {
            if (!frame.emitting) {
                return false;
            }
        }
        return true;
    };

    size_t index = from;

    while (index < tokens.size()) {
        const std::string name = attribute_name_at(tokens, index);

        if (!ConditionalDirective::is_directive(name)) {
            // **a test block or a law this build does not compile never reaches pass 1.** Asked only while
            // emitting, so one inside a region another platform owns is dropped by that region and the
            // conditions inside it are still evaluated - which is what keeps a typo in one reportable.
            //
            // the cheap questions first, and the token one is why: this branch is every token of every file,
            // and a dropped declaration starts with one of a handful of tokens. `emitting()` walks the frame
            // stack, so asking it per token for a scan that could not have matched is the one cost this loop
            // cannot afford
            size_t kept_through = 0;

            if ((!facts.tests || !facts.laws) && may_start_a_dropped_declaration(tokens, index, facts) && emitting()) {
                size_t after = 0;

                switch (locate_dropped_declaration(tokens, index, facts, enclosure, write, after, out)) {
                case DroppedScan::t_malformed:
                    return false;

                case DroppedScan::t_located:
                    index = after;
                    continue;

                case DroppedScan::t_kept:
                    kept_through = after;
                    break;

                case DroppedScan::t_absent:
                    break;
                }
            }

            // **an attribute is one step, interior included.** Its tokens are compile-time data rather than
            // statements, so nothing in this loop may read one as a keyword: `#[target: test]` in a manifest
            // holds a `t_test` that is a word naming a target kind, and examining it token by token had this
            // filter refuse every manifest declaring one.
            //
            // an attribute whose `]` is missing falls back to a single token, so a malformed one is still
            // reported by the parser rather than swallowing the rest of the file here. a declaration kept
            // for the parser to refuse is one step through its head, so its attributes and visibility word
            // stay with it rather than with the declaration after it
            size_t next = index + 1;

            if (kept_through != 0) {
                next = kept_through;
            }
            else if (!name.empty()) {
                const size_t after = attribute_end(tokens, index);

                if (after != std::string::npos) {
                    next = after;
                }
            }

            if (emitting()) {
                // `write <= index` always, so this only ever reads tokens the walk has passed
                for (size_t at = index; at < next; at++) {
                    if (write != at) {
                        tokens.tokens[write] = tokens.tokens[at];
                        tokens.token_values[write] = std::move(tokens.token_values[at]);
                    }

                    docs.keep(at, write);
                    write++;
                }
            }

            index = next;
            continue;
        }

        Directive directive;
        if (!read_directive(tokens, index, directive, out)) {
            return false;
        }

        docs.step_over(index, directive.after);

        if (name == ConditionalDirective::k_if) {
            Frame frame;
            frame.line = directive.line;
            if (directive.at < tokens.size()) {
                frame.column = tokens.tokens[directive.at].char_offset;
                if (frame.column == 0) {
                    frame.column = 1;
                }

                const std::string &text = tokens.token_values[directive.at];
                frame.width = text.empty() ? 1u : static_cast<uint32_t>(text.size());
            }

            // **the condition is evaluated even inside a region being skipped.** That is what makes a
            // typo in a nested condition reportable on a platform whose outer arm was not taken - and it
            // is safe, because evaluating one is a lookup over TargetFacts with no side effects
            bool value = false;
            if (!evaluate_condition(tokens, directive, facts, value, out)) {
                return false;
            }

            frame.taken = value;
            frame.emitting = value;
            frames.push_back(frame);

            index = directive.after;
            continue;
        }

        if (frames.empty()) {
            locate(
                tokens,
                directive.at,
                fmt::format("'#[{}]' has no open '#[if: ...]'", name),
                out);
            return false;
        }

        Frame &frame = frames.back();

        if (name == ConditionalDirective::k_end) {
            frames.pop_back();
            index = directive.after;
            continue;
        }

        if (frame.seen_else) {
            locate(
                tokens,
                directive.at,
                fmt::format(
                    "'#[{}]' comes after the '#[else]' of the '#[if: ...]' on line {}",
                    name,
                    frame.line),
                out);
            return false;
        }

        if (name == ConditionalDirective::k_else) {
            frame.seen_else = true;
            frame.emitting = !frame.taken;
            frame.taken = true;

            index = directive.after;
            continue;
        }

        // `#[elif: ...]` - evaluated whether or not an earlier arm was taken, so that an unknown value in
        // it is still caught, and then kept only if none was
        bool value = false;
        if (!evaluate_condition(tokens, directive, facts, value, out)) {
            return false;
        }

        frame.emitting = !frame.taken && value;
        frame.taken = frame.taken || value;

        index = directive.after;
    }

    if (!frames.empty()) {
        out.message = "'#[if: ...]' is never closed - add '#[end]'";
        out.line = frames.back().line;
        out.column = frames.back().column;
        out.width = frames.back().width;
        return false;
    }

    docs.finish();

    // `erase` rather than `resize`: Token has no default constructor, so a resize that could grow does not
    // compile - and this only ever shrinks, which is what makes erase-to-the-end the honest spelling
    tokens.tokens.erase(tokens.tokens.begin() + static_cast<std::ptrdiff_t>(write), tokens.tokens.end());
    tokens.token_values.erase(
        tokens.token_values.begin() + static_cast<std::ptrdiff_t>(write), tokens.token_values.end());

    return true;
}
