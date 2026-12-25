#ifndef SYMBOLTABLE_H
#define SYMBOLTABLE_H

#pragma once

#include "AST/FunctionDeclNode.h"
#include "AST/ASTMangler.h"
#include "Compiler/LLVM/Codegen/ClassLayout.h"

#include <llvm/IR/Function.h>

#include <cstdint>
#include <deque>
#include <limits>
#include <vector>

namespace Compiler::LLVM
{
    typedef size_t function_id_t;
    typedef size_t structure_id_t;

    struct Function
    {
        const AST::FunctionDeclNode *ast_funcdecl;
        llvm::Function *llvm_func;
    };

    struct Structure
    {
        const AST::TypeDeclNode *ast_structdecl;

        // the payload layout. for a struct, and for a payload-free enum, this is the properties in
        // declaration order. for a payload enum it is `{ tag, [N x iAlign] }` - the cases overlay
        // one storage region, so size is the tag plus the widest case rather than the sum
        llvm::StructType *llvm_struct;

        // byte offset of each AST property from the aggregate base. always filled, from the
        // DataLayout after the LLVM body is set, so debug info and gep_property share one table
        std::vector<uint64_t> property_byte_offset;

        // true only for a payload enum, whose LLVM fields are no longer 1:1 with AST properties.
        // that is a TBAA fact (payload accesses are overlapping) and a GEP fact, not "the vector
        // is nonempty"
        bool packed_payload = false;

        bool has_packed_payload() const {
            return packed_payload;
        }

        // packed enum: byte offset of the overlay payload region. an indirect case stores its
        // cell pointer here. 0 when there is no packed payload
        uint64_t packed_payload_offset = 0;

        // per AST property: 1 when this payload field lives in a heap cell. empty when none do
        std::vector<char> property_in_heap;

        bool property_lives_in_heap(size_t index) const {
            return index < property_in_heap.size() && property_in_heap[index] != 0;
        }

        // per enum case ordinal: LLVM struct of an indirect case's cell, or null
        std::vector<llvm::StructType *> enum_heap_cell;

        // per AST property: the case ordinal that owns it, or ~0u for `__tag`
        std::vector<uint32_t> property_case_ordinal;

        // a class only: the heap block wrapping that payload, and the per-class identity global
        // both null for a struct, which has no block and no runtime metadata at all. see
        // Codegen/ClassLayout.h for the block's shape
        llvm::StructType *llvm_box = nullptr;
        llvm::GlobalVariable *typeinfo = nullptr;
    };

    class StructureTable
    {
    public:
        StructureTable() {
            _structures.push_back(Structure{});
        }

        structure_id_t push_structure(const AST::TypeDeclNode *structdecl, llvm::StructType *structtype);

        // registers a generic struct instantiation, which has an interned ComplexType but no
        // TypeDeclNode of its own (the layout lives on the ComplexType)
        structure_id_t push_structure(const AST::ComplexType *type, llvm::StructType *structtype);

        // the instance path lowered this ComplexType first, and a TypeDeclNode of the same type
        // has now reached create_llvm_struct_decl. map the node onto the existing row rather than
        // minting a second llvm::StructType - that overwrite is how one unit held `%Viewport.31`
        // in an optional and `%Viewport.63` on a call result
        void bind_declaration(const AST::TypeDeclNode *structdecl, structure_id_t id);

        Structure &get_structure(structure_id_t id) {
            assert(id < _structures.size());
            return _structures[id];
        }

        structure_id_t get_structure_id(const AST::TypeDeclNode *structdecl) const {
            auto it = _struct_ast_map.find(structdecl);
            if (it != _struct_ast_map.end()) {
                return it->second;
            }

            return 0;
        }

        structure_id_t get_structure_id(const AST::ComplexType *type) const {
            auto it = _struct_type_map.find(type);
            if (it != _struct_type_map.end()) {
                return it->second;
            }

            return 0;
        }

        // the bodies being filled, and the enums whose indirect cells wait for the last of them: a cell may
        // hold any of those by value, and the DataLayout keeps the size of whatever it is asked to measure
        size_t filling = 0;
        std::vector<std::pair<structure_id_t, const AST::ComplexType *>> waiting_cells;

    private:
        // a deque so push_structure keeps Structure references valid. callers that intern
        // during a layout still take an id and re-fetch (fill_structure_body, build_class_box)
        std::deque<Structure> _structures;
        std::unordered_map<const AST::TypeDeclNode *, structure_id_t> _struct_ast_map;
        std::unordered_map<const AST::ComplexType *, structure_id_t> _struct_type_map;
    };

    class FunctionTable
    {
        std::vector<Function> _functions;
        std::vector<std::string> _function_names;
        std::unordered_map<std::string, function_id_t> _function_name_map;
        std::unordered_map<const AST::FunctionDeclNode*, function_id_t> _function_ast_map;

    public:

        FunctionTable() {
            // always insert a dummy function at index 0
            // because 0 is reserved for "no function"
            _functions.push_back({ nullptr, nullptr });
            _function_names.push_back("");
        };

        function_id_t push_function(std::string mangled_name, const AST::FunctionDeclNode *funcdecl, llvm::Function *func) {
            _functions.push_back({ funcdecl, func });
            _function_names.push_back(mangled_name);

            auto id = _functions.size() - 1;
            _function_name_map[mangled_name] = id;
            _function_ast_map[funcdecl] = id;

            return id;
        }

        Function &get_function(function_id_t id) {
            return _functions[id];
        }

        const Function &get_function(function_id_t id) const {
            return _functions[id];
        }

        llvm::Function *get_llvm_function(function_id_t id) {
            return _functions[id].llvm_func;
        }

        const llvm::Function *get_llvm_function(function_id_t id) const {
            return _functions[id].llvm_func;
        }

        function_id_t get_function_id(const std::string &name) const {
            auto it = _function_name_map.find(name);
            if (it != _function_name_map.end()) {
                return it->second;
            }
            return 0;
        }

        function_id_t get_function_id(const AST::FunctionDeclNode *funcdecl) const {
            auto it = _function_ast_map.find(funcdecl);
            if (it != _function_ast_map.end()) {
                return it->second;
            }

            return 0;
        }

        function_id_t get_function_id_by_name(const std::string &name) const {
            auto it = _function_name_map.find(name);
            if (it != _function_name_map.end()) {
                return it->second;
            }

            return 0;
        }

        const std::string &get_function_name(function_id_t id) const {
            return _function_names[id];
        }

        // includes the dummy at index 0. walk from 1
        size_t size() const {
            return _functions.size();
        }
    };
};


#endif
