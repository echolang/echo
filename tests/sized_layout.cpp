#include <catch2/catch_test_macros.hpp>

#include "Compiler/CompilerException.h"
#include "Compiler/LLVM/Codegen/SizedLayout.h"

#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>

using Compiler::InternalCompilerException;
using Compiler::LLVM::SizedLayout;

TEST_CASE( "a size is refused until the type and every field of it has a body", "[codegen][layout]" )
{
    llvm::LLVMContext context;
    const SizedLayout layout{ llvm::DataLayout("e-i64:64-n32:64") };
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);

    llvm::StructType *inner = llvm::StructType::create(context, "inner");
    llvm::StructType *pair = llvm::StructType::create(context, { llvm::Type::getInt1Ty(context), inner }, "pair");
    llvm::Type *two = llvm::ArrayType::get(pair, 2);

    for (llvm::Type *type : { static_cast<llvm::Type *>(inner), static_cast<llvm::Type *>(pair), two }) {
        REQUIRE_THROWS_AS( layout.getTypeAllocSize(type), InternalCompilerException );
        REQUIRE_THROWS_AS( layout.getTypeSizeInBits(type), InternalCompilerException );
        REQUIRE_THROWS_AS( layout.getABITypeAlign(type), InternalCompilerException );
    }

    REQUIRE_THROWS_AS( layout.getStructLayout(pair), InternalCompilerException );
    REQUIRE_THROWS_AS( layout.getTypeAllocSize(nullptr), InternalCompilerException );
    REQUIRE_THROWS_AS( layout.getTypeAllocSize(llvm::Type::getVoidTy(context)), InternalCompilerException );

    // the refusal kept nothing, so the real size is what is answered once there is one
    inner->setBody({ i64, i64 });
    REQUIRE( layout.getTypeAllocSize(inner).getFixedValue() == 16 );
    REQUIRE( layout.getTypeAllocSize(pair).getFixedValue() == 24 );
    REQUIRE( layout.getStructLayout(pair)->getElementOffset(1).getFixedValue() == 8 );
    REQUIRE( layout.getTypeAllocSize(two).getFixedValue() == 48 );
}
