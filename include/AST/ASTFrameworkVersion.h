#ifndef ASTFRAMEWORKVERSION_H
#define ASTFRAMEWORKVERSION_H

#pragma once

#include <cstdint>
#include <string>

namespace AST
{
    // a version as written (for a message) and packed (AST::parse_framework_version) for a comparison.
    // empty is every version
    struct FrameworkVersion
    {
        std::string text;
        uint64_t packed = 0;

        bool empty() const {
            return text.empty();
        }
    };
};

#endif
