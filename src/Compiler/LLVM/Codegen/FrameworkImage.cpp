#include "Compiler/LLVM/Codegen/FrameworkImage.h"

#include "AST/ASTFramework.h"
#include "AST/ASTFrameworkAvailability.h"
#include "AST/ASTModule.h"
#include "AST/ASTReach.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "Compiler/LLVM/CodegenContext.h"

#include <fmt/core.h>

#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <vector>

bool Compiler::LLVM::class_is_the_images(const CodegenContext &ctx, const AST::ComplexType &type)
{
    const AST::Module *module = AST::module_of(&type);

    return module != nullptr
        && AST::is_resilient_class(type)
        && ctx.options.codegen.provided_by_image(module->name);
}

void Compiler::LLVM::emit_framework_markers(CodegenContext &ctx)
{
    const Compiler::CodegenTarget &row = ctx.options.codegen;
    llvm::Module &module = *ctx.current_module();
    llvm::Type *byte = llvm::Type::getInt8Ty(*ctx.llvm_context);

    if (row.is_framework()) {
        // DLLExport is the keep-visible marker hide_non_exported_symbols honours
        auto exported_constant = [&](llvm::Type *type, uint64_t value, const std::string &name) {
            auto *global = new llvm::GlobalVariable(
                module,
                type,
                /*isConstant=*/true,
                llvm::GlobalValue::ExternalLinkage,
                llvm::ConstantInt::get(type, value),
                name
            );
            global->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
        };

        exported_constant(byte, 0, Compiler::framework_marker_symbol(ctx.entry_module_name));
        exported_constant(
            llvm::Type::getInt64Ty(*ctx.llvm_context),
            row.compiled_framework_version(ctx.entry_module_name).value_or(0),
            Compiler::framework_version_symbol(ctx.entry_module_name)
        );
    }

    std::vector<llvm::Constant *> references;

    for (const Compiler::LinkedImage &image : row.linked_images()) {
        references.push_back(new llvm::GlobalVariable(
            module,
            byte,
            /*isConstant=*/true,
            llvm::GlobalValue::ExternalLinkage,
            nullptr,
            Compiler::framework_marker_symbol(image.module)
        ));
    }

    if (references.empty()) {
        return;
    }

    // data, so the loader binds it at load rather than on a first call that may never come. internal
    // (ld64 drops the atom of an `l`-prefixed private label, and the reference with it)
    auto *table_type = llvm::ArrayType::get(ctx.opaque_ptr_type(), references.size());
    auto *table = new llvm::GlobalVariable(
        module,
        table_type,
        /*isConstant=*/true,
        llvm::GlobalValue::InternalLinkage,
        llvm::ConstantArray::get(table_type, references),
        "__eco_framework_markers"
    );

    llvm::appendToUsed(module, { table });
}

void Compiler::LLVM::gen_framework_available(CodegenContext &ctx, AST::FunctionCallExprNode &node)
{
    const auto asked = AST::framework_availability_asked(node);

    if (!asked.has_value()) {
        throw ctx.error(fmt::format(
            "'available' takes a framework and a version, both written out {}", ctx.function_context()
        ));
    }

    const auto &[framework, wanted] = *asked;

    // compiled in, so the version is this program's own and there is no image to read it from
    if (const std::optional<uint64_t> own = ctx.options.codegen.compiled_framework_version(framework)) {
        ctx.push_scalar(llvm::ConstantInt::getBool(*ctx.llvm_context, *own >= wanted));
        return;
    }

    llvm::Module &module = *ctx.current_module();
    llvm::Type *word = llvm::Type::getInt64Ty(*ctx.llvm_context);
    const std::string symbol = Compiler::framework_version_symbol(framework);

    llvm::GlobalVariable *cell = module.getGlobalVariable(symbol, true);

    if (cell == nullptr) {
        cell = new llvm::GlobalVariable(
            module,
            word,
            /*isConstant=*/true,
            llvm::GlobalValue::ExternalWeakLinkage,
            nullptr,
            symbol
        );
    }

    llvm::Function *fn = ctx.builder->GetInsertBlock()->getParent();
    llvm::BasicBlock *before = ctx.builder->GetInsertBlock();
    auto *read = llvm::BasicBlock::Create(*ctx.llvm_context, "framework.version", fn);
    auto *done = llvm::BasicBlock::Create(*ctx.llvm_context, "framework.available", fn);

    ctx.builder->CreateCondBr(ctx.builder->CreateIsNull(cell, "framework.absent"), done, read);

    ctx.set_insert_point(read);
    llvm::Value *loaded = ctx.builder->CreateLoad(word, cell, "framework.loaded");
    ctx.builder->CreateBr(done);

    ctx.set_insert_point(done);
    llvm::PHINode *version = ctx.builder->CreatePHI(word, 2, "framework.running");
    version->addIncoming(llvm::ConstantInt::get(word, 0), before);
    version->addIncoming(loaded, read);

    ctx.push_scalar(ctx.builder->CreateICmpUGE(
        version,
        llvm::ConstantInt::get(word, wanted),
        "framework.new_enough"
    ));
}
