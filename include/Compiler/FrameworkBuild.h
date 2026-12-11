#ifndef FRAMEWORKBUILD_H
#define FRAMEWORKBUILD_H

#pragma once

#include "Compiler/CodegenTarget.h"
#include "Compiler/FrameworkInterface.h"
#include "Parser/ManifestParser.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace AST
{
    class Bundle;
    class DiagnosticRenderer;
    class ObjectPrivacy;
};

namespace Compiler
{
    struct DriverOptions;
    struct TargetFacts;

    // **a framework image and every program linking it are one process's code**, so neither may keep
    // something of its own apart (one merged unit, or an allocation cache per image). `subject` opens the
    // sentence: "'ui' is a framework" or "'app' links the framework 'ui'"
    bool refuse_unshared_image(
        const DriverOptions &driver,
        const AST::DiagnosticRenderer &diagnostics,
        const CodegenTarget &row,
        const std::string &subject
    );

    // what linking framework images reads of an invocation
    struct ImageLinkingInvocation
    {
        const TargetFacts &target_facts;
        const CodegenTarget &codegen;
        const std::vector<Parser::ModuleManifest> &manifests;
        const std::vector<std::filesystem::path> &roots;
    };

    // one program of the invocation, whose row learns the images it links
    struct ImageLinkingProgram
    {
        const std::string &entry_module;
        const std::filesystem::path &output;
        const Parser::ActiveTargets &active_targets;
        CodegenTarget &codegen;
    };

    // **the framework images each program links**, built before anything is compiled. a module that
    // declares a framework target is provided by that image to every other program of this invocation:
    // they still read the source, and they link the image. each image is a child `echoc build` of its
    // module, with every flag that decides what the image's code is.
    //
    // `run` and `test` compile a source framework in. an interface has no bodies, so they link its image,
    // the copy beside the interface (a throwaway binary is not looking for an install)
    bool link_framework_images(
        const DriverOptions &driver,
        const AST::DiagnosticRenderer &diagnostics,
        const ImageLinkingInvocation &invocation,
        const std::vector<ImageLinkingProgram> &programs
    );

    // the frameworks a program compiles in, at their versions, and a framework row's own modules
    void settle_framework_row(
        const std::string &entry_module,
        const std::vector<const Parser::ModuleManifest *> &manifests,
        CodegenTarget &row
    );

    // what a framework's build writes beside its image, read off the checked parse before the AST goes,
    // into `out`. nothing for any other program, or under a subcommand that writes no image. written once
    // the image linked (write_framework_interface)
    bool plan_framework_build_interface(
        const DriverOptions &driver,
        const AST::DiagnosticRenderer &diagnostics,
        AST::Bundle &bundle,
        std::optional<AST::ObjectPrivacy> &privacy,
        const CodegenTarget &row,
        const std::vector<const Parser::ModuleManifest *> &manifests,
        const std::string &entry_module,
        const Parser::ActiveTargets &active_targets,
        const std::filesystem::path &output,
        FrameworkInterface &out
    );

    // a framework's build is current only while the interface beside the image is there too: the stamp
    // records the image, and an `.ecoi` somebody removed would otherwise stay missing
    bool framework_interface_is_there(const CodegenTarget &row, const std::filesystem::path &output, const std::string &name);

    // `echoc abi diff <old> <new>`: each change on a line, breaking ones first, exit 1 when any is
    int main_abi(const DriverOptions &driver, const AST::DiagnosticRenderer &diagnostics);
};

#endif
