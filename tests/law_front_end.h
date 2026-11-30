#ifndef TESTS_LAW_FRONT_END_H
#define TESTS_LAW_FRONT_END_H

#pragma once

#include <AST/ASTBundle.h>
#include <AST/ASTValueType.h>
#include <Compiler/CompilerOptions.h>
#include <Compiler/LLVM/Codegen/TypeLayout.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace EchoTests
{
    // the front end `echoc prove` runs, in this process, kept alive so its laws can be read
    class LawFrontEnd
    {
    public:
        // false with `error` holding why, when a module cannot be found, parsed or checked
        bool open(
            const std::vector<std::string> &named_roots,
            const std::vector<std::filesystem::path> &loose,
            bool with_stdlib,
            std::string &error
        );

        AST::Bundle &bundle() { return *_bundle; }

    private:
        Compiler::CompilerOptions _options;
        std::optional<AST::PointerSizeScope> _pointer_size;
        std::optional<Compiler::LLVM::LayoutQueryScope> _layout;
        std::unique_ptr<AST::Bundle> _bundle;
    };
};

#endif
