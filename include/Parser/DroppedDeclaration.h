#ifndef DROPPEDDECLARATION_H
#define DROPPEDDECLARATION_H

#pragma once

#include "AST/ASTModule.h"
#include "Compiler/TargetFacts.h"
#include "Token.h"

#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace Parser
{
    struct Payload;

    // four answers, so "there is nothing to drop here" and "there is and it is malformed" are not one value
    enum class DroppedScan
    {
        t_absent,
        t_located,
        t_malformed,

        // one the parser refuses where it stands: kept through its head, `out_after`, for it to
        t_kept
    };

    // **a test block or a law this build does not compile.** the token filter asks this, and only this,
    // so `#[if:]` does not also parse brace nesting. drop a law only where the parser would take it
    class DroppedDeclarationScanner
    {
    public:
        explicit DroppedDeclarationScanner(size_t from);
        ~DroppedDeclarationScanner();

        bool may_start(const TokenCollection &tokens, size_t index, const Compiler::TargetFacts &facts) const;

        DroppedScan locate(
            const TokenCollection &tokens,
            size_t index,
            const Compiler::TargetFacts &facts,
            size_t write,
            size_t &out_after,
            AST::TokenFilterRefusal &out
        );

        // where the declaration itself starts, past its attributes and visibility word
        size_t head() const { return _head; }

    private:
        struct State;
        std::unique_ptr<State> _state;
        size_t _head = 0;
    };

    // **the extents a build that drops laws would have dropped**, as `[begin, end)` indices into a
    // collection that kept them: this scanner run dry over each file, attributes included. what
    // AST::interface_digest leaves out, since `prove` and `test --prove` keep every module's laws and
    // no object holds one
    std::vector<std::pair<size_t, size_t>> law_token_ranges(const TokenCollection &tokens);

    // **the tests and laws a build that drops them would drop otherwise than they were parsed**, by the
    // token each starts at. `parsed` is every one the body pass read, head to end. one here is two
    // programs: what `prove` or `test` read, and what `run` and `build` compile
    // only the tokens before `until` are a file's, the rest minted by the parse
    std::vector<size_t> misread_declarations(
        const TokenCollection &tokens,
        size_t until,
        const std::map<size_t, size_t> &parsed
    );

    // notes the test or law the body pass reads while this lives, from its first token to where the cursor
    // is left, for misread_declarations
    class DroppableRead
    {
    public:
        explicit DroppableRead(Payload &payload);
        ~DroppableRead();

        DroppableRead(const DroppableRead &) = delete;
        DroppableRead &operator=(const DroppableRead &) = delete;

    private:
        Payload &_payload;
        size_t _head;
    };
};

#endif
