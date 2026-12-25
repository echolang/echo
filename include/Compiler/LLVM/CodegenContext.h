#ifndef CODEGENCONTEXT_H
#define CODEGENCONTEXT_H

#pragma once

#include "eco.h"
#include "Compiler/CompilerException.h"
#include "Compiler/CompilerOptions.h"
#include "Compiler/RuntimeSymbols.h"
#include "Compiler/LLVM/CompilationUnit.h"
#include "Compiler/LLVM/Codegen/CodegenValue.h"
#include "Compiler/LLVM/Codegen/ProcessIdentity.h"
#include "Compiler/LLVM/Codegen/ReturnAbi.h"
#include "Compiler/LLVM/Codegen/SizedLayout.h"
#include "Compiler/LLVM/Codegen/TbaaTree.h"
#include "AST/ASTCoreTypes.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ASTValueType.h"
#include "AST/TypeDeclNode.h"

#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>

#include <cassert>
#include <filesystem>
#include <memory>
#include <optional>
#include <stack>
#include <string>
#include <unordered_map>
#include <vector>

namespace llvm
{
    class Constant;
    class Function;
};

namespace AST
{
    class File;
    class Visitor;
    class VarDeclNode;
    class FunctionDeclNode;
    class ChainBaseNode;
    class AttrPlanTable;
};

namespace Compiler::LLVM
{
    class TypeLowering;
    class LValueCodegen;
    class ClassCodegen;
    class AbortCodegen;
    class AtomicCodegen;
    class SimdCodegen;
    class MemoryCodegen;
    class StaticStorageCodegen;
    class ProcessCodegen;
    class DebugPrintCodegen;
    class ErasureCodegen;
    class AbiCodegen;
    class DebugInfoCodegen;
    class StmtCodegen;
    class ProfileCodegen;
    class CoverageCodegen;
    class SourceLocationCodegen;

    // shared mutable state threaded through every codegen subsystem. owns the llvm context and
    // builder, the per-module compilation units, and the transient value/variable bookkeeping the
    // visitor recursion relies on. the subsystems (TypeLowering, ExprCodegen, StmtCodegen,
    // TypeDeclCodegen, Backend) all hold a reference to one of these and talk to the shared state
    // exclusively through it
    struct CodegenContext
    {
        std::unique_ptr<llvm::LLVMContext> llvm_context;
        std::unique_ptr<llvm::IRBuilder<>> builder;

        // what the invocation asked for. read through its predicates rather than compared, so that
        // every check the compiler can skip skips together
        CompilerOptions options;

        // the stdlib types the compiler names, bound by `#[echoc::core: ...]` during parsing. published here
        // by compile_bundle rather than reached for, so codegen never holds the whole collector - the
        // only thing it needs from it is which declared type is `string`
        const AST::CoreTypes *core_types_ptr = nullptr;

        // interned attr::of tables, published beside core_types so the builtin call and
        // emit_attr_tables agree on one plan. AttrPlanTable is forward-declared; the AST owner
        // is the complete type
        const AST::AttrPlanTable *attr_plans = nullptr;

        // **can anything in this program hash a key**: a `#[echoc::builtin: hash_seed]` is in the bundle.
        // without it the startup draw is a getenv and an entropy call nothing would ever read
        bool program_hashes = true;

        const AST::CoreTypes &core_types() const {
            assert(core_types_ptr && "core types not published - compile_bundle must set them");
            return *core_types_ptr;
        }

        // where the fields of the bound `string` and `string::view` sit, resolved **once** beside the
        // binding above rather than per literal: it is a fact about the program, not about the node
        // being lowered, and the diagnostic for a malformed stdlib string should fire once whether or
        // not some literal happens to reach codegen. nullopt when no stdlib declared one at all
        std::optional<AST::CoreStringLayout> string_layout;

        const AST::CoreStringLayout &core_string_layout() const {
            assert(string_layout.has_value() && "string layout not resolved - compile_bundle must resolve it");
            return string_layout.value();
        }

        // the same fact for `crash::info`: resolved once beside the binding, not per abort.
        // nullopt when nothing declared one - `--no-stdlib`, and a program that never bound
        // `#[echoc::core: crash_info]`. the abort thunk is still piece-wise then; only hook *dispatch*
        // needs this
        std::optional<AST::CoreCrashInfoLayout> crash_info_layout;

        const AST::CoreCrashInfoLayout &core_crash_info_layout() const {
            assert(crash_info_layout.has_value() && "crash info layout not resolved - compile_bundle must resolve it");
            return crash_info_layout.value();
        }

        std::optional<AST::CoreSourceLocationLayout> source_location_layout;

        const AST::CoreSourceLocationLayout &core_source_location_layout() const {
            assert(source_location_layout.has_value() && "source location layout not resolved");
            return source_location_layout.value();
        }

        // the two words a string is read as: the bytes and how many of them.
        //
        // the value is a `string::view`. a `string` becomes one first, through
        // `string_as_view`, so this never has to know how the live bytes are stored.
        // resolved by index off the layout the core binding published, never by
        // position (see AST::resolve_core_string_layout)
        //
        // takes a value rather than an address: both askers already hold one, and a substring shares its
        // owner's buffer, so there is nothing here to load through
        struct StringWindow
        {
            llvm::Value *bytes;
            llvm::Value *size;
        };

        StringWindow gen_string_window(llvm::Value *view, const char *prefix);

        // a `string` becomes a `view` through the conversion the type already
        // declared. a view is handed back as-is. a hand-declared `#[echoc::core: string]`
        // with no conversion still has a live window, and that is the fallback
        llvm::Value *string_as_view(
            llvm::Value *value,
            const AST::ValueType &type,
            const char *prefix
        );

        // `{ ptr, size }` over static bytes. `std::embed::bytes`, and the window inside a string literal
        llvm::Constant *string_view_constant(const std::string &bytes, const AST::ValueType &type);

        // a `string` constant of these bytes: the view above plus a null owner. the same lowering
        // a literal uses. abi::symbol / slot_symbol share it so a table name is one spelling
        llvm::Constant *string_constant(const std::string &bytes, const AST::ValueType &type);

        // **the caller's half of the return ABI, and the only place a call to an Echo function is
        // emitted.** echo, die and dprint convert a `string` through this, and every ordinary
        // call does too - one dance, because a site that allocated the slot and forgot the
        // attribute is a *miscompile*
        llvm::CallInst *emit_call(
            llvm::FunctionCallee callee,
            std::vector<llvm::Value *> &args,
            const ReturnAbi &abi
        );

        // the llvm::Function a declaration was emitted as, declared into this unit
        // on demand. null when nothing was emitted for it; the caller phrases the diagnostic
        llvm::Function *llvm_function(const AST::FunctionDeclNode *decl);

        // the registry an interface **widening** needs, published here by compile_bundle for the reason
        // core_types_ptr above is - so codegen still never holds the whole collector.
        //
        // why codegen needs it at all: an erased value carries its vtable, and the vtable is resolved
        // where the concrete class is still known, which is the widening site. filling it means asking
        // AST::interface_implementations which declaration answers each requirement, and matching a
        // *generic* interface's requirement (`Comparable<Money>`'s `T`) against its implementor
        // re-substitutes that type. every such lookup is a cache hit by now - the type checker resolved
        // the same conformance before codegen ran - so this interns nothing new
        AST::TypeRegistry *type_registry_ptr = nullptr;

        AST::TypeRegistry &type_registry() const {
            assert(type_registry_ptr && "type registry not published - compile_bundle must set it");
            return *type_registry_ptr;
        }

        // this invocation's data layout and triple, published by Backend::init_target before any
        // module is created so that every module carries them from the start. this is what makes
        // a compile-time `size_of<T>()` answer the same number the running program will see -
        // asking a layout-less module gives LLVM's defaults, which match no real target
        std::optional<SizedLayout> data_layout;
        std::string target_triple;

        const SizedLayout &layout() const {
            assert(data_layout.has_value() && "target not initialized - Backend::init_target must run before codegen");
            return data_layout.value();
        }

        std::vector<std::unique_ptr<CmpUnit>> cmp_units;
        std::unordered_map<std::string, CmpUnit *> cmp_unit_map;

        CmpUnit *current_cmp_unit = nullptr;
        AST::File *current_file = nullptr;

        // the file a function was written in. DeclarationOrigin, so an ODR-shared body's
        // DISubprogram does not depend on which walk reached it. a miss falls back to the
        // ambient file: a minted declaration that never stamped origin
        AST::File *file_of(const AST::FunctionDeclNode *decl) const {
            if (decl != nullptr && decl->declared_in.file != nullptr) {
                return const_cast<AST::File *>(decl->declared_in.file);
            }

            return current_file;
        }

        // a token names its own file (`TokenReference::file`) and whether this compiler minted it
        // (`TokenReference::is_minted`). there is no bundle-wide scan and no ambient fallback for
        // either question

        // **where each declared type was written.** a type's description is emitted into every
        // unit that mentions it, so the file and line come off the TypeDeclNode, not the
        // ambient unit. an instantiation has no declaration node of its own: template_or_self
        struct TypeSite
        {
            AST::File *file = nullptr;
            uint32_t line = 0;
        };

        std::optional<TypeSite> site_of(const AST::ComplexType *type) const {
            if (type == nullptr) {
                return std::nullopt;
            }

            const AST::ComplexType *home = type->template_or_self();
            AST::TypeDeclNode *decl = home->declaration;
            if (decl == nullptr || !decl->name_token.has_value()) {
                return std::nullopt;
            }

            const TokenReference &token = decl->name_token.value();
            AST::File *file = token.file();
            if (file == nullptr) {
                file = const_cast<AST::File *>(home->declared_in.file);
            }

            if (file == nullptr) {
                return std::nullopt;
            }

            return TypeSite{ file, token.line() };
        }

        // the function declaration currently being generated, set/restored around each function
        // body so codegen errors can name their enclosing function. null at global scope
        AST::FunctionDeclNode *current_function = nullptr;

        // **where this function writes its answer, when the answer comes back through storage.** null for
        // every function whose return fits in registers, which is the whole of the condition -
        // Compiler::LLVM::return_abi_for owns it and each of the four sites asks that rather than deciding.
        //
        // set and restored around each body like current_function, a body being able to hold another's
        llvm::Value *sret_pointer = nullptr;
        llvm::Type *sret_type = nullptr;

        std::stack<CodegenValue> value_stack;

        // the block a statement goes on in behind an operand that never came back
        llvm::BasicBlock *unreached_block = nullptr;

        // slots of the function body currently being emitted. StmtCodegen::gen_function_decl
        // clears it, so a hit is this function's alloca and not another body's
        std::unordered_map<AST::VarDeclNode *, llvm::Value *> var_map;

        // **the place each `?->` currently being lowered seated its unwrapped base at**, keyed on the
        // marker so a nested chain names its own slot rather than whichever was pushed last.
        //
        // here rather than on ExprCodegen because two subsystems read it: the expression arm, for the
        // marker in value position, and LValueCodegen, for a method receiver or a write through the chain.
        // an LValue so provenance travels with the address: `$p->inner?->bump()` through a `ptr<W>` is
        // raw, and a typed tag on that access is C's strict aliasing over a language that does not have it
        //
        // a place-base wrapped optional *borrows* the payload - the chain base is a GEP to `__value`,
        // nothing is retained into it and nothing dropped out, exactly as a method's `$this` borrows
        // what it was handed. a non-place base still spills
        std::unordered_map<AST::ChainBaseNode *, LValue> chain_base_slots;

        // **where a `break` and a `continue` go**, innermost last.
        //
        // two blocks per loop rather than the loop's AST node, because the two are different edges - and
        // because that is the only thing a C-style `for` would need: its step block goes in
        // `continue_block` and nothing else here changes. for a `while` the continue target is the
        // condition block, since the condition *is* the step
        //
        // here rather than on StmtCodegen for chain_base_slots' reason: the loop pushes it and the exit
        // reads it, and one owner is what keeps the two from disagreeing about which loop is innermost
        struct LoopTarget
        {
            llvm::BasicBlock *break_block = nullptr;
            llvm::BasicBlock *continue_block = nullptr;
        };

        std::vector<LoopTarget> loop_targets;

        // the owning LLVMCompiler, so subsystems can recurse into child nodes through the single
        // AST::Visitor that the node accept() dispatch requires.
        AST::Visitor *visitor = nullptr;

        // the type-lowering subsystem, reachable from any subsystem that needs to map an
        // AST::ValueType to an llvm::Type.
        TypeLowering *types = nullptr;

        // **the type-based alias tree**, minted once beside the llvm context it hangs its nodes off.
        // one tree and not one per unit, deliberately: MDNodes are owned by the context, so two units
        // sharing it must share the leaves too or an `int32` access in one would carry a node that
        // is merely *equal* to the other's rather than the same, and LLVM compares them by pointer
        //
        // see TbaaTree.h for what may be tagged and, more importantly, what may not
        std::unique_ptr<TbaaTree> tbaa;

        // the lvalue subsystem: the single place that turns an expression into an address
        // every read, write and address-of goes through it, so they cannot drift apart
        LValueCodegen *lvalues = nullptr;

        // the class subsystem: allocation and the two reference-count operations. reachable from the
        // statement and expression subsystems, which is where the tree says a retain or a release goes
        ClassCodegen *classes = nullptr;

        // the abort subsystem: the one owner of how a program stops. every stop site - `die`, a
        // failed `assert`, the null narrowing check - goes through it, so they share one runtime,
        // one message shape and one release-mode gate
        AbortCodegen *abort = nullptr;

        // the statement protocol gen_scope uses: debug location, leftover values, stop on a
        // terminator. TemporaryBind fills go through it so they cannot drift
        StmtCodegen *stmts = nullptr;

        // the seven `mem::atomic::` verbs. one protocol, one file - see AtomicCodegen.h
        AtomicCodegen *atomics = nullptr;

        // the `simd::` verbs, the elementwise operators, and packed-vector alignment
        SimdCodegen *simd = nullptr;

        // the memory subsystem: the one owner of where heap memory comes from. the class subsystem's
        // boxes and environments and the stdlib's raw buffers both go through it, which is what makes
        // "how much is still outstanding" a question with an answer at all
        MemoryCodegen *memory = nullptr;

        // the process subsystem: the one owner of where a program's arguments and environment come
        // from. the entry point fills it in and the three `process_*` builtins read it back, which is
        // the whole of how anything the platform hands `main` reaches Echo
        ProcessCodegen *process = nullptr;

        // the static-storage subsystem: the one owner of where a static property's storage comes
        // from, when it is filled and when it is torn down. reachable from the lvalue subsystem,
        // which is where every access to one goes through
        StaticStorageCodegen *statics = nullptr;

        // the debug-print subsystem: the whole of how `dprint` renders a value. reachable from the
        // expression subsystem, which is where the builtin's call site is - and its own subsystem
        // because it carries state across a recursion and creates basic blocks, neither of which an
        // expression arm may do
        DebugPrintCodegen *debug_print = nullptr;

        // owning class-handle erasure: `erased::from`, retain/release, and `assume`. reachable from
        // the expression subsystem, which is where those builtins are called
        ErasureCodegen *erasure = nullptr;

        // ABI tables and the `abi::` builtins. reachable from the expression
        // subsystem, which is where those builtins are called
        AbiCodegen *abi = nullptr;

        // the debug-info subsystem: the whole of what a debugger is told. every entry point on it is a
        // no-op with `-g` off, which is what keeps the call sites free of a flag check - and it is its
        // own subsystem for AbortCodegen's reason, being state carried across a whole function body
        // rather than a fact about the node in hand
        DebugInfoCodegen *debug_info = nullptr;
        ProfileCodegen *profile = nullptr;
        CoverageCodegen *coverage = nullptr;
        SourceLocationCodegen *source_loc = nullptr;

        // `__eco_static_once` names pthread_self / sched_yield. set when that helper is
        // emitted, read by the driver so the compiler-introduced symbols carry their own
        // link requirement rather than borrowing the stdlib's
        bool needs_pthread = false;

        llvm::Module *current_module() {
            return current_cmp_unit->llvm_module.get();
        }

        // declares a libc function into the current module, or hands back the one already there
        //
        // the RC runtime, the abort runtime and `echo` are all *emitted* rather than linked, so
        // each needs a handful of C symbols with no stdlib declaration behind them. spelled out per
        // symbol they had already drifted - `printf` still uses the legacy typed pointer, and only
        // `exit` remembered its attributes - so this is the one spelling. the enumerator is the
        // table RuntimeSymbols owns, so a name cannot be inserted without a row
        llvm::FunctionCallee libc_callee(
            RuntimeSymbol symbol,
            llvm::Type *return_type,
            llvm::ArrayRef<llvm::Type *> parameter_types,
            bool variadic = false
        )
        {
            return current_module()->getOrInsertFunction(
                runtime_symbol_name(symbol),
                llvm::FunctionType::get(return_type, parameter_types, variadic)
            );
        }

        // a libc data symbol, the twin of libc_callee. environ and stdout are
        // globals; inserting them by string would leave them unreserved
        llvm::GlobalVariable *libc_global(RuntimeSymbol symbol, llvm::Type *type)
        {
            llvm::Constant *inserted = current_module()->getOrInsertGlobal(
                runtime_symbol_name(symbol),
                type
            );
            auto *global = llvm::dyn_cast<llvm::GlobalVariable>(inserted);
            assert(global && "libc data symbol collided with a non-global of the same name");
            return global;
        }

        // the object is for this machine, so CRT names follow the emit row rather
        // than `--target-os`. that flag only picks `#[if:]` arms; it does not retarget
        bool targeting_windows() const {
            return options.codegen.is_windows();
        }

        bool targeting_wasm() const {
            return options.codegen.is_wasm();
        }

        // size_t on this target: malloc, write, memcpy. follows the data layout so
        // wasm32 is i32 and every host this compiler has shipped is i64
        llvm::IntegerType *size_int_ty() const {
            return layout().getIntPtrType(*llvm_context);
        }

        // trunc or zext onto size_int_ty(). malloc and write lengths are
        // this question
        llvm::Value *as_size(llvm::Value *size)
        {
            llvm::Type *size_ty = size_int_ty();
            if (size->getType() == size_ty) {
                return size;
            }

            if (size->getType()->getIntegerBitWidth() > size_ty->getIntegerBitWidth()) {
                return builder->CreateTrunc(size, size_ty, "size");
            }

            return builder->CreateZExt(size, size_ty, "size");
        }

        // `write(fd, ptr, len)` on POSIX, `_write` on Windows UCRT. POSIX length
        // is size_t; Windows truncates to i32 because that is the CRT's count
        // answers what the write returned, negative on failure, for a caller that has a use for it
        llvm::Value *emit_libc_write(int fd, llvm::Value *ptr, llvm::Value *len)
        {
            llvm::Type *i32 = llvm::Type::getInt32Ty(*llvm_context);
            llvm::Type *opaque_ptr = opaque_ptr_type();
            llvm::Value *fd_val = llvm::ConstantInt::get(i32, fd);

            if (targeting_windows()) {
                llvm::Value *count = builder->CreateTrunc(len, i32, "write.n");
                return builder->CreateCall(
                    libc_callee(RuntimeSymbol::t_win_write, i32, { i32, opaque_ptr, i32 }),
                    { fd_val, ptr, count }
                );
            }

            llvm::Type *count_ty = size_int_ty();
            return builder->CreateCall(
                libc_callee(RuntimeSymbol::t_write, count_ty, { i32, opaque_ptr, count_ty }),
                { fd_val, ptr, as_size(len) }
            );
        }

        // the opaque `ptr`, spelled once - it appears in almost every emitted runtime signature
        llvm::Type *opaque_ptr_type() const {
            return llvm::PointerType::get(*llvm_context, 0);
        }

        // a **zero-initialized linkonce_odr global** in the current module, or the one already there.
        //
        // the emitted runtime's state lives in these - the allocation counter and the three process
        // globals - and every one of them wants the same three properties for the same reason the runtime
        // functions beside them do: emitted per unit rather than linked, folded by the linker, and
        // starting at zero so a unit whose `main` never ran the capture reads a defined value rather than
        // whatever was there. spelled per subsystem they were two identical copies of this
        llvm::GlobalVariable *get_or_create_odr_global(const char *symbol, llvm::Type *type) {
            if (auto *existing = current_module()->getGlobalVariable(symbol, true)) {
                return existing;
            }

            auto *global = new llvm::GlobalVariable(
                *current_module(),
                type,
                /*isConstant=*/false,
                llvm::GlobalValue::LinkOnceODRLinkage,
                llvm::Constant::getNullValue(type),
                symbol
            );

            // an atomic access to a global with unstated alignment is a verifier error at best
            // and two units disagreeing about one linkonce_odr symbol at worst
            global->setAlignment(layout().getABITypeAlign(type));

            // every one of these is the runtime's state, which a process has exactly one of
            mark_process_identity(*global);
            return global;
        }

        // **where the builder goes, and the one place it goes there.**
        //
        // an IRBuilder's debug location is *sticky* across SetInsertPoint. Inside a statement that is
        // exactly right - every block an `if` or a `while` creates belongs to the statement that wrote
        // it - but a **merge block created after one carries a location from inside an arm**, and the
        // block a following statement lands in carries the previous statement's until something sets
        // it. Neither is a verifier error and neither shows up in a dump: the failure is a debugger
        // stepping to a line the program is not on.
        //
        // so the location travels with the move, and there is no second spelling of moving the builder.
        // beside entry_alloca for its reason - the alternative is a rule that fourteen call sites have
        // to remember, which is the shape gen_load and gen_store already exist to avoid
        void set_insert_point(llvm::BasicBlock *block);

        // the restoring form, for an emitter that stepped out of a body to build a thunk and is putting
        // the builder back where it found it. Two spellings of the move would be two answers to whether
        // the location travels with it, which is the one thing this exists to settle
        void set_insert_point(llvm::BasicBlock *block, llvm::BasicBlock::iterator point);

        // **has the block being emitted into already ended?** one question with many askers, and
        // the answer to all of them is "then emit nothing more here": gen_scope stops walking a
        // scope, gen_function_decl declines to synthesize a second terminator, the if/while arms
        // decline to branch, and compile_bundle's main epilogue declines to return
        //
        // named because a second terminator in one block fails the verifier, so every emitter that
        // can follow a `return`, a `die` or a `break` owes this check
        bool block_is_terminated() const {
            llvm::BasicBlock *block = builder->GetInsertBlock();
            return block != nullptr && block->getTerminator() != nullptr;
        }

        // **every stack slot in the language comes from here.**
        //
        // an `alloca` is an instruction, not a declaration, so it re-runs every time control reaches it -
        // and the builder stands wherever the emitter that asked happens to be. a local declared in a loop
        // body was therefore allocated once per iteration, growing the stack until the function returned,
        // with no `llvm.stackrestore` anywhere to give it back. `-O` did not take it back either: mem2reg
        // and SROA only promote allocas they find in the entry block, so the loop local nobody could
        // promote was also the one most worth promoting
        //
        // the entry block runs exactly once per call, which is the lifetime a slot actually wants. it is
        // also where LLVM's own frontends put theirs, and what the whole "static alloca" contract is
        //
        // **only the slot travels.** an initializing or zeroing store is a statement and stays where it
        // was written - see StmtCodegen::ensure_var_slot, whose zero-init has to re-run once per turn of a
        // loop for a `Foo $x;` to be re-cleared. hoisting the two together is the mistake this splits
        llvm::AllocaInst *entry_alloca(llvm::Type *type, const llvm::Twine &name) {
            llvm::BasicBlock &entry = builder->GetInsertBlock()->getParent()->getEntryBlock();

            // **after the slots already there, not in front of them.** getFirstInsertionPt alone would put
            // each new one at the top, so a function's parameters came out in reverse and every IR golden
            // had to be rewritten for no reason. past the run instead keeps the allocas contiguous and in
            // the order they were asked for, which is what the emitters here have always produced -
            // getFirstNonPHIOrDbgOrAlloca is exactly that point, and it skips *static* allocas only, which
            // is all of them because this is the one place they are minted and it never passes an array size
            //
            // its own builder rather than a save/restore of the shared one: this is called from the middle
            // of emitting something else, and an early return between the two would leave the shared
            // insert point stranded in the entry block
            llvm::IRBuilder<> at_entry(&entry, entry.getFirstNonPHIOrDbgOrAlloca());

            return at_entry.CreateAlloca(SizedLayout::require_sized(type), nullptr, name);
        }

        void push(CodegenValue value) {
            value_stack.push(value);
        }

        void push_scalar(llvm::Value *ssa) {
            push(CodegenValue::scalar(ssa));
        }

        CodegenValue pop_value() {
            // a void call pushes nothing. TypeChecker refuses that in a value position; this is
            // the seam if that gate is bypassed, so the failure is a located ICE rather than
            // top() on an empty stack (exit 139, no message)
            if (value_stack.empty()) {
                throw error("value stack empty - a void expression was used as a value");
            }

            CodegenValue value = value_stack.top();
            value_stack.pop();
            return value;
        }

        // SSA only. a memory aggregate is `materialize` or `pop_value`
        llvm::Value *pop_scalar() {
            return pop_value().scalar();
        }

        // **every operand is generated and claimed here.** one that leaves on every way (`return match` over arms
        // that all return, `die() as T`) ends its block, and whoever reads it would go on behind the terminator.
        // so the reader is given a block nothing reaches and a poison to read there, and asks nothing
        CodegenValue gen_value(AST::ExprNode &expr);
        llvm::Value *gen_scalar(AST::ExprNode &expr) {
            return gen_value(expr).scalar();
        }

        // the same of what may answer nothing at all, as a void call does
        std::optional<CodegenValue> try_gen_value(AST::ExprNode &expr);

        // a statement read what never came, so nothing behind it runs either
        void close_unreached_block();

        // an SSA value for a destination that cannot take an aggregate address: a phi, a
        // comparison, a C-ABI argument. Echo by-value aggregates go through
        // TypeLowering::outgoing_argument, which asks ArgumentAbi rather than loading the
        // struct as a first-class value. a large aggregate is loaded here and nowhere else
        llvm::Value *materialize(const CodegenValue &value, const char *name);

        // the module whose file-scope statements become the C `main`. Defaults to ECO_MAIN_MODULE_NAME,
        // which is what loose sources on the command line are collected into.
        //
        // it is a *name* rather than the constant because a project is not a pile of files: `echoc run` in a
        // directory holding a module.eco compiles that manifest, and a manifest calls its module whatever
        // the project is called. Requiring `#[module: "main"]` to make a project runnable would be naming
        // the compiler's internals in every user's manifest
        std::string entry_module_name = ECO_MAIN_MODULE_NAME;

        // the one file of that module whose root is the program, when a target named one.
        //
        // **empty means every file root of the entry module is**, which is what loose sources on the
        // command line and a manifest declaring no target both get - and what every program compiled
        // before targets existed got. A target narrows it to one file, so a module holding two entries
        // produces two programs rather than one concatenation of both in filename order.
        //
        // a path rather than an AST::File*, because it is settled from the manifest before the bundle
        // that would hold the file exists. Absolute, as AST::File::get_path() is
        std::filesystem::path entry_file;

        // is this compile for a test run, in which case **no file root becomes the program at all**.
        //
        // `main` is still emitted and is still the three-argument C one - the process globals have to be
        // captured, or `std::env::args()` inside a test reads a global nothing filled in - but its body is
        // the prologue and a `ret 0`. Whatever program the module happens to be does not run: a test asked
        // for is a test, not a test after the application it sits in.
        //
        // deliberately **not** a fourth answer inside file_is_entry, which owns *narrowing* - "which of
        // these files is the program" and "is there a program at all" are two questions, and folding the
        // second into the first is how a target-less module would have started answering false
        bool test_mode = false;

        // `main` dispatches on `ECO_INTERNAL_RUN_TEST`. only a linked runner wants that ladder;
        // a leftover env var must not run a test inside a `run` prologue
        bool emit_native_test_runner = false;

        // what `echoc test` will call: the mangled name, and the module that declared it - a runner
        // over several roots makes that root's program the current one first. empty on a
        // `run`/`build`. a native runner's `main` looks them up, and DCE cannot drop a test nothing
        // in `main` appeared to reach
        struct RunnerTest
        {
            std::string symbol;
            std::string module;
        };

        std::vector<RunnerTest> runner_tests;

        // the main compilation unit, or nullptr if the bundle has no main module yet
        CmpUnit *main_cmp_unit();

        // is this file the one whose root becomes `main`. **true for every file when no target named
        // one**, which is what keeps a target-less program the concatenation it has always been
        bool file_is_entry(const AST::File &file) const;

        std::string llvm_err_str();

        // a human-readable description of the current codegen location, e.g. "in function 'foo'"
        // or "at global scope", suffixed onto codegen error messages
        std::string function_context() const;

        Compiler::InternalCompilerException error(std::string message);
    };

    // pushes a loop's two exit targets for the duration of its **body**, the codegen mirror of
    // AST::LoopScope. it must never wrap a loop's condition: a `break` written in one belongs to an
    // enclosing loop, and a stack pushed too early sends it to the wrong merge block - valid IR, wrong
    // program, and nothing downstream can tell
    struct LoopTargetScope
    {
        CodegenContext &ctx;

        LoopTargetScope(CodegenContext &ctx, llvm::BasicBlock *break_block, llvm::BasicBlock *continue_block)
            : ctx(ctx)
        {
            ctx.loop_targets.push_back(CodegenContext::LoopTarget{break_block, continue_block});
        }

        LoopTargetScope(const LoopTargetScope &) = delete;
        LoopTargetScope &operator=(const LoopTargetScope &) = delete;

        ~LoopTargetScope() {
            ctx.loop_targets.pop_back();
        }
    };
};

#endif
