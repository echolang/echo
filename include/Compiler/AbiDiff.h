#ifndef ABIDIFF_H
#define ABIDIFF_H

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Compiler
{
    // one difference between two interfaces. **breaking** when a program built against the old one may
    // fail to load, or load and misbehave, on an image built from the new one
    struct AbiChange
    {
        bool breaking = false;
        std::string message;
    };

    // what an interface says, as the two dumps a child echoc gives of it (`-p decls`, `-p manifest`)
    struct FrameworkInterfaceText
    {
        std::string decls;
        std::string manifest;
    };

    // `echoc abi diff old.ecoi new.ecoi`: the resilience rules from the other side. a removed public
    // function, a frozen layout that moved, a case a program relies on: those are changes. a resilient
    // class's fields, a body: a program never baked those in, so they are silence
    bool diff_framework_interfaces(
        const FrameworkInterfaceText &old_interface,
        const FrameworkInterfaceText &new_interface,
        std::vector<AbiChange> &changes,
        std::string &error
    );

    // `-p decls` and `-p manifest` of `interface`, through a child echoc
    std::optional<FrameworkInterfaceText> read_framework_interface(
        const std::filesystem::path &interface,
        std::string &error
    );
};

#endif
