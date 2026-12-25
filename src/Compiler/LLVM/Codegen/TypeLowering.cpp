#include "Compiler/LLVM/Codegen/TypeLowering.h"

#include "AST/ASTFrameworkAvailability.h"
#include "AST/ASTVariadic.h"
#include "Compiler/LLVM/Codegen/IfaceValue.h"
#include "Compiler/LLVM/Codegen/ClassCodegen.h"
#include "Compiler/LLVM/Codegen/IntrinsicResolution.h"
#include "Compiler/LLVM/Codegen/LValueCodegen.h"
#include "Compiler/LLVM/Codegen/ArgumentAbi.h"
#include "Compiler/LLVM/Codegen/ReturnAbi.h"
#include "Compiler/LLVM/Codegen/StructureLayout.h"
#include "Compiler/LLVM/Codegen/DebugInfoCodegen.h"
#include "Compiler/LLVM/Codegen/FrameworkImage.h"
#include "Compiler/LLVM/CodegenContext.h"
#include "Compiler/PhaseTimings.h"

#include "eco.h"

#include "AST/ASTAccess.h"
#include "AST/ASTAtomicity.h"
#include "AST/ASTBundle.h"
#include "AST/ASTConformance.h"
#include "AST/ASTCoreTypes.h"
#include "AST/ASTFunctionEmission.h"
#include "AST/ASTMangler.h"
#include "AST/ASTNullability.h"
#include "AST/ASTTypeParam.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/ASTWasm.h"

#include <llvm/Config/llvm-config.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Type.h>
#include <llvm/TargetParser/Triple.h>

#include <fmt/core.h>

#include <cassert>
#include <optional>
#include <string>
#include <vector>

namespace
{
    // C ABI promotion of an integer narrower than `int`. switch with no tail
    std::optional<llvm::Attribute::AttrKind> c_integer_ext(const AST::ValueType &type)
    {
        if (!type.is_primitive()) {
            return std::nullopt;
        }

        switch (type.get_primitive_type()) {
        case AST::ValueTypePrimitive::t_bool:
        case AST::ValueTypePrimitive::t_uint8:
        case AST::ValueTypePrimitive::t_uint16:
            return llvm::Attribute::ZExt;
        case AST::ValueTypePrimitive::t_int8:
        case AST::ValueTypePrimitive::t_int16:
            return llvm::Attribute::SExt;
        case AST::ValueTypePrimitive::t_int32:
        case AST::ValueTypePrimitive::t_int64:
        case AST::ValueTypePrimitive::t_uint32:
        case AST::ValueTypePrimitive::t_uint64:
        case AST::ValueTypePrimitive::t_usize:
        case AST::ValueTypePrimitive::t_isize:
        case AST::ValueTypePrimitive::t_float32:
        case AST::ValueTypePrimitive::t_float64:
        case AST::ValueTypePrimitive::t_void:
        case AST::ValueTypePrimitive::t_complex:
            return std::nullopt;
        }

        assert(false && "unhandled ValueTypePrimitive in c_integer_ext");
        return std::nullopt;
    }

    // a declaration and a call spell the same attributes through this
    template <typename Callable>
    void attach_c_integer_ext(Callable &target, const AST::CallableSignature &signature)
    {
        if (const auto ext = c_integer_ext(signature.return_type)) {
            target.addRetAttr(*ext);
        }

        for (size_t i = 0; i < signature.parameter_types.size() && i < target.arg_size(); i++) {
            if (const auto ext = c_integer_ext(signature.parameter_types[i])) {
                target.addParamAttr(static_cast<unsigned>(i), *ext);
            }
        }
    }
};

namespace Compiler::LLVM
{
void TypeLowering::create_cmp_units(
    const AST::Bundle &bundle,
    const std::set<std::string> &cached_modules
)
{
    for (auto &module : bundle.modules) {
        // served from the cache: no unit, so nothing below ever declares or defines anything for it
        if (cached_modules.count(module->name) > 0) {
            continue;
        }

        // check if the module is already in the map which is not allowed
        if (_ctx.cmp_unit_map.find(module->name) != _ctx.cmp_unit_map.end()) {
            throw Compiler::InternalCompilerException(fmt::format(
                "A module named '{}' already exists, all module names of a bundle must be unique.",
                module->name
            ));
        }

        // create a new cmp unit for the module
        _ctx.cmp_units.emplace_back(std::make_unique<Compiler::LLVM::CmpUnit>());
        auto &cmp_unit = _ctx.cmp_units.back();
        cmp_unit->ast_module = module.get();
        cmp_unit->llvm_module = std::make_unique<llvm::Module>(module->name, *_ctx.llvm_context);

        // every module carries the host layout and triple from the moment it exists, so any
        // question about type sizes during codegen gets the real target's answer, the optimizer
        // has a layout to reason with, and the JIT and object paths cannot disagree
        cmp_unit->llvm_module->setDataLayout(_ctx.layout().module_layout());
#if LLVM_VERSION_MAJOR >= 21
        cmp_unit->llvm_module->setTargetTriple(llvm::Triple(_ctx.target_triple));
#else
        cmp_unit->llvm_module->setTargetTriple(_ctx.target_triple);
#endif

        // and its compile unit and debug module flags, for the same reason and at the same moment: all
        // three are things a module carries from the instant it exists rather than acquires later. a
        // no-op with `-g` off
        _ctx.debug_info->create_unit(*cmp_unit);

        _ctx.cmp_unit_map[module->name] = cmp_unit.get();
    }

    // ensure none of the modules are null
    for (auto &cmp_unit : _ctx.cmp_units) {
        if (cmp_unit->llvm_module == nullptr) {
            throw Compiler::InternalCompilerException(fmt::format(
                "Compiler failed to create a module for '{}', error: {}",
                cmp_unit->ast_module->name,
                _ctx.llvm_err_str()
            ));
        }
    }
}

ReturnAbi TypeLowering::return_abi_of(
    const AST::FunctionDeclNode *node,
    Compiler::LLVM::CmpUnit &cmp_unit
)
{
    if (node->extern_symbol.has_value()) {
        return ReturnAbi{};
    }

    if (node->get_return_type().is_void()) {
        return ReturnAbi{};
    }

    return return_abi_for(get_llvm_type(node->get_return_type(), cmp_unit));
}

void TypeLowering::store_aggregate_fieldwise(llvm::Value *value, llvm::Value *slot, llvm::Type *type)
{
    if (auto *structure = llvm::dyn_cast<llvm::StructType>(type)) {
        for (unsigned i = 0; i < structure->getNumElements(); i++) {
            store_aggregate_fieldwise(
                _ctx.builder->CreateExtractValue(value, i),
                _ctx.builder->CreateStructGEP(structure, slot, i),
                structure->getElementType(i)
            );
        }

        return;
    }

    if (auto *array = llvm::dyn_cast<llvm::ArrayType>(type)) {
        for (uint64_t i = 0; i < array->getNumElements(); i++) {
            store_aggregate_fieldwise(
                _ctx.builder->CreateExtractValue(value, static_cast<unsigned>(i)),
                _ctx.builder->CreateConstInBoundsGEP2_64(array, slot, 0, i),
                array->getElementType()
            );
        }

        return;
    }

    // a leaf. no `!tbaa`: this is the caller's return storage, which nothing else names yet
    _ctx.builder->CreateStore(value, slot);
}

void TypeLowering::emit_returned_value(const CodegenValue &value)
{
    if (_ctx.sret_pointer != nullptr) {
        if (value.is_aggregate()) {
            if (value.value != _ctx.sret_pointer) {
                const llvm::Align align = _ctx.layout().getABITypeAlign(_ctx.sret_type);
                _ctx.builder->CreateMemCpy(
                    _ctx.sret_pointer,
                    align,
                    value.value,
                    align,
                    _ctx.layout().getTypeAllocSize(_ctx.sret_type)
                );
            }

            _ctx.builder->CreateRetVoid();
            return;
        }

        // small SSA aggregate (string, result, Vec4): fieldwise. a whole-struct store reconstitutes
        // the insertvalue chain SROA came from, which is the phi LoopVectorize refuses
        store_aggregate_fieldwise(value.scalar(), _ctx.sret_pointer, _ctx.sret_type);
        _ctx.builder->CreateRetVoid();
        return;
    }

    _ctx.builder->CreateRet(value.scalar());
}

ArgumentAbi TypeLowering::argument_abi_of(
    const AST::ValueType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit,
    FunctionCallingShape shape
)
{
    if (shape == FunctionCallingShape::t_c) {
        return ArgumentAbi{};
    }

    return argument_abi_for(get_llvm_type(type, cmp_unit), _ctx.layout());
}

llvm::Type *TypeLowering::parameter_llvm_type(
    const AST::ValueType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit,
    FunctionCallingShape shape
)
{
    llvm::Type *natural = get_llvm_type(type, cmp_unit);
    return argument_llvm_type(argument_abi_of(type, cmp_unit, shape), natural);
}

llvm::Value *TypeLowering::outgoing_argument(
    const CodegenValue &value,
    const AST::ValueType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit,
    FunctionCallingShape shape
)
{
    llvm::Type *natural = get_llvm_type(type, cmp_unit);
    const ArgumentAbi abi = argument_abi_of(type, cmp_unit, shape);

    if (abi.is_direct()) {
        return _ctx.materialize(value, "agg.arg");
    }

    // one slot of the natural type: SROA splits an integer load of those bytes, and a
    // pad-plus-memcpy of the same 16 is what a hot string::view parameter injects into
    // every inlined caller
    const llvm::Align natural_align = _ctx.layout().getABITypeAlign(natural);
    llvm::Align slot_align = _ctx.layout().getABITypeAlign(abi.coerce_type);

    if (natural_align > slot_align) {
        slot_align = natural_align;
    }

    if (value.is_aggregate()) {
        return _ctx.builder->CreateAlignedLoad(
            abi.coerce_type,
            value.value,
            natural_align,
            "arg.coerce"
        );
    }

    llvm::AllocaInst *slot = _ctx.entry_alloca(natural, "arg.slot");
    slot->setAlignment(slot_align);
    store_aggregate_fieldwise(value.scalar(), slot, natural);
    return _ctx.builder->CreateAlignedLoad(abi.coerce_type, slot, slot_align, "arg.coerce");
}

llvm::AllocaInst *TypeLowering::incoming_argument(
    llvm::Argument &arg,
    const AST::ValueType &type,
    FunctionCallingShape shape
)
{
    llvm::Type *natural = get_llvm_type(type, *_ctx.current_cmp_unit);
    const ArgumentAbi abi = argument_abi_of(type, *_ctx.current_cmp_unit, shape);
    llvm::AllocaInst *slot = _ctx.entry_alloca(natural, arg.getName());

    if (abi.is_direct()) {
        _ctx.builder->CreateStore(&arg, slot);
        return slot;
    }

    llvm::Align align = _ctx.layout().getABITypeAlign(natural);
    const llvm::Align coerce_align = _ctx.layout().getABITypeAlign(abi.coerce_type);

    if (coerce_align > align) {
        align = coerce_align;
    }

    slot->setAlignment(align);
    _ctx.builder->CreateAlignedStore(&arg, slot, align);
    return slot;
}

llvm::Value *TypeLowering::adapt_argument(
    llvm::Argument &arg,
    const AST::ValueType &type,
    FunctionCallingShape from,
    FunctionCallingShape to
)
{
    const Compiler::LLVM::CmpUnit &cmp_unit = *_ctx.current_cmp_unit;
    const ArgumentAbi from_abi = argument_abi_of(type, cmp_unit, from);
    const ArgumentAbi to_abi = argument_abi_of(type, cmp_unit, to);

    if (from_abi.coerce_type == to_abi.coerce_type) {
        return &arg;
    }

    llvm::AllocaInst *slot = incoming_argument(arg, type, from);
    return outgoing_argument(
        CodegenValue::aggregate(slot, get_llvm_type(type, cmp_unit), Provenance::t_typed),
        type,
        cmp_unit,
        to
    );
}

void TypeLowering::apply_function_attributes(
    const AST::FunctionDeclNode *node,
    llvm::Function *func,
    Compiler::LLVM::CmpUnit &cmp_unit,
    const ReturnAbi &abi
)
{
    // a *hint*, which is exactly what `#[inline]` is: FunctionDeclNode::is_inline is documented as "not a
    // promise the optimizer has to keep", so `inlinehint` fits that wording where `alwaysinline` would
    // contradict it. the attribute is what makes the placement `#[inline]` already buys worth something -
    // the body was being copied into every referencing unit and then judged on cost alone
    // Echo functions of one program live in one image. without dso_local they are
    // interposable: Darwin/ELF emit stubs and LLVM will not inline, even after
    // `--optimize whole` merges units. extern and `#[export]` stay the ABI
    const AST::FunctionEmission kind = AST::function_emission_kind(node);

    // a framework's own function is defined in its image, and a PIE may not take the address of
    // another image's symbol as if it were local
    const bool in_image = kind == AST::FunctionEmission::t_module_local
        && node->declared_in.module != nullptr
        && node->declared_in.module->in_framework()
        && _ctx.options.codegen.provided_by_image(node->declared_in.module->name);

    if (kind != AST::FunctionEmission::t_extern_symbol
        && kind != AST::FunctionEmission::t_no_symbol
        && !node->export_name
        && !in_image) {
        func->setDSOLocal(true);
    }

    // newer than the oldest image this program runs on: absent there, so imported weakly. every call
    // sits behind `available()` (AST::check_framework_availability)
    if (in_image && func->isDeclaration()
        && AST::newer_than_minimum(AST::available_since_of(*node), *node->declared_in.module)) {
        func->setLinkage(llvm::GlobalValue::ExternalWeakLinkage);
    }

    if (node->is_inline) {
        func->addFnAttr(llvm::Attribute::InlineHint);
    }

    // a slow path that has to stay out of its caller: `noinline` rather than a hint, and `cold` so the
    // call site's block is laid out away from the loop
    if (node->is_cold) {
        func->addFnAttr(llvm::Attribute::Cold);
        func->addFnAttr(llvm::Attribute::NoInline);
    }

    // wasm-ld exports a function that carries this attribute *and* roots it against gc, so
    // no `--export` flags. a native library still plants DLLExport for the Windows .dll
    // export table; hide_non_exported_symbols keeps anything that carries that marker
    if (node->export_name) {
        if (_ctx.targeting_wasm()) {
            func->addFnAttr("wasm-export-name", *node->export_name);
        }

        if (_ctx.options.codegen.is_native_library()) {
            func->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
        }
    }

    // C is FunctionCallingShape::t_c: an `extern` or an `#[export]`. without
    // zeroext/signext a bool/int8/int16 leaves the upper bits of the register
    // undefined, and a C caller (dlsym, JS) reads them. the shape is the
    // decision; apply_c_integer_ext is a no-op for t_echo. a t_c declaration
    // has no receiver, so c_function_type().signature() is the written parameters
    apply_c_integer_ext(*func, node->c_function_type().signature(), calling_shape_of(*node));

    // **the `sret` attribute is what makes the hidden argument mean something to the optimizer**, and
    // Compiler::LLVM::indirect_return_attributes is the one place that spells it - every call site applies
    // the same builder, because a function and a call to it disagreeing about this is a miscompile rather
    // than a missed optimization
    //
    // written here rather than in get_function_type so the whole per-argument attribute story stays in one
    // function, and taken as a parameter rather than re-derived: the caller minting this Function asked
    // TypeLowering::return_abi_of for the signature it built, and one answer is what keeps the two from
    // being able to differ at all
    const size_t abi_offset = abi.is_indirect() ? 1 : 0;

    if (abi.is_indirect() && func->arg_size() > 0) {
        func->addParamAttrs(0, indirect_return_attributes(*_ctx.llvm_context, abi, _ctx.layout()));
    }

    for (size_t i = 0; i < node->args.size(); i++) {
        const AST::VarDeclNode *arg = node->args[i];

        // **every index below is shifted past the hidden `sret` argument**, which is why abi_offset is
        // computed once above rather than at each of the three uses: the declaration's parameter i is the
        // function's argument i + 1 whenever the answer comes back through storage
        const size_t at = i + abi_offset;

        if (arg == nullptr || !arg->has_type() || at >= func->arg_size()) {
            continue;
        }

        const AST::ValueType type = arg->type();

        // **`readonly` is the one aliasing-adjacent attribute this function may write today, and it is
        // written only for a parameter whose author *declared* `read`.**
        //
        // it says the function writes nothing through this argument or anything based on it, and that
        // is a claim AST::AccessPass now checks in both directions it can be broken: a write through
        // the parameter's own region, and a call handing that region somewhere that does not promise
        // the same. before those two checks existed the claim was simply false - `const` is a
        // per-level flag, so `$src->storage->data:$[0] = 999` through a `const array<T>&` writes the
        // caller's elements.
        //
        // an *inferred* read - a bare `const T&` - deliberately gets nothing. the checks are scoped to
        // the declared form precisely so that the promise is opt-in, so inferring the attribute here
        // would be asserting the half of the rule nobody opted into.
        //
        // **and no `noalias`, from here or from anywhere.** a call-site conflict check does not
        // license one: a callee can reach the same storage through a class handle it holds or a
        // pointer it stored, neither of which appears at the call.
        if (AST::declared_access_effect(*arg) == AST::AccessEffect::t_read && type.is_pointer()) {
            func->getArg(static_cast<unsigned>(at))->addAttr(llvm::Attribute::ReadOnly);
        }

        // **`t_pointer` only, and deliberately not a class handle.** a class also lowers to a bare `ptr`,
        // but it points at a payload inside a heap block whose header sits *before* it - so a size taken
        // from the payload type is not the size that is dereferenceable from that address. the borrow is
        // the case where the type system's answer and the address agree
        if (!type.is_pointer()) {
            continue;
        }

        // the whole of what distinguishes a borrow `T&` from a `ptr<T>` is this one bit, and it is the
        // reason for the attributes below. a `ptr<T>` may legitimately be null and gets nothing
        if (type.is_nullable()) {
            continue;
        }

        llvm::Argument *param = func->getArg(static_cast<unsigned>(at));

        // **the bargain, stated because it is a real one.** a borrow is non-nullable by the type system,
        // and the one path that can produce a null one is a `ptr<T>` narrowing whose check a release build
        // drops - so in a program that is already undefined, this lets the optimizer act on it. That is
        // the trade this language already took when it made the narrowing check a debug-only one
        param->addAttr(llvm::Attribute::NonNull);

        const AST::ValueType pointee = AST::value_type_of(type);

        // an alignment wants the pointee lowered, which this must not do: get_llvm_type answers a bare `ptr`
        // for every pointer level so that a pointer never drags its pointee's layout into a unit that has not
        // declared it. a primitive lowers to LLVM's own interned type and creates nothing, so it alone is asked
        //
        // **and no `dereferenceable`.** LLVM reads it as holding for the whole body, and lets a load it is not
        // going to need run early. a function may free what one borrow names through another argument and
        // never read the borrow again, and that load is then of a page the allocator gave back
        if (!pointee.is_primitive() || pointee.is_void()) {
            continue;
        }

        llvm::Type *lowered = get_llvm_type(pointee, cmp_unit);

        if (lowered == nullptr || !lowered->isSized()) {
            continue;
        }

        param->addAttrs(llvm::AttrBuilder(*_ctx.llvm_context)
            .addAlignmentAttr(_ctx.layout().getABITypeAlign(lowered)));
    }
}

TypeLowering::FunctionCallingShape TypeLowering::calling_shape_of(const AST::FunctionDeclNode &node)
{
    if (node.is_extern() || node.export_name.has_value()) {
        return FunctionCallingShape::t_c;
    }

    return FunctionCallingShape::t_echo;
}

llvm::Function *TypeLowering::ensure_function_adapt(
    AST::FunctionDeclNode *decl,
    FunctionCallingShape shape
)
{
    const bool c_abi = shape == FunctionCallingShape::t_c;
    const std::string name = std::string(c_abi ? "__eco_c_adapt." : "__eco_adapt.")
        + AST::mangle_function_name(decl);

    if (llvm::Function *existing = _ctx.current_module()->getFunction(name)) {
        return existing;
    }

    llvm::Function *target = _ctx.llvm_function(decl);

    if (target == nullptr) {
        throw _ctx.error(fmt::format(
            "function reference has no symbol to adapt {}",
            _ctx.function_context()
        ));
    }

    const AST::ValueType fn_type = c_abi
        ? decl->c_function_type()
        : decl->callable_type();
    const AST::CallableSignature &signature = fn_type.signature();

    llvm::FunctionType *adapt_ty = get_llvm_function_type(
        signature,
        *_ctx.current_cmp_unit,
        shape
    );

    const ReturnAbi abi = c_abi
        ? ReturnAbi{}
        : return_abi_of(decl, *_ctx.current_cmp_unit);

    llvm::Function *adapt = llvm::Function::Create(
        adapt_ty,
        c_abi ? llvm::GlobalValue::InternalLinkage : llvm::GlobalValue::LinkOnceODRLinkage,
        name,
        _ctx.current_module()
    );

    apply_c_integer_ext(*adapt, signature, shape);

    // **sret on the adapter itself.** the indirect call site already marks the call; without
    // the same attribute on this definition AArch64 still reads the hidden pointer as x0
    // (the environment, which is null)
    if (abi.is_indirect() && adapt->arg_size() > 0) {
        adapt->addParamAttrs(0, indirect_return_attributes(*_ctx.llvm_context, abi, _ctx.layout()));
    }

    llvm::IRBuilderBase::InsertPointGuard restore(*_ctx.builder);
    _ctx.builder->SetCurrentDebugLocation(llvm::DebugLoc());
    _ctx.builder->SetInsertPoint(llvm::BasicBlock::Create(*_ctx.llvm_context, "entry", adapt));

    std::vector<llvm::Value *> forwarded;
    unsigned i = 0;

    if (!c_abi) {
        if (abi.is_indirect()) {
            forwarded.push_back(adapt->getArg(i++));
        }

        // skip the environment the indirect call always passes
        if (i < adapt->arg_size()) {
            i++;
        }
    }

    const FunctionCallingShape target_shape = calling_shape_of(*decl);

    for (const auto &param : signature.parameter_types) {
        if (i >= adapt->arg_size()) {
            break;
        }

        forwarded.push_back(adapt_argument(*adapt->getArg(i++), param, shape, target_shape));
    }

    for (; i < adapt->arg_size(); i++) {
        forwarded.push_back(adapt->getArg(i));
    }

    llvm::CallInst *call = _ctx.builder->CreateCall(target, forwarded);
    if (c_abi) {
        call->setTailCall(true);
    }

    // **sret on the call**, same as emit_call: a missing attribute on AArch64 puts the
    // hidden pointer in the wrong register, and a callable that returns an aggregate
    // writes through null
    if (abi.is_indirect()) {
        call->setAttributes(call->getAttributes().addParamAttributes(
            *_ctx.llvm_context,
            0,
            indirect_return_attributes(*_ctx.llvm_context, abi, _ctx.layout())
        ));
    }

    if (adapt->getReturnType()->isVoidTy()) {
        _ctx.builder->CreateRetVoid();
    }
    else {
        _ctx.builder->CreateRet(call);
    }

    return adapt;
}

void TypeLowering::apply_c_integer_ext(
    llvm::Function &func,
    const AST::CallableSignature &signature,
    FunctionCallingShape shape
)
{
    if (shape == FunctionCallingShape::t_c) {
        attach_c_integer_ext(func, signature);
    }
}

void TypeLowering::apply_c_integer_ext(
    llvm::CallBase &call,
    const AST::CallableSignature &signature,
    FunctionCallingShape shape
)
{
    if (shape == FunctionCallingShape::t_c) {
        attach_c_integer_ext(call, signature);
    }
}

llvm::Function *TypeLowering::create_llvm_func_decl(const AST::FunctionDeclNode *node, Compiler::LLVM::CmpUnit &cmp_unit)
{
    auto func_name = AST::mangle_function_name(node);
    auto func_type = node->get_return_type();

    if (Compiler::PhaseTimings::instance().enabled()) {
        Compiler::PhaseTimings::instance().name_symbol(func_name, node->signature_description());
    }

    // **the C variadic tail is a parameter here and no parameter at all in LLVM.** a declaration
    // ending in `#[echoc::core: variadic_args]` lowers to a function type over the parameters *before* it,
    // marked variadic - which is what makes the call ABI-correct: a variadic parameter is passed by a
    // different convention from a named one on several targets, and `isVarArg` is how the backend is
    // told which arguments are which
    const bool is_c_variadic = AST::has_variadic_tail(*node, _ctx.core_types());
    const size_t fixed_count = is_c_variadic ? node->args.size() - 1 : node->args.size();

    // function arguments. aggregates take the argument ABI, not the natural struct type:
    // a first-class `{ i16, i8, i8 }` is the SelectionDAG copy-elision miscompile
    std::vector<llvm::Type *> arg_types;
    const FunctionCallingShape shape = calling_shape_of(*node);
    for (size_t i = 0; i < fixed_count; i++) {
        arg_types.push_back(parameter_llvm_type(node->args[i]->type_node()->type, cmp_unit, shape));
    }

    // **an aggregate too big for registers comes back through a hidden first argument.**
    // Compiler::LLVM::return_abi_for is the one owner of that decision and every other site asks it -
    // the prologue that names the arguments, the `return` that fills the slot, and each call site.
    //
    // the `extern` exemption is TypeLowering::return_abi_of's, which is where every site asks it
    llvm::Type *lowered_return = get_llvm_type(func_type, cmp_unit);

    const ReturnAbi abi = return_abi_of(node, cmp_unit);

    if (abi.is_indirect()) {
        lowered_return = llvm::Type::getVoidTy(*_ctx.llvm_context);
        arg_types.insert(arg_types.begin(), llvm::PointerType::getUnqual(*_ctx.llvm_context));
    }

    llvm::FunctionType *requested_type =
        llvm::FunctionType::get(lowered_return, arg_types, is_c_variadic);

    // handle intrinsic functions
    //
    // the whole signature goes to the resolver, not just the arguments: which positions of an
    // intrinsic are overloaded is the resolver's question to answer, and the return type is one of
    // the positions it reads. AST::resolve_intrinsic is the one owner of both halves
    if (node->intrinsic.has_value()) {
        std::string failure;
        llvm::Function *intrinsic_llvm_func = declare_intrinsic(cmp_unit.llvm_module.get(), node->intrinsic.value(), requested_type, failure);

        if (!intrinsic_llvm_func) {
            // func_name is the mangled symbol, which is not what a user wrote - say the declared
            // name instead
            throw _ctx.error(fmt::format(
                "Function '{}' declares #[echoc::intrinsic: \"{}\"], but {}",
                node->func_name(), node->intrinsic.value(), failure
            ));
        }

        cmp_unit.function_table.push_function(func_name, node, intrinsic_llvm_func);
        return intrinsic_llvm_func;
    }

    // an extern declaration binds to a symbol that may already exist in this module - declared by
    // another extern in a different file, or by the compiler itself. getOrInsertFunction is what
    // unifies them instead of colliding
    //
    // it hands back the *existing* global whenever the name is taken, though, and under opaque
    // pointers a signature mismatch is invisible in the IR - so two declarations of `malloc` with
    // different argument types would silently share one call sequence. compare the types and say
    // so instead
    if (node->extern_symbol.has_value()) {
        auto callee = cmp_unit.llvm_module->getOrInsertFunction(func_name, requested_type);
        auto *extern_llvm_func = llvm::dyn_cast<llvm::Function>(callee.getCallee());

        if (!extern_llvm_func) {
            throw _ctx.error(fmt::format(
                "Extern symbol '{}' is already declared in module '{}' as something other than a function.",
                func_name, cmp_unit.ast_module->name
            ));
        }

        if (extern_llvm_func->getFunctionType() != requested_type) {
            throw _ctx.error(fmt::format(
                "Extern symbol '{}' is already declared in module '{}' with a different signature. "
                "Every declaration of a C symbol must agree on its argument and return types.",
                func_name, cmp_unit.ast_module->name
            ));
        }

        if (_ctx.targeting_wasm()) {
            if (const std::optional<std::string> import_module = AST::wasm_import_module_of(*node)) {
                extern_llvm_func->addFnAttr("wasm-import-module", *import_module);
                extern_llvm_func->addFnAttr("wasm-import-name", *node->extern_symbol);
            }
        }

        cmp_unit.function_table.push_function(func_name, node, extern_llvm_func);
        return extern_llvm_func;
    }

    // two declarations mangling to one name means the mangler lost information, and the failure
    // is otherwise silent: push_function overwrites by name, gen_function_decl looks the function
    // up by name, and Function::Create quietly renames the loser to "<name>.1" - so two bodies
    // end up in one function. fail loudly instead.
    //
    // the same declaration asked for twice is one symbol, and that is not the defect above. a
    // generic class's box is lowered on first use, after function maps, so its conformance table
    // is written with vtables already filled. slot 0 of that vtable is the release thunk, and
    // building the thunk declares this class's `$deinit` - from inside build_class_box, which then
    // asks for the same `$deinit` again to fill the typeinfo slot. a second Function::Create keeps
    // the thunk pointed at a bodyless declaration and emits the body as "<name>.N", which is an
    // undefined symbol at the link and a jump to nowhere under the JIT
    if (auto existing_id = cmp_unit.function_table.get_function_id(func_name); existing_id != 0) {
        const auto *existing = cmp_unit.function_table.get_function(existing_id).ast_funcdecl;
        if (existing != node) {
            throw _ctx.error(fmt::format(
                "Symbol '{}' is already declared in module '{}' (by '{}', now again by '{}'). "
                "This is a name mangling defect, not a source error.",
                func_name,
                cmp_unit.ast_module->name,
                existing ? existing->namespaced_func_name() : "<unknown>",
                node->namespaced_func_name()
            ));
        }

        return cmp_unit.function_table.get_llvm_function(existing_id);
    }

    // **external here even for an ODR-shared definition**, and weakened later, in
    // StmtCodegen::gen_function_decl. LLVM's verifier rejects a bodyless linkonce_odr function, and this
    // is also the path a unit takes to *reference* one it does not define - so the linkage a symbol ends
    // up with is decided by whether a body was emitted into this unit, not by what it is
    llvm::Function *llvm_func = llvm::Function::Create(requested_type, llvm::Function::ExternalLinkage, func_name, cmp_unit.llvm_module.get());

    // the declaration is where the attributes go, not the definition: a unit that only *references* this
    // symbol has to make the same promises about it, or the caller side of a call cannot use them
    apply_function_attributes(node, llvm_func, cmp_unit, abi);

    // store in the function map
    cmp_unit.function_table.push_function(func_name, node, llvm_func);

    // and if nobody owns this definition, this unit now owes a body for it - see
    // CmpUnit::pending_definitions. Queued here rather than at the four call sites that reach this
    // function lazily, because this is the one place all of them pass through, so transitivity is free:
    // draining one body runs the same path again for whatever that body names
    if (AST::function_emission_kind(node) == AST::FunctionEmission::t_odr_shared
        && cmp_unit.definition_queued.insert(node).second) {
        cmp_unit.pending_definitions.push_back(node);
    }

    return llvm_func;
}

llvm::StructType *TypeLowering::create_llvm_struct_decl(const AST::TypeDeclNode *node, Compiler::LLVM::CmpUnit &cmp_unit)
{
    if (!node->name_token.has_value()) {
        assert(false);
        throw _ctx.error("Anonymous struct declarations are not yet supported.");
    }

    if (node->complex_type().is_opaque_kind()) {
        throw _ctx.error(fmt::format(
            "incomplete type '{}' reached struct lowering - this is a compiler defect",
            node->type_name()
        ));
    }

    // idempotent, because more than one thing lowers a declaration: build_struct_maps walks every
    // TypeDeclNode a unit holds up front, and the codegen visitor reaches the same node again when it
    // walks the file root
    if (auto existing = cmp_unit.structure_table->get_structure_id(node); existing != 0) {
        return cmp_unit.structure_table->get_structure(existing).llvm_struct;
    }

    const AST::ComplexType *complex = &node->complex_type();

    // the instance path may already have interned this ComplexType into this unit, without
    // mapping the TypeDeclNode. bind rather than create - a second llvm::StructType is
    // `%Viewport.63` against an optional that still holds `%Viewport.31`
    if (auto existing = cmp_unit.structure_table->get_structure_id(complex); existing != 0) {
        cmp_unit.structure_table->bind_declaration(node, existing);
        return cmp_unit.structure_table->get_structure(existing).llvm_struct;
    }

    auto type_name = node->type_name();

    // opaque first, then the body: a packed enum has to measure its payload field types before it
    // can name the storage array, and a self-referential struct has to find itself in the table
    // while those fields are being lowered. interned in the context so every unit shares one
    // llvm::StructType for this ComplexType
    llvm::StructType *llvm_struct_type = intern_struct_type(complex, type_name);
    auto struct_id = cmp_unit.structure_table->push_structure(node, llvm_struct_type);

    fill_interned_body(struct_id, node->complex_type(), cmp_unit);

    // a class needs the block around that payload before anything can allocate one. built eagerly
    // here, alongside the payload, so the unit that declares the class always has it
    if (node->is_class()) {
        build_class_box(struct_id, node->complex_type(), cmp_unit);
    }

    return llvm_struct_type;
}

llvm::StructType *TypeLowering::create_llvm_struct_for_instance(const AST::ComplexType *type, const Compiler::LLVM::CmpUnit &cmp_unit)
{
    if (auto existing = cmp_unit.structure_table->get_structure_id(type); existing != 0) {
        return cmp_unit.structure_table->get_structure(existing).llvm_struct;
    }

    std::string type_name = type->name.value_or("anon");

    // intern first and register it, so a self-referential instantiation (a property that
    // mentions the same instantiation) resolves to this in-progress type - and so a later
    // unit reuses the llvm::StructType the first unit filled
    llvm::StructType *llvm_struct_type = intern_struct_type(type, type_name);
    auto struct_id = cmp_unit.structure_table->push_structure(type, llvm_struct_type);

    fill_interned_body(struct_id, *type, cmp_unit);

    // the block, once the payload is complete - it is a member of the block, so it has to be
    if (type->is_class_kind()) {
        build_class_box(struct_id, *type, cmp_unit);
    }

    return llvm_struct_type;
}

void TypeLowering::fill_interned_body(
    structure_id_t struct_id,
    const AST::ComplexType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    fill_structure_body(
        struct_id,
        type,
        *cmp_unit.structure_table,
        *_ctx.llvm_context,
        _ctx.layout(),
        _ctx,
        [&](const AST::ValueType &field) {
            return get_llvm_type(field, cmp_unit);
        }
    );
}

void TypeLowering::build_class_box(
    structure_id_t struct_id,
    const AST::ComplexType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    auto row_of = [&]() -> Structure & {
        return cmp_unit.structure_table->get_structure(struct_id);
    };

    assert(row_of().llvm_struct != nullptr);

    if (row_of().llvm_box != nullptr) {
        return;
    }

    const std::string type_name = type.name.value_or("anon");

    llvm::Type *i64 = llvm::Type::getInt64Ty(*_ctx.llvm_context);
    llvm::Type *opaque_ptr = llvm::PointerType::get(*_ctx.llvm_context, 0);

    // the field order is the contract Codegen/ClassLayout.h states: the two counts, then the identity
    // pointer, then the payload. written by index rather than pushed, so the contract is the only place
    // the order is decided - and it must stay in step with class_header_llvm_type() below, which is how
    // an environment and an erased operand reach the same words with no layout to GEP through
    std::vector<llvm::Type *> box_members(4);
    box_members[ClassBox::strong_index] = i64;
    box_members[ClassBox::weak_index] = i64;
    box_members[ClassBox::typeinfo_index] = opaque_ptr;
    box_members[ClassBox::payload_index] = row_of().llvm_struct;

    row_of().llvm_box = llvm::StructType::create(*_ctx.llvm_context, box_members, type_name + ".box");

    // the descriptor whose *address* is the class's identity. linkonce_odr so every unit may define it
    // and the linker keeps one - which is what makes the address comparable across modules without a
    // numbering scheme anybody has to keep stable
    //
    // named from the **mangled token**, never the written or displayed name, for exactly the reason
    // the release thunk beside it is: linkonce_odr folds by symbol name, so `a::Foo` and `b::Foo`
    // sharing one spelling here made them one identity, and instanceof then answered true across two
    // unrelated classes. ComplexType::mangled_token() is the existing answer to "which type is this",
    // including the namespace path, a nested owner and an instantiation's arguments
    //
    // re-fetched after the initializer: filling vtables calls create_llvm_func_decl, which can intern
    // a method's return type into this unit and grow the table. a Structure& held across that write
    // was the null typeinfo CreateAlignedStore faulted on
    const std::string typeinfo_symbol = type.mangled_token() + ".typeinfo";

    // **the image's, when the class is**: its conformances and its deinit are the ones the loaded
    // version has, which this program cannot know
    if (Compiler::LLVM::class_is_the_images(_ctx, type)) {
        llvm::GlobalVariable *declared = cmp_unit.llvm_module->getGlobalVariable(typeinfo_symbol, true);

        // a class a later image added is absent from an older one, as its functions are
        const AST::ComplexType &declared_type = *type.template_or_self();
        const bool newer = AST::newer_than_minimum(declared_type.available_since, *declared_type.declared_in.module);

        if (declared == nullptr) {
            declared = new llvm::GlobalVariable(
                *cmp_unit.llvm_module,
                typeinfo_llvm_type(),
                /*isConstant=*/true,
                newer ? llvm::GlobalValue::ExternalWeakLinkage : llvm::GlobalValue::ExternalLinkage,
                nullptr,
                typeinfo_symbol
            );
        }

        row_of().typeinfo = declared;
        return;
    }

    llvm::GlobalVariable *typeinfo = get_or_create_odr_constant(
        typeinfo_symbol,
        [&] {
            // `{ i64 count, ptr conformances }` - see Codegen/ClassLayout.h. it used to be a bare `i8 0`,
            // and the *address* is still all that identity needs; the body is what answers the second
            // question a class can be asked, which interfaces it conforms to
            llvm::Constant *conformances = build_conformance_table(type, cmp_unit);
            auto *info_type = typeinfo_llvm_type();

            std::vector<llvm::Constant *> info_values(4);
            info_values[ClassTypeInfo::conformance_count_index] =
                llvm::ConstantInt::get(i64, type.conformances().size());
            info_values[ClassTypeInfo::conformances_index] = conformances != nullptr
                ? conformances
                : llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(opaque_ptr));
            info_values[ClassTypeInfo::flags_index] = llvm::ConstantInt::get(
                i64,
                AST::counts_are_atomic(type) ? ClassTypeInfo::atomic_flag : 0
            );

            // `__eco_release_env` loads this and calls it when the count hits zero. a class's
            // own thunk still calls ComplexType::deinit directly - this slot is for the
            // environment, whose type is gone at the release site
            llvm::Constant *deinit = llvm::ConstantPointerNull::get(
                llvm::cast<llvm::PointerType>(opaque_ptr)
            );

            if (AST::FunctionDeclNode *fn = type.deinit()) {
                // create_llvm_func_decl is the one owner of this symbol. getOrInsertFunction
                // under the mangled name would claim it first and the real body would be
                // emitted as `.1`, leaving this slot pointing at an empty declaration
                deinit = create_llvm_func_decl(fn, const_cast<CmpUnit &>(cmp_unit));
            }

            info_values[ClassTypeInfo::deinit_index] = deinit;

            return llvm::ConstantStruct::get(info_type, info_values);
        },
        cmp_unit
    );

    Compiler::LLVM::mark_process_identity(*typeinfo);
    row_of().typeinfo = typeinfo;
}

llvm::GlobalVariable *TypeLowering::get_or_create_interface_identity(
    const AST::ComplexType &interface,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    // one byte, and only its address is ever read - the same shape a class's typeinfo had before it
    // grew a body, and for the same reason: an interface has nothing to say about itself at runtime
    // beyond being itself
    llvm::GlobalVariable *identity = get_or_create_odr_constant(
        interface.mangled_token() + ".itype",
        [&] { return llvm::ConstantInt::get(llvm::Type::getInt8Ty(*_ctx.llvm_context), 0); },
        cmp_unit
    );

    Compiler::LLVM::mark_process_identity(*identity);
    return identity;
}

llvm::GlobalVariable *TypeLowering::get_or_create_type_identity(
    const AST::ValueType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    // identity of the value type after stripping `const` and the nullability *flag*. neither is a
    // different type at runtime: `type_id<const Foo>()` is `type_id<Foo>()`, and a class's
    // `Handle?` shares the class typeinfo with `Handle`. a pointer *level* is a different type
    // (`int32&` is not `int32`). a tagged `T?` is a different interned layout and is left alone -
    // unwrapping it here would make `type_id<int32?>()` collide with `type_id<int32>()`
    AST::ValueType subject = AST::ValueType::make_mutable(type);

    if (subject.is_nullable() && !subject.is_wrapped_optional()) {
        subject = AST::ValueType::make_non_nullable(subject);
    }

    if (subject.is_class() && subject.get_complex_type() != nullptr) {
        return get_or_create_class_layout(subject.get_complex_type(), cmp_unit).typeinfo;
    }

    if (subject.is_interface() && subject.get_complex_type() != nullptr) {
        return get_or_create_interface_identity(*subject.get_complex_type(), cmp_unit);
    }

    llvm::GlobalVariable *identity = get_or_create_odr_constant(
        subject.get_mangled_name() + ".typeid",
        [&] { return llvm::ConstantInt::get(llvm::Type::getInt8Ty(*_ctx.llvm_context), 0); },
        cmp_unit
    );

    Compiler::LLVM::mark_process_identity(*identity);
    return identity;
}

void TypeLowering::gen_type_id(AST::FunctionCallExprNode &node)
{
    const AST::FunctionDeclNode *decl = node.decl;

    if (decl->instantiation_args.size() != 1) {
        throw _ctx.error(fmt::format(
            "Builtin 'type_id' expects exactly one type argument, got {} {}",
            decl->instantiation_args.size(), _ctx.function_context()
        ));
    }

    llvm::GlobalVariable *identity = get_or_create_type_identity(
        decl->instantiation_args[0],
        *_ctx.current_cmp_unit
    );

    llvm::Type *agg_type = get_llvm_type(decl->get_return_type(), *_ctx.current_cmp_unit);

    const AST::ComplexType::Property *desc = _ctx.core_types().property(
        AST::CoreTypeKind::t_type_id,
        "desc"
    );

    if (desc == nullptr) {
        throw _ctx.error(fmt::format(
            "'{}' has no property '$desc' {}",
            _ctx.core_types().spelling(AST::CoreTypeKind::t_type_id),
            _ctx.function_context()
        ));
    }

    llvm::Value *agg = llvm::UndefValue::get(agg_type);
    agg = _ctx.builder->CreateInsertValue(
        agg,
        identity,
        { static_cast<unsigned>(desc->index) },
        "type_id"
    );
    _ctx.push_scalar(agg);
}

llvm::Constant *TypeLowering::conformance_table_constant(
    const AST::ComplexType &type,
    CmpUnit &cmp_unit,
    bool with_vtables
)
{
    const auto &conformances = type.conformances();
    assert(!conformances.empty() && "conformance_table_constant on a class that conforms to nothing");

    llvm::Type *opaque_ptr = llvm::PointerType::get(*_ctx.llvm_context, 0);
    auto *entry_type = conformance_entry_llvm_type();
    const AST::ValueType class_type =
        AST::ValueType::make_class(const_cast<AST::ComplexType *>(&type));

    std::vector<llvm::Constant *> entries;
    entries.reserve(conformances.size());

    for (const AST::ValueType &conformance : conformances) {
        // only valid interface types are ever published on a ComplexType - parse_typedecl refuses
        // anything else at the declaration - so this asserts rather than filters. filtering made the
        // table shorter than the count the descriptor beside it carries, which are two numbers derived
        // from one list in two places: a scan bounded by the longer one reads past the array
        assert(conformance.is_interface() && "a non-interface reached ComplexType::conformances()");

        llvm::Constant *identity =
            get_or_create_interface_identity(*conformance.get_complex_type(), cmp_unit);
        llvm::Constant *vtable = llvm::ConstantPointerNull::get(
            llvm::cast<llvm::PointerType>(opaque_ptr)
        );

        if (with_vtables) {
            if (llvm::Constant *filled = get_or_create_vtable(class_type, conformance, cmp_unit)) {
                vtable = filled;
            }
        }

        entries.push_back(llvm::ConstantStruct::get(entry_type, { identity, vtable }));
    }

    auto *table_type = llvm::ArrayType::get(entry_type, entries.size());
    return llvm::ConstantArray::get(table_type, entries);
}

llvm::Constant *TypeLowering::build_conformance_table(
    const AST::ComplexType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    if (type.conformances().empty()) {
        return nullptr;
    }

    CmpUnit &unit = const_cast<CmpUnit &>(cmp_unit);
    llvm::Constant *table = get_or_create_odr_constant(
        type.mangled_token() + ".conformances",
        [&] { return conformance_table_constant(type, unit, _function_maps_ready); },
        cmp_unit
    );

    // struct maps run before function maps, so the rows start `{ identity, null }`. remember
    // the unit that emitted this copy - fill has to rewrite every ODR definition, not the
    // first one it finds. a box lowered after fill already has `_function_maps_ready` and
    // is written complete here
    if (!_function_maps_ready) {
        _pending_conformance_fills.push_back({ &type, &unit });
    }

    return table;
}

void TypeLowering::fill_unit_conformance_table(const AST::ComplexType &type, CmpUnit &cmp_unit)
{
    if (type.conformances().empty()) {
        return;
    }

    llvm::GlobalVariable *slot = cmp_unit.llvm_module->getGlobalVariable(
        type.mangled_token() + ".conformances",
        true
    );

    if (slot == nullptr) {
        return;
    }

    slot->setInitializer(conformance_table_constant(type, cmp_unit, true));
}

void TypeLowering::forget_interned_structs()
{
    _context_structs.clear();
    _pending_conformance_fills.clear();
    _function_maps_ready = false;
}

void TypeLowering::fill_conformance_vtables()
{
    _function_maps_ready = true;
    CmpUnit *previous = _ctx.current_cmp_unit;

    for (const PendingConformanceFill &pending : _pending_conformance_fills) {
        if (pending.type == nullptr || pending.unit == nullptr) {
            continue;
        }

        _ctx.current_cmp_unit = pending.unit;
        fill_unit_conformance_table(*pending.type, *pending.unit);
    }

    _pending_conformance_fills.clear();
    _ctx.current_cmp_unit = previous;
}

llvm::StructType *TypeLowering::intern_struct_type(const AST::ComplexType *type, const std::string &name)
{
    if (auto it = _context_structs.find(type); it != _context_structs.end()) {
        return it->second;
    }

    llvm::StructType *minted = llvm::StructType::create(*_ctx.llvm_context, name);
    _context_structs[type] = minted;
    return minted;
}

llvm::GlobalVariable *TypeLowering::get_or_create_odr_constant(
    const std::string &name,
    const std::function<llvm::Constant *()> &build,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    if (auto *existing = cmp_unit.llvm_module->getGlobalVariable(name, true)) {
        return existing;
    }

    llvm::Constant *initializer = build();

    if (initializer == nullptr) {
        return nullptr;
    }

    return new llvm::GlobalVariable(
        *cmp_unit.llvm_module,
        initializer->getType(),
        /*isConstant=*/true,
        llvm::GlobalValue::LinkOnceODRLinkage,
        initializer,
        name
    );
}

Compiler::LLVM::ClassLayout TypeLowering::get_or_create_class_layout(
    const AST::ComplexType *type,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    if (type == nullptr) {
        throw _ctx.error(fmt::format("Cannot resolve the layout of an anonymous class {}", _ctx.function_context()));
    }

    auto struct_id = cmp_unit.structure_table->get_structure_id(type);

    // the same lazy path get_llvm_type takes for a struct: a generic instantiation has no
    // TypeDeclNode, and a class declared in another module was never registered here
    if (struct_id == 0) {
        create_llvm_struct_for_instance(type, cmp_unit);
        struct_id = cmp_unit.structure_table->get_structure_id(type);
    }

    if (struct_id == 0) {
        throw _ctx.error(fmt::format(
            "Class '{}' is not declared in compilation unit '{}' ({})",
            type->name.value_or("<anonymous>"),
            cmp_unit.ast_module ? cmp_unit.ast_module->name : "<unknown>",
            _ctx.function_context()
        ));
    }

    // a struct registered before the declaration was known to be a class cannot happen - the kind is
    // settled in the type-name pass - but the box may still be missing if the payload was lowered
    // through the struct path, so build it rather than assuming. re-fetched after: build_class_box
    // can intern a vtable method's return type into this unit
    //
    // llvm_box set and typeinfo still null is the in-progress state: the release thunk asks for
    // this layout from inside typeinfo construction, and only needs the box type
    if (cmp_unit.structure_table->get_structure(struct_id).llvm_box == nullptr) {
        build_class_box(struct_id, *type, cmp_unit);
    }

    Structure &structure = cmp_unit.structure_table->get_structure(struct_id);
    return ClassLayout{ structure.llvm_struct, structure.llvm_box, structure.typeinfo };
}

// two loops with two different scopes, and the difference is the whole design. the first is
// *declaration* scoped: a unit emits a body for every function its own module declares, and
// StmtCodegen::gen_function_decl looks that body's function up by mangled name in the current unit,
// so the symbol has to exist there before any body is emitted. the second is *reference* scoped: a
// call to a function another module defines needs a `declare` in this unit and nothing more, so only
// callees a unit actually names are copied in
void TypeLowering::build_function_maps()
{
    for (auto &cmp_unit : _ctx.cmp_units) {
        // first build all functions actually declared in the module
        for (auto fncdecl : cmp_unit->ast_module->nodes.of_type<AST::FunctionDeclNode>()) {
            // exactly the declarations this unit will emit a body for: the symbol has to exist before
            // gen_function_decl looks one up by mangled name. Everything left out is left out because
            // there is no body of ours to define - a builtin, an interface requirement or a template has
            // no symbol at all, and an extern or an intrinsic has one somebody else supplies. Each of
            // those is still declared by the reference-scoped loop below wherever it is actually named,
            // which is what keeps a program that touches no math from paying for every row of
            // stdlib/std/math/intrinsics.eco: resolving one is a signature match against LLVM's whole
            // intrinsic table
            const AST::FunctionEmission kind = AST::function_emission_kind(fncdecl);

            if (!AST::emission_has_body(kind)) {
                continue;
            }

            // an ODR-shared definition is deliberately *not* claimed here. It has no owning module, so
            // "the unit whose arena holds the declaration node" is the wrong home: an instantiation is
            // cloned into the *template's* module, which for `mem::alloc<Padded>` means the stdlib unit
            // would define a body over a struct only the application declares. It is emitted into every
            // unit that references it instead, by the drain
            if (kind == AST::FunctionEmission::t_odr_shared) {
                continue;
            }

            create_llvm_func_decl(fncdecl, *cmp_unit);
        }
    }

    // then go through all function calls inside each module
    // to decide which declarations to link in
    for (auto &cmp_unit : _ctx.cmp_units) {
        _ctx.current_cmp_unit = cmp_unit.get();

        for (auto fnccall : cmp_unit->ast_module->nodes.of_type<AST::FunctionCallExprNode>()) {
            // if there is no matching llvm function for the call inside of the module
            // we copy the declaration from another module
            auto decl = fnccall->decl;

            // a call this unit names needs this unit to name the symbol, and nothing more. The one shape
            // that gets no declaration is the one that has no symbol: a builtin call folds to a constant,
            // an interface requirement dispatches through the receiver's vtable, and a template has no
            // concrete signature - none of the three is a name the linker will ever be asked for
            if (!AST::emission_needs_declaration(AST::function_emission_kind(decl))) {
                continue;
            }

            if (!cmp_unit->function_table.get_function_id(decl)) {
                create_llvm_func_decl(decl, *cmp_unit);
            }
        }
    }
}

// each unit registers the declarations *its own* module holds, because those are the layouts it
// emits bodies against - nothing is copied between units here. the two shapes this leaves out both
// arrive on demand instead, in get_llvm_type: a generic instantiation, which has no TypeDeclNode at
// all, and a struct another module declared but this unit's instantiation of a template mentions.
// see the comment on that path for why keying the lazy registration on the ComplexType is what makes
// the two routes agree
void TypeLowering::build_struct_maps()
{
    for (auto &cmp_unit : _ctx.cmp_units) {
        for (auto &struct_decl : cmp_unit->ast_module->nodes.of_type<AST::TypeDeclNode>()) {
            // a generic struct template has type-parameter-typed properties and no concrete
            // layout; only its instantiations (Box<int>) are lowered, lazily in get_llvm_type.
            // an incomplete type has no layout at all
            if (struct_decl->is_generic() || struct_decl->complex_type().is_opaque_kind()) {
                continue;
            }
            create_llvm_struct_decl(struct_decl, *cmp_unit);
        }
    }
}

llvm::StructType *TypeLowering::callable_llvm_type()
{
    auto *ptr_type = llvm::PointerType::get(*_ctx.llvm_context, 0);

    // named rather than literal so the IR reads, and looked up before creating so every unit and every
    // signature share one type - `getTypeByName` is what makes the second ask return the first answer
    if (auto *existing = llvm::StructType::getTypeByName(*_ctx.llvm_context, "eco.callable")) {
        return existing;
    }

    return llvm::StructType::create(*_ctx.llvm_context, { ptr_type, ptr_type }, "eco.callable");
}

llvm::StructType *TypeLowering::iface_llvm_type()
{
    auto *ptr_type = llvm::PointerType::get(*_ctx.llvm_context, 0);

    // named and looked up before creating, exactly as eco.callable is: one type shared by every unit and
    // every interface, so two spellings of one erased value are one llvm::Type
    if (auto *existing = llvm::StructType::getTypeByName(*_ctx.llvm_context, "eco.iface")) {
        return existing;
    }

    return llvm::StructType::create(*_ctx.llvm_context, { ptr_type, ptr_type }, "eco.iface");
}

llvm::Value *TypeLowering::has_value_ssa(llvm::Value *value, const AST::ValueType &type)
{
    // the tag, for a `T?` whose `T` had no null value to donate. `is_wrapped_optional()` is the one
    // spelling of that question - see ValueType::has_null_representation
    if (type.is_wrapped_optional()) {
        return _ctx.builder->CreateExtractValue(value, { AST::k_optional_has_index }, "opt.has");
    }

    // and otherwise the value *is* an address, so being present is being non-null. that covers a
    // `ptr<T>`, a class handle and a weak handle with one instruction and no unwrapping at all - which is
    // what makes `Foo?` cost exactly what `Foo` costs
    return _ctx.builder->CreateIsNotNull(value, "has_value");
}

llvm::Value *TypeLowering::gen_has_value(const CodegenValue &value, const AST::ValueType &type)
{
    if (!value.is_aggregate()) {
        return has_value_ssa(value.scalar(), type);
    }

    if (type.is_wrapped_optional()) {
        llvm::Value *has_ptr = _ctx.builder->CreateStructGEP(
            value.aggregate_type,
            value.value,
            AST::k_optional_has_index,
            "opt.has.ptr"
        );
        return _ctx.builder->CreateLoad(
            llvm::Type::getInt1Ty(*_ctx.llvm_context),
            has_ptr,
            "opt.has"
        );
    }

    return _ctx.builder->CreateIsNotNull(value.value, "has_value");
}

llvm::Value *TypeLowering::unwrapped_ssa(llvm::Value *value, const AST::ValueType &type)
{
    if (type.is_wrapped_optional()) {
        return _ctx.builder->CreateExtractValue(value, { AST::k_optional_value_index }, "opt.val");
    }

    // an address-like nullable is its own payload: `Foo?` and `Foo` are the same machine value, and the
    // difference between them was only ever what the type system would let you do with it
    return value;
}

LValue TypeLowering::unwrapped_place(const LValue &optional, const AST::ValueType &optional_ty)
{
    if (!optional_ty.is_wrapped_optional()) {
        return LValue{
            optional.address,
            AST::unwrapped_type_of(optional_ty),
            optional.provenance
        };
    }

    llvm::Type *opt_llvm = get_llvm_type(optional_ty, *_ctx.current_cmp_unit);
    llvm::Value *payload_addr = _ctx.builder->CreateStructGEP(
        opt_llvm,
        optional.address,
        AST::k_optional_value_index,
        "opt.val.ptr"
    );
    return LValue{
        payload_addr,
        AST::unwrapped_type_of(optional_ty),
        optional.provenance
    };
}

CodegenValue TypeLowering::gen_unwrapped(const CodegenValue &value, const AST::ValueType &type)
{
    if (!type.is_wrapped_optional()) {
        return value;
    }

    if (!value.is_aggregate()) {
        return CodegenValue::scalar(unwrapped_ssa(value.scalar(), type));
    }

    const LValue payload = unwrapped_place(
        LValue{ value.value, type, value.provenance },
        type
    );
    llvm::Type *payload_type = llvm::cast<llvm::StructType>(value.aggregate_type)
        ->getElementType(AST::k_optional_value_index);

    if (aggregate_lives_in_memory(payload_type, _ctx.layout())) {
        return CodegenValue::aggregate(payload.address, payload_type, payload.provenance);
    }

    return CodegenValue::scalar(
        _ctx.builder->CreateLoad(payload_type, payload.address, "opt.val")
    );
}

CodegenValue TypeLowering::gen_absent(
    const AST::ValueType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    llvm::Type *ty = get_llvm_type(type, cmp_unit);

    if (!aggregate_lives_in_memory(ty, _ctx.layout())) {
        return CodegenValue::scalar(llvm::Constant::getNullValue(ty));
    }

    llvm::Value *slot = _ctx.entry_alloca(ty, "absent");
    _ctx.lvalues->gen_zero(LValue{ slot, type });
    return CodegenValue::aggregate(slot, ty, Provenance::t_typed);
}

llvm::StructType *TypeLowering::optional_llvm_type(
    const AST::ValueType &type,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    assert(type.is_wrapped_optional() && "optional_llvm_type over a type whose null value is its own");

    // **the unit's structure table is the cache, exactly as it is for every other struct.** the pair is an
    // ordinary layout now - AST::ComplexType::is_optional - so a member access reaches `__value` through
    // gen_member_lvalue, which resolves a GEP index out of that table. a *second* cache beside it was
    // worse than none: it is one per compiler while the table is one per unit, so the second unit to
    // mention a `string?` took the early return and never registered the layout, which is the
    // "is not declared in this compilation unit" throw from a synthesized teardown
    const AST::ComplexType *layout = type.get_complex_type();

    if (auto id = cmp_unit.structure_table->get_structure_id(layout); id != 0) {
        return cmp_unit.structure_table->get_structure(id).llvm_struct;
    }

    // the mangled name of the *payload*, so `int32?` and `float64?` are two shapes and two names.
    // interned by ComplexType identity, not by that name: looking the name up in the context shared
    // the wrapper while each unit still had its own payload, which is insertvalue of `%string.1`
    // into a pair whose field is the first unit's `%string`. intern_struct_type shares both.
    //
    // `eco.callable`, `eco.iface` and `eco.classheader` keep their by-name lookup, and the difference is
    // the whole rule: their members are context-primitives, so they have no payload to split
    const AST::ValueType payload = type.optional_payload();
    const std::string name = "eco.optional." + payload.get_mangled_name();

    // opaque first and registered before the payload is lowered, exactly as create_llvm_struct_for_instance
    // does and for its reason: a payload that mentions this same optional resolves to the in-progress type
    llvm::StructType *minted = intern_struct_type(layout, name);
    const structure_id_t struct_id = cmp_unit.structure_table->push_structure(layout, minted);

    // property order is slot order, so the pair is filled like every struct. a body of its own here was not
    // counted, and an indirect cell holding this pair was measured while it had none
    fill_interned_body(struct_id, *layout, cmp_unit);

    return minted;
}

llvm::StructType *TypeLowering::class_header_llvm_type()
{
    llvm::Type *i64 = llvm::Type::getInt64Ty(*_ctx.llvm_context);
    llvm::Type *ptr_type = llvm::PointerType::get(*_ctx.llvm_context, 0);

    if (auto *existing = llvm::StructType::getTypeByName(*_ctx.llvm_context, "eco.classheader")) {
        return existing;
    }

    // the box's header with the payload cut off, by slot index for build_class_box's reason - these two
    // are the shape's only two writers and a GEP through this one has to land on the same word
    std::vector<llvm::Type *> members(ClassBox::payload_index);
    members[ClassBox::strong_index] = i64;
    members[ClassBox::weak_index] = i64;
    members[ClassBox::typeinfo_index] = ptr_type;

    return llvm::StructType::create(*_ctx.llvm_context, members, "eco.classheader");
}

llvm::StructType *TypeLowering::typeinfo_llvm_type()
{
    std::vector<llvm::Type *> members(4);
    members[ClassTypeInfo::conformance_count_index] = llvm::Type::getInt64Ty(*_ctx.llvm_context);
    members[ClassTypeInfo::conformances_index] = llvm::PointerType::get(*_ctx.llvm_context, 0);
    members[ClassTypeInfo::flags_index] = llvm::Type::getInt64Ty(*_ctx.llvm_context);
    members[ClassTypeInfo::deinit_index] = llvm::PointerType::get(*_ctx.llvm_context, 0);

    // by slot index rather than in written order, so the names in Codegen/ClassLayout.h are what decides
    // the layout - the one place the descriptor's shape is spelled, for the writer and the scan both
    return llvm::StructType::get(*_ctx.llvm_context, members);
}

llvm::StructType *TypeLowering::conformance_entry_llvm_type()
{
    llvm::Type *opaque_ptr = llvm::PointerType::get(*_ctx.llvm_context, 0);
    std::vector<llvm::Type *> members(2);
    members[ClassConformance::identity_index] = opaque_ptr;
    members[ClassConformance::vtable_index] = opaque_ptr;

    return llvm::StructType::get(*_ctx.llvm_context, members);
}

llvm::Constant *TypeLowering::get_or_create_vtable(
    const AST::ValueType &class_type,
    const AST::ValueType &interface,
    const Compiler::LLVM::CmpUnit &cmp_unit
)
{
    if (!class_type.has_complex_type() || !interface.is_interface()) {
        return nullptr;
    }

    const AST::ComplexType *implementor = class_type.get_complex_type();
    const AST::ComplexType *iface = interface.get_complex_type();

    // both mangled tokens, so `a::Circle` conforming to `b::Drawable` cannot share a table with any other
    // pairing - the same identity rule the typeinfo global follows
    //
    // the walk below only runs on a miss, which is what the callback shape buys: a widening asks for its
    // table every time it is lowered, and resolving which declaration answers each requirement is the
    // expensive half
    return get_or_create_odr_constant(
        implementor->mangled_token() + "." + iface->mangled_token() + ".vtable",
        [&]() -> llvm::Constant * {
            // which declaration answers each requirement, in slot order. asked of the one walk that
            // decides it, so the table and every dispatch site agree about which entry a method is
            const std::vector<AST::FunctionDeclNode *> implementations =
                AST::interface_implementations(implementor, interface, _ctx.type_registry());

            if (implementations.empty()) {
                return nullptr;
            }

            llvm::Type *opaque_ptr = llvm::PointerType::get(*_ctx.llvm_context, 0);

            std::vector<llvm::Constant *> slots;
            slots.reserve(implementations.size() + IfaceValue::first_method_slot);

            // slot 0 is the implementor's release thunk - see Codegen/IfaceValue.h. an erased value owns
            // a reference and its release site knows only the interface, so this is the one way to reach
            // the concrete teardown. filled here, at the widening, which is late enough that the layout
            // the thunk is built from exists - the typeinfo descriptor is built during type lowering and
            // could not have held it
            slots.push_back(_ctx.classes->get_or_create_release_thunk(class_type));

            // the table is written into, which every lowering path here already does through a const
            // CmpUnit - the constness is about the *unit* not being replaced, not its tables being frozen
            auto &unit = const_cast<Compiler::LLVM::CmpUnit &>(cmp_unit);

            for (AST::FunctionDeclNode *impl : implementations) {
                // an operator requirement has no slot - such an interface is refused as a storable type
                // before anything asks for its table, so reaching here means that refusal is missing
                if (impl == nullptr) {
                    return nullptr;
                }

                auto function_id = unit.function_table.get_function_id(impl);

                // the implementation may not have been declared into *this* unit yet: the class can be
                // declared in another module, exactly as a class layout can. declaring it is the same
                // idempotent call build_function_maps makes
                if (function_id == 0) {
                    create_llvm_func_decl(impl, unit);
                    function_id = unit.function_table.get_function_id(impl);
                }

                if (function_id == 0) {
                    return nullptr;
                }

                slots.push_back(unit.function_table.get_llvm_function(function_id));
            }

            auto *table_type = llvm::ArrayType::get(opaque_ptr, slots.size());
            return llvm::ConstantArray::get(table_type, slots);
        },
        cmp_unit
    );
}

llvm::FunctionType *TypeLowering::get_llvm_function_type(
    const AST::CallableSignature &signature,
    const Compiler::LLVM::CmpUnit &cmp_unit,
    FunctionCallingShape shape
)
{
    std::vector<llvm::Type *> param_types;
    param_types.reserve(signature.parameter_types.size() + 1);

    // the environment first, under Echo's shape - see the header. a non-capturing target ignores it.
    // a C function pointer has no environment, and saying so at the call site is the whole of
    // FunctionCallingShape
    if (shape == FunctionCallingShape::t_echo) {
        param_types.push_back(llvm::PointerType::get(*_ctx.llvm_context, 0));
    }

    for (const auto &param : signature.parameter_types) {
        param_types.push_back(parameter_llvm_type(param, cmp_unit, shape));
    }

    // **the same return ABI a declaration gets, or the two shapes of one call disagree.** this builds the
    // type a *callable value* and an *interface requirement* are called through, and the body on the other
    // end of both is emitted by StmtCodegen::gen_function_decl from a declaration - so if only one of the
    // two asks Compiler::LLVM::return_abi_for, a closure returning a big struct is called with the
    // arguments one slot out of place and reads its receiver as its answer
    llvm::Type *lowered_return = get_llvm_type(signature.return_type, cmp_unit);

    // **t_c is always-direct.** Echo's sret convention is not C's, and claiming it for a C
    // function pointer is a silent ABI miss the moment a struct slips through
    // c_function_signature_refusal. return_abi_of is the declaration half of the same
    // exemption; this is the callable / indirect-call half. LLVM void is not an aggregate,
    // so a `: void` Echo function also answers direct with no extra is_void arm
    const ReturnAbi abi = shape == FunctionCallingShape::t_c
        ? ReturnAbi{}
        : return_abi_for(lowered_return);

    if (abi.is_indirect()) {
        lowered_return = llvm::Type::getVoidTy(*_ctx.llvm_context);
        param_types.insert(param_types.begin(), llvm::PointerType::getUnqual(*_ctx.llvm_context));
    }

    return llvm::FunctionType::get(lowered_return, param_types, false);
}

llvm::Type *TypeLowering::get_llvm_type(const AST::ValueType &type, const Compiler::LLVM::CmpUnit &cmp_unit)
{
    // **`T?` first**, so the interned `{ i1, T }` keeps its `eco.optional.` name. llvm_type_of
    // would intern the same ComplexType through create_llvm_struct_for_instance and lose that
    if (type.is_wrapped_optional()) {
        return optional_llvm_type(type, cmp_unit);
    }

    auto intern = [&](const AST::ComplexType *complex) -> llvm::Type * {
        if (complex == nullptr) {
            return nullptr;
        }

        auto struct_id = cmp_unit.structure_table->get_structure_id(complex);

        // lower the layout into this unit on demand. build_struct_maps only registers the structs
        // each module declares itself, so two cases arrive here undeclared:
        //
        //  - a generic instantiation (Box<int>), which has no TypeDeclNode at all;
        //  - a struct declared in *another* module. `mem::alloc<Padded>(2)` is instantiated into
        //    the stdlib module, because that is where the `alloc<T>` template lives, but `Padded`
        //    is declared in main - so lowering that instance needs a layout the stdlib unit has
        //    never seen. allocating a user struct on the heap is a headline use of mem::, so this
        //    is the common case rather than a corner
        //
        // both are keyed on the ComplexType: intern_struct_type gives one llvm::StructType per
        // ComplexType in the context, and the unit table only holds the row and the offset table
        if (!struct_id) {
            create_llvm_struct_for_instance(complex, cmp_unit);
            struct_id = cmp_unit.structure_table->get_structure_id(complex);
        }

        if (!struct_id) {
            throw _ctx.error(fmt::format(
                "Struct '{}' is not declared in compilation unit '{}' ({})",
                complex->name.value_or("<anonymous>"),
                cmp_unit.ast_module ? cmp_unit.ast_module->name : "<unknown>",
                _ctx.function_context()
            ));
        }

        return cmp_unit.structure_table->get_structure(struct_id).llvm_struct;
    };

    if (llvm::Type *ty = llvm_type_of(type, *_ctx.llvm_context, _ctx.layout(), intern)) {
        return ty;
    }

    if (type.is_opaque()) {
        throw _ctx.error(fmt::format(
            "incomplete type '{}' reached lowering as a value - this is a compiler defect",
            type.get_type_desciption()
        ));
    }

    if (type.is_type_param()) {
        const AST::TypeParamDecl *param = type.get_type_param();

        std::string declared_at;
        if (param->name_token.has_value()) {
            declared_at = fmt::format(
                " declared at {}:{}",
                param->name_token.value().line(),
                param->name_token.value().char_offset()
            );
        }

        throw _ctx.error(fmt::format(
            "Cannot lower unresolved generic type parameter '{}'{} {}: generics must be "
            "instantiated with concrete types before compilation",
            param->describe(), declared_at, _ctx.function_context()
        ));
    }

    if (type.is_inline_array()) {
        throw _ctx.error(fmt::format(
            "Cannot lower inline array '{}' with an unbound length {}",
            type.get_type_desciption(), _ctx.function_context()
        ));
    }

    if (type.is_simd()) {
        throw _ctx.error(fmt::format(
            "Cannot lower vector '{}' with an unbound length {}",
            type.get_type_desciption(), _ctx.function_context()
        ));
    }

    if (type.is_const_value()) {
        throw _ctx.error(fmt::format(
            "Cannot lower a const generic value '{}' as a machine type {}",
            type.get_type_desciption(), _ctx.function_context()
        ));
    }

    throw _ctx.error(fmt::format(
        "Unsupported type '{}' {}",
        type.get_type_desciption(), _ctx.function_context()
    ));
}

llvm::Type *TypeLowering::get_llvm_type(const AST::ValueTypePrimitive type)
{
    llvm::Type *ty = llvm_type_of(
        AST::ValueType(type),
        *_ctx.llvm_context,
        _ctx.layout(),
        [](const AST::ComplexType *) -> llvm::Type * { return nullptr; }
    );

    if (ty == nullptr) {
        throw _ctx.error(fmt::format(
            "Unsupported primitive type '{}' {}",
            AST::get_primitive_name(type), _ctx.function_context()
        ));
    }

    return ty;
}

llvm::Value *TypeLowering::coerce_ssa(llvm::Value *value, const AST::ValueType &from, const AST::ValueType &to, const CmpUnit &cmp_unit)
{
    const AST::ValueType &source = from;
    const AST::ValueType &target = to;

    if (source == target) {
        return value;
    }

    // **the interface widening.** a class handle becomes `{ object, vtable }` - the object is the handle
    // unchanged and the vtable is resolved here, from the concrete class, which is the whole reason the
    // conversion lives at this end rather than at the call site
    //
    // it is here, in the one conversion table, so that every destination gets it from one change:
    // an initializer, an assignment, a member write, an argument and a return all route through
    // coerce_value. ahead of the pointer arm below because a class handle *is* a pointer under the hood
    // and that arm would pass it straight through as one
    if (target.is_interface() && source.is_class()) {
        llvm::Constant *vtable = get_or_create_vtable(source, target, cmp_unit);

        // every shape that has no table - a non-conforming class, an unmet requirement, an operator
        // requirement, a missing instance for a generic implementor - is refused with a located
        // diagnostic before codegen, so this is a compiler bug rather than a program error
        if (vtable == nullptr) {
            throw _ctx.error(fmt::format(
                "no vtable for '{}' as '{}' {}",
                source.get_type_desciption(), target.get_type_desciption(), _ctx.function_context()
            ));
        }

        llvm::Value *erased = llvm::UndefValue::get(iface_llvm_type());
        erased = _ctx.builder->CreateInsertValue(erased, value, { IfaceValue::object_index }, "iface.obj");
        erased = _ctx.builder->CreateInsertValue(erased, vtable, { IfaceValue::vtable_index }, "iface.vt");

        return erased;
    }

    // wrap/unwrap is coerce_value's. a pair that still names a tagged optional here is a
    // compiler bug rather than a conversion this table should guess at
    if (source.is_wrapped_optional() || target.is_wrapped_optional()) {
        throw _ctx.error(fmt::format(
            "optional wrap/unwrap reached the SSA conversion table from '{}' to '{}' {}",
            from.get_type_desciption(), to.get_type_desciption(), _ctx.function_context()
        ));
    }

    // an address is passed along as the address it is. reinterpreting one as pointing at a
    // different type is free under opaque pointers, and narrowing a nullable pointer to a
    // borrow is an assertion rather than a conversion - the trap for that is emitted by the
    // cast itself, not here
    if (target.is_pointer() || source.is_pointer()) {
        return value;
    }

    // a weak handle is an address too, and the two operations that produce one - gen_weak_of and
    // gen_strong_upgrade - already hand back exactly the value their destination wants. so there is
    // nothing to convert here, and importantly nothing to convert *silently*: a weak arriving where a
    // class is wanted was refused by is_implicitly_convertible long before this
    if (target.is_weak() || source.is_weak()) {
        return value;
    }

    if (!target.is_primitive()) {
        return value;
    }

    llvm::Type *target_llvm = get_llvm_type(target, cmp_unit);
    if (value->getType() == target_llvm) {
        return value;
    }

    // BinaryExprNode::result_type() answers unknown whenever its operands differ, so `from` is
    // frequently undeterminable at a decl/assign site. fall back to what the value actually
    // is, and let the target supply the signedness
    bool source_known = source.is_primitive() && !source.is_void();
    bool source_is_float = source_known ? source.is_floating_type() : value->getType()->isFloatingPointTy();
    bool source_is_int = source_known ? source.is_integer_type() : value->getType()->isIntegerTy();
    bool source_is_bool = source_known && source.is_boolean_type();
    bool source_signed = source_known ? source.is_signed_integer() : true;

    if (target.is_floating_type()) {
        if (source_is_int && !source_is_bool) {
            return source_signed
                ? _ctx.builder->CreateSIToFP(value, target_llvm)
                : _ctx.builder->CreateUIToFP(value, target_llvm);
        }
        if (source_is_bool) {
            return _ctx.builder->CreateUIToFP(value, target_llvm);
        }
        if (source_is_float) {
            return value->getType()->getPrimitiveSizeInBits() < target_llvm->getPrimitiveSizeInBits()
                ? _ctx.builder->CreateFPExt(value, target_llvm)
                : _ctx.builder->CreateFPTrunc(value, target_llvm);
        }
    }

    else if (target.is_integer_type()) {
        if (source_is_float) {
            // the saturating pair: a plain fptosi / fptoui is poison outside the integer's range
            return _ctx.builder->CreateIntrinsic(
                target.is_signed_integer() ? llvm::Intrinsic::fptosi_sat : llvm::Intrinsic::fptoui_sat,
                { target_llvm, value->getType() },
                { value }
            );
        }
        // a bool is one bit that means 0 or 1, so it always widens *unsigned*. it needs its own
        // row because is_integer_type() deliberately excludes bool, so the cast below never saw
        // it - and if it had, source_signed would have sign extended `true` into -1. reached by
        // `int32 $x = $b;` for a bool $b, and by a bool literal in a generic body whose T only
        // becomes an integer at the instance. `int32 $x = true;` does *not* reach it: the bool
        // literal parser converts that one at the destination, so both sides are already int32
        if (source_is_bool || value->getType()->isIntegerTy(1)) {
            return _ctx.builder->CreateIntCast(value, target_llvm, false);
        }

        if (source_is_int) {
            // CreateIntCast picks extend or truncate from the widths, and takes the *source's*
            // signedness for the extend - which is what makes uint8 -> uint32 a zero extend
            // where the old hand rolled cascades always sign extended
            return _ctx.builder->CreateIntCast(value, target_llvm, source_signed);
        }
    }

    else if (target.is_boolean_type()) {
        if (source_is_float) {
            return _ctx.builder->CreateFCmpONE(value, llvm::ConstantFP::get(value->getType(), 0.0));
        }
        if (source_is_int) {
            return _ctx.builder->CreateICmpNE(value, llvm::ConstantInt::get(value->getType(), 0));
        }
    }

    throw _ctx.error(fmt::format("unsupported type cast from '{}' to '{}' {}", from.get_type_desciption(), to.get_type_desciption(), _ctx.function_context()));
}

CodegenValue TypeLowering::coerce_value(
    const CodegenValue &value,
    const AST::ValueType &from,
    const AST::ValueType &to,
    const CmpUnit &cmp_unit
)
{
    if (from == to) {
        return value;
    }

    // read where nothing gets to, so there is no value to convert
    if (value.is_unreached) {
        llvm::Type *wanted = get_llvm_type(to, cmp_unit);
        return CodegenValue::unreached(wanted, aggregate_lives_in_memory(wanted, _ctx.layout()));
    }

    // wrap `T` -> `T?`. a large payload is stored fieldwise into a slot; a small one is
    // insertvalue. this is the only wrap table - coerce_ssa refuses a tagged pair
    if (AST::arrival_wraps_optional(from, to)) {
        // **an undetermined source is never wrapped as present.** it means a `null` that was never bound
        // to its destination, and wrapping one produces `{ i1 true, <garbage> }` - a value that claims to
        // be there and is not. every path that legitimately reaches here knows its source type
        if (AST::is_undetermined_type(from)) {
            throw _ctx.error(fmt::format(
                "an untyped value reached a '{}' destination - a null here was never bound to its type {}",
                to.get_type_desciption(), _ctx.function_context()
            ));
        }

        const AST::ValueType source_payload = AST::arrival_source_of(from, to);
        const AST::ValueType target_payload = AST::arrival_destination_of(from, to);
        CodegenValue payload = coerce_value(value, source_payload, target_payload, cmp_unit);
        llvm::StructType *opt_ty = optional_llvm_type(to, cmp_unit);

        // a flag-nullable class keeps its absence: `Hatak?` into `Vessel?` is present
        // iff the handle is. a non-nullable source is always there
        llvm::Value *has = from.is_nullable()
            ? gen_has_value(value, from)
            : llvm::ConstantInt::getTrue(*_ctx.llvm_context);

        if (payload.is_aggregate() || aggregate_lives_in_memory(opt_ty, _ctx.layout())) {
            llvm::Value *slot = _ctx.entry_alloca(opt_ty, "opt.wrap");
            llvm::Value *has_ptr = _ctx.builder->CreateStructGEP(
                opt_ty,
                slot,
                AST::k_optional_has_index,
                "opt.has.ptr"
            );
            _ctx.builder->CreateStore(has, has_ptr);
            llvm::Value *val_ptr = _ctx.builder->CreateStructGEP(
                opt_ty,
                slot,
                AST::k_optional_value_index,
                "opt.val.ptr"
            );
            _ctx.lvalues->gen_store(LValue{ val_ptr, target_payload }, payload);

            if (aggregate_lives_in_memory(opt_ty, _ctx.layout())) {
                return CodegenValue::aggregate(slot, opt_ty, Provenance::t_typed);
            }

            return CodegenValue::scalar(
                _ctx.builder->CreateLoad(opt_ty, slot, "opt.wrap")
            );
        }

        llvm::Value *ssa_payload = _ctx.materialize(payload, "opt.payload");
        llvm::Value *wrapped = llvm::UndefValue::get(opt_ty);
        wrapped = _ctx.builder->CreateInsertValue(
            wrapped,
            has,
            { AST::k_optional_has_index },
            "opt.has"
        );

        return CodegenValue::scalar(_ctx.builder->CreateInsertValue(
            wrapped,
            ssa_payload,
            { AST::k_optional_value_index },
            "opt.val"
        ));
    }

    if (from.is_wrapped_optional() && !to.is_nullable()) {
        return coerce_value(
            gen_unwrapped(value, from),
            AST::ValueType::make_non_nullable(from),
            to,
            cmp_unit
        );
    }

    // both sides nullable and not identical - `int32? -> int64?`. **passed through unconverted**:
    // the payloads would have to be unwrapped, converted and rewrapped under the tag they arrived
    // with, and that is not written yet
    if (from.is_wrapped_optional() && to.is_wrapped_optional()) {
        return value;
    }

    llvm::Type *to_llvm = get_llvm_type(to, cmp_unit);

    // a large aggregate converting as identity at LLVM (struct to itself, both-nullable
    // pass-through) stays an address. materialising it is the load gen_load refused
    if (value.is_aggregate()) {
        if (aggregate_lives_in_memory(to_llvm, _ctx.layout())) {
            return value;
        }

        return CodegenValue::scalar(
            coerce_ssa(_ctx.materialize(value, "agg.coerce"), from, to, cmp_unit)
        );
    }

    llvm::Value *coerced = coerce_ssa(value.scalar(), from, to, cmp_unit);

    if (aggregate_lives_in_memory(to_llvm, _ctx.layout())) {
        llvm::Value *slot = _ctx.entry_alloca(to_llvm, "agg.dst");
        _ctx.lvalues->gen_store(LValue{ slot, to }, CodegenValue::scalar(coerced));
        return CodegenValue::aggregate(slot, to_llvm, Provenance::t_typed);
    }

    return CodegenValue::scalar(coerced);
}
};
