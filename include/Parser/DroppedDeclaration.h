#ifndef DROPPEDDECLARATION_H
#define DROPPEDDECLARATION_H

#pragma once

#include "AST/ASTModule.h"
#include "Compiler/TargetFacts.h"
#include "Token.h"

#include <memory>
#include <utility>
#include <vector>

namespace Parser
{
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

    private:
        struct State;
        std::unique_ptr<State> _state;
    };

    // **the extents a build that drops laws would have dropped**, as `[begin, end)` indices into a
    // collection that kept them: this scanner run dry over each file, attributes included. what
    // AST::interface_digest leaves out, since `prove` and `test --prove` keep every module's laws and
    // no object holds one
    std::vector<std::pair<size_t, size_t>> law_token_ranges(const TokenCollection &tokens);
};

#endif
