#ifndef FRAMEWORKINTERFACE_H
#define FRAMEWORKINTERFACE_H

#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace AST
{
    class Module;
    class ObjectPrivacy;
};

namespace Parser
{
    struct ModuleManifest;
    struct ModuleTarget;
};

namespace Compiler
{
    // **`<name>.ecoi/` beside the image**: what a program depends on instead of the framework's source.
    // object-private bodies (AST::ObjectPrivacy) are cut; a generic, `#[inline]` or default stays, and
    // so do line numbers, so a closure in a kept body is named as the image named it
    struct FrameworkInterface
    {
        std::filesystem::path directory;
        std::filesystem::path image;

        // relative to `directory`
        std::vector<std::pair<std::filesystem::path, std::string>> files;

        bool empty() const {
            return files.empty();
        }
    };

    // `<name>.ecoi/` beside `image`
    std::filesystem::path framework_interface_directory(const std::filesystem::path &image, const std::string &name);

    // the interface is complete: its manifest, and the image copied in beside it
    bool framework_interface_is_written(const std::filesystem::path &image, const std::string &name);

    // one module of the framework, plus the manifests it depended on in the framework's own build
    struct FrameworkInterfaceMember
    {
        AST::Module *module;
        const Parser::ModuleManifest *manifest;
        std::vector<const Parser::ModuleManifest *> dependencies;
    };

    // the interface of `target` of `root`, from `members` (root included). read off this parse, so the
    // bodies this build compiled decide what stays. `manifests` is what the build compiles, so a member
    // of another framework names that framework's root. false with a sentence when a source cannot be read
    bool plan_framework_interface(
        const AST::ObjectPrivacy &privacy,
        const Parser::ModuleManifest &root,
        const Parser::ModuleTarget &target,
        const std::filesystem::path &image,
        const std::vector<FrameworkInterfaceMember> &members,
        const std::vector<const Parser::ModuleManifest *> &manifests,
        FrameworkInterface &out,
        std::string &error
    );

    // after the image linked: staged files, then the image copied in
    bool write_framework_interface(const FrameworkInterface &interface, std::string &error);
};

#endif
