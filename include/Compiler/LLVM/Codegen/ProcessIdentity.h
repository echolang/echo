#ifndef PROCESSIDENTITY_H
#define PROCESSIDENTITY_H

#pragma once

#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Metadata.h>

namespace Compiler::LLVM
{
    // **one address per process**: type identity (`.typeinfo`, `.itype`, `.typeid`) and runtime state
    // (statics, the crash hook, the allocation counter). every unit defines one `linkonce_odr`; a
    // framework keeps them visible so the loader binds every image to the same copy. planted where the
    // global is minted, recovered from this metadata
    inline constexpr const char *k_process_identity_metadata = "eco.identity";

    inline void mark_process_identity(llvm::GlobalVariable &global)
    {
        global.setMetadata(k_process_identity_metadata, llvm::MDNode::get(global.getContext(), {}));
    }

    inline bool is_process_identity(const llvm::GlobalValue &global)
    {
        const auto *variable = llvm::dyn_cast<llvm::GlobalVariable>(&global);
        return variable != nullptr && variable->getMetadata(k_process_identity_metadata) != nullptr;
    }
};

#endif
