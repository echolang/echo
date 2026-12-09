#ifndef COMPILATIONUNIT_H
#define COMPILATIONUNIT_H

#pragma once

#include "AST/ASTModule.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ASTMangler.h"

#include "Compiler/LLVM/SymbolTable.h"

#include <llvm/IR/Module.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Compiler::LLVM
{
    // what emission asks of a unit's AST, answered by settle_unit_homes once codegen is done, so the
    // AST can be freed before ISel
    struct UnitHomes
    {
        bool settled = false;
        std::string module_name;
        // the module's files in order. a partition names them by index
        std::vector<std::filesystem::path> files;
        // the file a function was written in, by symbol. absent: one of the `__shared` buckets
        std::unordered_map<std::string, uint32_t> file_of;
        // the `__shared` bucket of a function some other module wrote, by symbol, for the ones whose
        // family (the type it is a member of) is known. absent: the symbol's own hash picks
        std::unordered_map<std::string, uint32_t> bucket_of;
    };

    struct CmpUnit
    {
        AST::Module *ast_module = nullptr;
        std::unique_ptr<llvm::Module> llvm_module = nullptr;

        FunctionTable function_table;

        std::unique_ptr<StructureTable> structure_table = nullptr;

        // the ODR-shared definitions this unit still owes a body for.
        //
        // a generated definition - a generic instantiation, a synthesized deinit or copy constructor, a
        // field-wise constructor - is not owned by any one module, so it is defined in every unit that
        // *references* it rather than once in the unit that happens to hold its declaration node. This is
        // the queue of the ones discovered so far, filled by TypeLowering::create_llvm_func_decl and
        // drained by LLVMCompiler::drain_pending_definitions.
        //
        // it has to be a queue rather than a set computed up front, because the set is not knowable up
        // front: emitting one of these bodies is what discovers the next. `array<Padded>::reserve` calls
        // `mem::realloc<Padded>`, and an interface vtable names an implementation lazily, at the widening
        // site, after every up-front scan has finished.
        //
        // **a vector, never a set** - the order definitions are appended in is the order they appear in
        // the emitted module, so a hash container would make every IR dump depend on pointer hashing
        std::vector<const AST::FunctionDeclNode *> pending_definitions;
        std::unordered_set<const AST::FunctionDeclNode *> definition_queued;

        // has Backend::prepare_unit_for_emission already run over this module? three things set it - the
        // per-unit dump and the object writer, in that order under `--print ir-units`, and the
        // whole-program `Backend::optimize`, whose merged module must not then take the O2 arm as well.
        // the dump exists precisely to show what the writer is handed, so the second call has nothing
        // left to do but pay for it again
        bool optimized = false;

        // another unit's IR was folded in. splitting by this module's files would put everything
        // else in `__shared`, and the bitcode round-trip of that blob fails (`Invalid record`)
        bool merged = false;

        UnitHomes homes;

        CmpUnit() {
            function_table = FunctionTable();
            structure_table = std::make_unique<StructureTable>();
        }
    };
};



#endif
