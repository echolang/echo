#include "Compiler/LLVM/Codegen/SizedLayout.h"

#include "Compiler/CompilerException.h"

#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/raw_ostream.h>

#include <fmt/core.h>

#include <string>
#include <utility>

namespace Compiler::LLVM
{

SizedLayout::SizedLayout(llvm::DataLayout layout) :
    _layout(std::move(layout))
{
}

llvm::Type *SizedLayout::require_sized(llvm::Type *type)
{
    if (type != nullptr && type->isSized()) {
        return type;
    }

    std::string spelled = "a null type";

    if (type != nullptr) {
        spelled.clear();
        llvm::raw_string_ostream(spelled) << *type;
    }

    throw InternalCompilerException(fmt::format(
        "the size of '{}' was asked for before the type was complete - this is a compiler defect",
        spelled
    ));
}

llvm::TypeSize SizedLayout::getTypeAllocSize(llvm::Type *type) const
{
    return _layout.getTypeAllocSize(require_sized(type));
}

llvm::TypeSize SizedLayout::getTypeSizeInBits(llvm::Type *type) const
{
    return _layout.getTypeSizeInBits(require_sized(type));
}

llvm::Align SizedLayout::getABITypeAlign(llvm::Type *type) const
{
    return _layout.getABITypeAlign(require_sized(type));
}

const llvm::StructLayout *SizedLayout::getStructLayout(llvm::StructType *type) const
{
    require_sized(type);
    return _layout.getStructLayout(type);
}

};
