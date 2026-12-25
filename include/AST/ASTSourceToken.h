#ifndef ASTSOURCETOKEN_H
#define ASTSOURCETOKEN_H

#pragma once

#include "AST/ASTDeclarationOrigin.h"
#include "Token.h"

#include <cstdint>
#include <string>

namespace AST
{
    class Node;
    class ExprNode;
    class File;

    // the author's token for this node, or null when there is none (a synthesized release, a scope).
    // the switch has no default. location_of_expression asserts for expressions
    const TokenReference *source_token_of(const Node &node);

    const TokenReference &location_of_expression(ExprNode *expr);

    // **did an author write this node, and where.** unknown for what the compiler minted. never asked of the body
    // around it: a default, an initializer and a payload's default are written, and stand in bodies nobody wrote
    DeclarationOrigin written_origin_of(const Node &node);

    // the same of one token
    DeclarationOrigin written_origin_of(const TokenReference &token);

    // **path relative to the module directory.** coverage, abort, and here() share this so they cannot drift
    std::string source_file_of(const File &file);

    // one source site: the token's file/line/column plus the module that owns the file
    struct SourceSite
    {
        std::string module;
        std::string file;
        uint32_t line = 0;
        uint32_t column = 0;
    };

    // empty file when the node has no token. minted tokens keep the file and answer 0 for line
    SourceSite source_site_of(const Node &node);
};

#endif
