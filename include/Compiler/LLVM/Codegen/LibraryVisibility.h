#ifndef LIBRARYVISIBILITY_H
#define LIBRARYVISIBILITY_H

#pragma once

namespace llvm
{
    class Module;
};

namespace Compiler::LLVM
{
    struct CodegenContext;

    // what a native image keeps visible beyond its DLLExport markers
    struct ExportPolicy
    {
        // process-identity globals (Codegen/ProcessIdentity.h): the loader binds them to the copy
        // the process already has
        bool keep_identity = false;

        // every strong definition: a framework's own functions, including the ones a consumer's
        // generic instances call
        bool export_definitions = false;
    };

    // hide defined symbols except those with DLLExport, and what the row's policy keeps
    void hide_non_exported_symbols(CodegenContext &ctx);
    void hide_non_exported_symbols(llvm::Module &module, const ExportPolicy &policy = {});
};

#endif
