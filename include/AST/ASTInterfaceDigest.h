#ifndef ASTINTERFACEDIGEST_H
#define ASTINTERFACEDIGEST_H

#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace AST
{
    class Module;
    class ObjectPrivacy;

    // **what a later module's object can depend on in this one**, as a digest of the parsed module's
    // tokens - every token of every file, in order, except the inside of an object-private body
    // (AST::ObjectPrivacy), which only this module's own object reads. so editing such a body leaves the
    // digest alone, and Compiler::compute_module_keys folds this in place of the module's whole key into
    // every module after it.
    //
    // **positions by a deny-list.** a line reaches another module's object through an ODR copy (an
    // abort location, DWARF) and through a `-g` type site, never through a module-local head - but a
    // body that grows shifts every token after it. so a token's line and column are folded except for
    // the head of an object-private function (its parameter defaults keep theirs: a default is cloned
    // into each caller) and the closing brace of a type's body. forgetting an exemption is a spurious
    // miss; forgetting a position would be a stale line in somebody else's object.
    //
    // `laws` are token ranges no object contains, left out so a build that keeps them (`prove`,
    // `test --prove`) digests what one that dropped them does - Parser::law_token_ranges
    uint64_t interface_digest(
        const Module &module,
        const ObjectPrivacy &privacy,
        const std::vector<std::pair<size_t, size_t>> &laws
    );
};

#endif
