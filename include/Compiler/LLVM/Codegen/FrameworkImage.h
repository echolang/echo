#ifndef FRAMEWORKIMAGE_H
#define FRAMEWORKIMAGE_H

#pragma once

namespace AST
{
    class ComplexType;
    class FunctionCallExprNode;
};

namespace Compiler::LLVM
{
    struct CodegenContext;

    // **a resilient class of a linked image**: typeinfo is the image's (declared here, defined there),
    // and release goes through that typeinfo's deinit, whatever fields the loaded version has
    bool class_is_the_images(const CodegenContext &ctx, const AST::ComplexType &type);

    // **the lockstep check** (Compiler::framework_marker_symbol), in the entry unit. a framework exports
    // a marker byte; a program references each one from `llvm.used`, so the loader has to resolve them
    // before `main` and refuses an image built from another interface
    void emit_framework_markers(CodegenContext &ctx);

    // `available('widgets', '0.4')`: the loaded image's version, at least the one asked. the cell is
    // imported weakly; an image without one reads 0
    void gen_framework_available(CodegenContext &ctx, AST::FunctionCallExprNode &node);
};

#endif
