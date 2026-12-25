#ifndef TBAATREE_H
#define TBAATREE_H

#pragma once

#include "AST/ASTAccessFamily.h"
#include "AST/ASTValueType.h"

#include <llvm/IR/MDBuilder.h>

#include <map>
#include <utility>

namespace llvm
{
    class LLVMContext;
    class MDNode;
};

namespace Compiler::LLVM
{
    // the TBAA tree, one per LLVMContext. it separates two accesses only where AST::accesses_may_alias does.
    //
    //     byte > integer16 > integer32 > float32 > float64 > integer64 > address
    //                 \          \          \         \         \          \
    //              a `fixed` leaf under each
    //
    // two nodes alias when one is above the other. reused storage carries a node of the spine, so any two
    // such accesses alias. fixed storage carries a leaf, which aliases the spine down to its own family and
    // nothing below it. what a container's header is made of, a size and addresses, sits deepest, so a store
    // into an element is told apart from the header it was reached through
    class TbaaTree
    {
    public:
        explicit TbaaTree(llvm::LLVMContext &context);

        // the access tag for a scalar of this type, or null when the type has no family: a struct by
        // value, a void, an unresolved type parameter. null means emit nothing, which aliases everything
        llvm::MDNode *scalar_tag(const AST::ValueType &type, AST::AccessStorage storage);

    private:
        // one MDNode per node per context, so LLVM compares two accesses by pointer
        std::map<std::pair<AST::AccessFamily, AST::AccessStorage>, llvm::MDNode *> _tags;
    };
};

#endif
