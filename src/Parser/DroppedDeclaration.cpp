#include "Parser/DroppedDeclaration.h"

#include "Parser/ConditionalFilter.h"
#include "Parser/LawDeclParser.h"
#include "Parser/ParserCursor.h"
#include "Parser/TokenScan.h"
#include "Parser/ParserPayload.h"
#include "Parser/TypeDeclParser.h"

#include <fmt/core.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace
{
    typedef Compiler::TargetFacts TargetFacts;

    // `#[wasm: export "..."]` stands on its own, attached to nothing after it (Parser::parse_attribute)
    bool stands_alone(const TokenCollection &tokens, size_t index)
    {
        return Parser::attribute_name_at(tokens, index) == "wasm" && index + 4 < tokens.size() && tokens.token_values[index + 4] == "export";
    }

    // could a declaration this build drops begin at this token at all: the token types
    // locate_dropped_declaration below can answer anything but `t_absent` for. its own predicate so the walk
    // asks the cheap question before the scan, and so the two cannot disagree about which they are
    bool may_start_a_dropped_declaration(const TokenCollection &tokens, size_t index, const TargetFacts &facts)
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

            return tokens.tokens[at].is_a(Token::Type::t_identifier) && Parser::opens_a_law(tokens.token_values[at]);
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
        t_struct_body,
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
        explicit EnclosureTracker(size_t from) :
            _next(from)
        {};

        // the brace the token about to be written at `write` sits directly inside
        Enclosure at(const TokenCollection &tokens, size_t write)
        {
            advance(tokens, write);

            return _open.empty() ? Enclosure::t_file : _open.back();
        }

        // may a declaration start there: `struct law {` and `function law(` name a thing
        bool at_head(const TokenCollection &tokens, size_t write)
        {
            advance(tokens, write);

            return _at_head;
        }

    private:
        void advance(const TokenCollection &tokens, size_t write)
        {
            while (_next < write) {
                // an attribute's interior is data rather than structure, and a kept one is kept whole
                if (!Parser::attribute_name_at(tokens, _next).empty()) {
                    const size_t after = Parser::attribute_end(tokens, _next);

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
        }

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

                case AST::ComplexTypeKind::t_struct:
                    _pending = Enclosure::t_struct_body;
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
        t_invariant,
        t_proof,
        t_waiver,
        t_law_block
    };

    // which law declaration starts at `head`, the parser's `law` or `unsafe law` having matched. none for an
    // axiom about a type, which every build reads
    std::optional<DroppedKind> dropped_law_kind(const Parser::Cursor &head)
    {
        switch (Parser::law_declaration_kind(head)) {
        case Parser::LawDeclarationKind::t_statement: {
            // `law name()`: in a struct's body, its invariant
            const size_t open = 1 + Parser::law_name_length(head, 1);
            const bool takes_nothing = !head.is_type(Token::Type::t_unsafe)
                && head.peek_is_type(open, Token::Type::t_open_paren) && head.peek_is_type(open + 1, Token::Type::t_close_paren);

            return takes_nothing ? DroppedKind::t_invariant : DroppedKind::t_law;
        }

        case Parser::LawDeclarationKind::t_proof:
            return DroppedKind::t_proof;

        case Parser::LawDeclarationKind::t_waiver:
            return DroppedKind::t_waiver;

        case Parser::LawDeclarationKind::t_block:
            return DroppedKind::t_law_block;

        case Parser::LawDeclarationKind::t_model:
            return std::nullopt;
        }

        return std::nullopt;
    }

    // is this a place the parser accepts one, mirroring its arms: a test or a law at file scope, a law
    // in an interface, an invariant in a struct, a proof in a type that holds no requirements, a waiver
    // in any type, and a block of laws wherever one of those may stand
    bool belongs_in(DroppedKind kind, Enclosure enclosure)
    {
        switch (kind) {
        case DroppedKind::t_test:
            return enclosure == Enclosure::t_file;

        case DroppedKind::t_law:
            return enclosure == Enclosure::t_file || enclosure == Enclosure::t_interface_body;

        case DroppedKind::t_invariant:
            return enclosure == Enclosure::t_file || enclosure == Enclosure::t_interface_body
                || enclosure == Enclosure::t_struct_body;

        case DroppedKind::t_proof:
            return enclosure == Enclosure::t_type_body || enclosure == Enclosure::t_struct_body;

        case DroppedKind::t_waiver:
            return enclosure == Enclosure::t_type_body || enclosure == Enclosure::t_struct_body
                || enclosure == Enclosure::t_interface_body || enclosure == Enclosure::t_extern_interface_body;

        case DroppedKind::t_law_block:
            return enclosure != Enclosure::t_other;
        }

        return false;
    }

    typedef Parser::DroppedScan DroppedScan;

    // `test <name> { ... }` from the `test` at `test_at`
    DroppedScan test_block_end(
        const TokenCollection &tokens,
        size_t test_at,
        size_t &out_after,
        AST::TokenFilterRefusal &out
    )
    {
        size_t cursor = test_at + 1;

        // `$m->test` and `function test()` are a member / a method, not a test block. only a
        // missing name in front of `{` is a malformed header
        if (cursor >= tokens.size() || !tokens.tokens[cursor].is_a(Token::Type::t_identifier)) {
            if (cursor < tokens.size() && tokens.tokens[cursor].is_a(Token::Type::t_open_brace)) {
                Parser::locate(tokens, test_at, "'test' must be followed by the test's name", out);
                return DroppedScan::t_malformed;
            }

            return DroppedScan::t_absent;
        }

        cursor++;

        if (cursor >= tokens.size() || !tokens.tokens[cursor].is_a(Token::Type::t_open_brace)) {
            Parser::locate(tokens, test_at, "a test's name must be followed by its body, '{'", out);
            return DroppedScan::t_malformed;
        }

        // counting braces is sound at token level: an interpolated string's holes never produce one, the
        // lexer having consumed them itself while lexing the literal
        const size_t after = Parser::balanced_group_end(tokens, cursor, Token::Type::t_open_brace, Token::Type::t_close_brace);

        if (after == std::string::npos) {
            Parser::locate(tokens, test_at, "this test's body is never closed - add '}'", out);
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
        AST::TokenFilterRefusal &out
    )
    {
        Parser::Cursor cursor(tokens, law_at);

        if (const char *refusal = Parser::skip_law_declaration(cursor)) {
            Parser::locate(tokens, law_at, refusal, out);
            return DroppedScan::t_malformed;
        }

        out_after = cursor.snapshot().index;
        return DroppedScan::t_located;
    }

    // is a declaration this build does not compile what starts at `index`, and where does it end? a
    // `test` block when `facts.tests` is false, a law declaration when `facts.laws` is.
    //
    // **the attributes and a visibility word are found by scanning forward from the first of them**, never
    // by rewinding the write cursor back over ones already kept. that is not only cheaper: a
    // `#[group: "..."]` or a `public` left behind by a dropped declaration does not go missing, it attaches
    // to whatever declaration follows and does so in silence, which is the failure this lookahead exists to
    // prevent
    //
    // a malformed *header* is a located error even in a build that drops the declaration, because the
    // header is the only thing that says where it ends. a malformed *body* is invisible, which is the same
    // price every excluded region pays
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
        AST::TokenFilterRefusal &out,
        size_t &out_head
    )
    {
        size_t cursor = index;

        if (stands_alone(tokens, index)) {
            return DroppedScan::t_absent;
        }

        // the first attribute of the run that attaches to nothing
        std::optional<size_t> alone;

        // the attribute run. a directive stops it: `#[if: ...]` belongs to the frame stack and is the
        // outer loop's business, not this declaration's
        while (true) {
            const std::string name = Parser::attribute_name_at(tokens, cursor);

            if (name.empty() || Parser::ConditionalDirective::is_directive(name)) {
                break;
            }

            const size_t after = Parser::attribute_end(tokens, cursor);

            if (after == std::string::npos) {
                return DroppedScan::t_absent;
            }

            if (!alone.has_value() && stands_alone(tokens, cursor)) {
                alone = cursor;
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
        else if (!facts.laws && Parser::starts_lawdecl(head) && enclosure.at_head(tokens, write)) {
            kind = dropped_law_kind(head);
        }

        if (!kind.has_value()) {
            return DroppedScan::t_absent;
        }

        if (!belongs_in(*kind, enclosure.at(tokens, write))) {
            out_after = cursor + 1;
            return DroppedScan::t_kept;
        }

        // only what stands before it goes now, the rest once the walk is past it
        if (alone.has_value()) {
            out_after = *alone;
            return DroppedScan::t_located;
        }

        out_head = cursor;

        switch (*kind) {
        case DroppedKind::t_test:
            return test_block_end(tokens, cursor, out_after, out);

        case DroppedKind::t_law:
        case DroppedKind::t_invariant:
        case DroppedKind::t_proof:
        case DroppedKind::t_waiver:
        case DroppedKind::t_law_block:
            return law_declaration_end(tokens, cursor, out_after, out);
        }

        return DroppedScan::t_absent;
    }
};

struct Parser::DroppedDeclarationScanner::State
{
    EnclosureTracker enclosure;

    explicit State(size_t from) :
        enclosure(from)
    {};
};

Parser::DroppedDeclarationScanner::DroppedDeclarationScanner(size_t from) :
    _state(std::make_unique<State>(from))
{
}

Parser::DroppedDeclarationScanner::~DroppedDeclarationScanner() = default;

bool Parser::DroppedDeclarationScanner::may_start(
    const TokenCollection &tokens,
    size_t index,
    const Compiler::TargetFacts &facts
) const
{
    return may_start_a_dropped_declaration(tokens, index, facts);
}

Parser::DroppedScan Parser::DroppedDeclarationScanner::locate(
    const TokenCollection &tokens,
    size_t index,
    const Compiler::TargetFacts &facts,
    size_t write,
    size_t &out_after,
    AST::TokenFilterRefusal &out
)
{
    _head = index;
    return locate_dropped_declaration(tokens, index, facts, _state->enclosure, write, out_after, out, _head);
}

namespace
{
    struct Extent
    {
        // the first attribute, the `law`, `unsafe` or `test` itself, and one past the end
        size_t begin = 0;
        size_t head = 0;
        size_t end = 0;
    };

    // every declaration `facts` drops, by the scan the filter drops one with. nothing is removed. a head
    // whose end cannot be found goes to `unended`
    std::vector<Extent> dropped_extents(
        const TokenCollection &tokens,
        size_t until,
        const TargetFacts &facts,
        std::vector<size_t> &unended
    )
    {
        std::vector<Extent> extents;
        size_t index = 0;

        while (index < until) {
            // one scan per file, as the filter does: its brace tracking starts at the file
            const AST::File *file = tokens.tokens[index].file;
            size_t end = index;

            while (end < until && tokens.tokens[end].file == file) {
                end++;
            }

            Parser::DroppedDeclarationScanner scanner(index);
            size_t at = index;

            while (at < end) {
                if (scanner.may_start(tokens, at, facts)) {
                    size_t after = 0;
                    AST::TokenFilterRefusal refusal;

                    // nothing is removed, so the write cursor is the read cursor
                    const Parser::DroppedScan found = scanner.locate(tokens, at, facts, at, after, refusal);

                    if (found == Parser::DroppedScan::t_malformed) {
                        unended.push_back(scanner.head());
                    }

                    if (found == Parser::DroppedScan::t_located) {
                        extents.push_back(Extent { at, scanner.head(), after });
                    }

                    if (found == Parser::DroppedScan::t_located || found == Parser::DroppedScan::t_kept) {
                        at = after;
                        continue;
                    }
                }

                // an attribute is one step, interior included - a `law` inside one is a word
                const size_t attribute = Parser::attribute_name_at(tokens, at).empty()
                    ? std::string::npos
                    : Parser::attribute_end(tokens, at);

                at = attribute != std::string::npos && attribute > at ? attribute : at + 1;
            }

            index = end;
        }

        return extents;
    }
};

std::vector<std::pair<size_t, size_t>> Parser::law_token_ranges(const TokenCollection &tokens)
{
    // a build that keeps its tests and drops its laws: only a law is located
    Compiler::TargetFacts facts;
    facts.tests = true;
    facts.laws = false;

    std::vector<std::pair<size_t, size_t>> ranges;
    std::vector<size_t> unended;

    for (const Extent &extent : dropped_extents(tokens, tokens.size(), facts, unended)) {
        ranges.emplace_back(extent.begin, extent.end);
    }

    return ranges;
}

std::vector<size_t> Parser::misread_declarations(
    const TokenCollection &tokens,
    size_t until,
    const std::map<size_t, size_t> &parsed
)
{
    Compiler::TargetFacts facts;
    facts.tests = false;
    facts.laws = false;

    std::vector<size_t> misread;
    std::map<size_t, size_t> unseen = parsed;

    for (const Extent &extent : dropped_extents(tokens, until, facts, misread)) {
        const auto read = unseen.find(extent.head);

        // attributes alone, the declaration behind them its own extent
        if (read == unseen.end() && extent.head == extent.begin && tokens.tokens[extent.head].is_a(Token::Type::t_hash)) {
            continue;
        }

        if (read == unseen.end() || read->second != extent.end) {
            misread.push_back(extent.head);
        }

        if (read != unseen.end()) {
            unseen.erase(read);
        }
    }

    for (const auto &[head, end] : unseen) {
        misread.push_back(head);
    }

    return misread;
}

Parser::DroppableRead::DroppableRead(Payload &payload) :
    _payload(payload), _head(payload.cursor.snapshot().index)
{
}

Parser::DroppableRead::~DroppableRead()
{
    if (_payload.pass == Pass::t_bodies) {
        _payload.context.module.droppable_read[_head] = _payload.cursor.snapshot().index;
    }
}
