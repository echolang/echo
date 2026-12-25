#ifndef TOKENSCAN_H
#define TOKENSCAN_H

#pragma once

#include "Parser/ConditionalFilter.h"
#include "Token.h"

#include <cstddef>
#include <string>

// what the token filter and the check of what it dropped both read off a token stream
namespace Parser
{
    // `out` as a refusal at the token at `index`
    void locate(const TokenCollection &tokens, size_t index, const std::string &message, AST::TokenFilterRefusal &out);

    // the *name* of a `#[...]` at `index`, or "" when there is no attribute there at all
    std::string attribute_name_at(const TokenCollection &tokens, size_t index);

    // the index one past the token closing the balanced `open ... close` group that starts at `index`, or
    // npos when it is never closed
    size_t balanced_group_end(const TokenCollection &tokens, size_t index, Token::Type open, Token::Type close);

    // the index one past the `]` closing the `#[...]` at `index`, or npos when it is never closed
    size_t attribute_end(const TokenCollection &tokens, size_t index);
};

#endif
