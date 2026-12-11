#ifndef ASTFRAMEWORKAVAILABILITY_H
#define ASTFRAMEWORKAVAILABILITY_H

#pragma once

#include "AST/ASTFrameworkVersion.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace AST
{
    class Bundle;
    class Collector;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class Module;

    // `1`, `0.4` or `1.2.3`: major.minor.patch packed 20 bits each, missing parts zero. one reading for
    // `#[available:]`, `available()` and a manifest's `#[version:]`. nullopt for anything else
    std::optional<uint64_t> parse_framework_version(std::string_view text);

    // packed reading of `text`, or nullopt
    std::optional<FrameworkVersion> framework_version_of(std::string_view text);

    // name and packed version of an `available('widgets', '0.4')` call. both arguments have to be
    // written out; the availability check and codegen both read this
    std::optional<std::pair<std::string, uint64_t>> framework_availability_asked(const FunctionCallExprNode &call);

    // **when this function first appears**: its own `#[available:]`, or its type's if that is later
    // (a method of a type added in 0.4 is 0.4's). empty is every version
    const FrameworkVersion &available_since_of(const FunctionDeclNode &fn);

    // true when `since` is newer than the oldest version of `home`'s framework this program still runs on
    bool newer_than_minimum(const FrameworkVersion &since, const Module &home);

    // **a call the oldest supported framework may not have** has to sit in `if (available(...))`.
    // asked of modules this build compiles in; an interface and a linked image were checked in the
    // framework's own build. a shipped body (AST::shipped_bodies_to_check) is asked of its own
    // framework too: it may run on any version since its own `#[available:]`
    void check_framework_availability(Module &module, const Bundle &bundle, Collector &collector, bool linked_from_image);
};

#endif
