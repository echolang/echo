#ifndef SIZEDLAYOUT_H
#define SIZEDLAYOUT_H

#pragma once

#include <llvm/IR/DataLayout.h>

namespace llvm
{
    class LLVMContext;
    class StructType;
    class Type;
};

namespace Compiler::LLVM
{
    // **the one way this compiler asks how large a type is.** a DataLayout answers 0 for a struct with no
    // body yet, and keeps that answer once the body is there. this one refuses instead
    class SizedLayout
    {
        llvm::DataLayout _layout;

    public:
        explicit SizedLayout(llvm::DataLayout layout);

        // the type itself, or an InternalCompilerException when it, or a field of it, has no body yet
        static llvm::Type *require_sized(llvm::Type *type);

        // spelled as llvm spells them, so a reader knows which question each is
        llvm::TypeSize getTypeAllocSize(llvm::Type *type) const;
        llvm::TypeSize getTypeSizeInBits(llvm::Type *type) const;
        llvm::Align getABITypeAlign(llvm::Type *type) const;
        const llvm::StructLayout *getStructLayout(llvm::StructType *type) const;

        llvm::IntegerType *getIntPtrType(llvm::LLVMContext &context) const {
            return _layout.getIntPtrType(context);
        }

        unsigned getPointerSize() const {
            return _layout.getPointerSize();
        }

        unsigned getPointerSizeInBits() const {
            return _layout.getPointerSizeInBits();
        }

        // for a module to carry, never to ask
        const llvm::DataLayout &module_layout() const {
            return _layout;
        }
    };
};

#endif
