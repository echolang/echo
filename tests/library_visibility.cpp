#include <catch2/catch_test_macros.hpp>

#include <Compiler/LLVM/Codegen/LibraryVisibility.h>

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

#include <memory>
#include <string>

// hide-except-export over hand-written IR: a local symbol beside the ones it hides

namespace
{
    const char *k_library_unit = R"(
@str = private unnamed_addr constant [3 x i8] c"hi\00"
@counter = global i32 0
@table = dllexport constant i32 1

define internal void @adapter() {
  ret void
}

define void @helper() {
  call void @adapter()
  ret void
}

define dllexport i32 @exported() {
  call void @helper()
  ret i32 0
}
)";

    const char *k_framework_unit = R"(
@Foo.typeinfo = linkonce_odr constant i8 0, !eco.identity !0
@__eco_crash_hook = linkonce_odr global ptr null, !eco.identity !0
@counter = global i32 0

define void @own() {
  ret void
}

define linkonce_odr void @instance() {
  ret void
}

!0 = !{}
)";
}

TEST_CASE("hide-except-export leaves a local symbol at default visibility", "[library_visibility]")
{
    llvm::LLVMContext context;
    llvm::SMDiagnostic error;
    std::unique_ptr<llvm::Module> module = llvm::parseAssemblyString(k_library_unit, error, context);
    REQUIRE(module != nullptr);

    Compiler::LLVM::hide_non_exported_symbols(*module);

    std::string problems;
    llvm::raw_string_ostream out(problems);
    INFO(problems);
    REQUIRE_FALSE(llvm::verifyModule(*module, &out));

    REQUIRE(module->getFunction("adapter")->hasDefaultVisibility());
    REQUIRE(module->getNamedGlobal("str")->hasDefaultVisibility());

    REQUIRE(module->getFunction("helper")->hasHiddenVisibility());
    REQUIRE(module->getNamedGlobal("counter")->hasHiddenVisibility());

    REQUIRE(module->getFunction("exported")->hasDefaultVisibility());
    REQUIRE(module->getNamedGlobal("table")->hasDefaultVisibility());
}

TEST_CASE("a plain lib hides a framework's identity and its own definitions", "[library_visibility]")
{
    llvm::LLVMContext context;
    llvm::SMDiagnostic error;
    std::unique_ptr<llvm::Module> module = llvm::parseAssemblyString(k_framework_unit, error, context);
    REQUIRE(module != nullptr);

    Compiler::LLVM::hide_non_exported_symbols(*module);
    REQUIRE(module->getNamedGlobal("Foo.typeinfo")->hasHiddenVisibility());
    REQUIRE(module->getFunction("own")->hasHiddenVisibility());
}

TEST_CASE("a framework keeps its identity and its own definitions visible", "[library_visibility]")
{
    llvm::LLVMContext context;
    llvm::SMDiagnostic error;
    std::unique_ptr<llvm::Module> module = llvm::parseAssemblyString(k_framework_unit, error, context);
    REQUIRE(module != nullptr);

    Compiler::LLVM::ExportPolicy policy;
    policy.keep_identity = true;
    policy.export_definitions = true;
    Compiler::LLVM::hide_non_exported_symbols(*module, policy);

    REQUIRE(module->getNamedGlobal("Foo.typeinfo")->hasDefaultVisibility());
    REQUIRE_FALSE(module->getNamedGlobal("Foo.typeinfo")->isDSOLocal());
    REQUIRE(module->getNamedGlobal("__eco_crash_hook")->hasDefaultVisibility());
    REQUIRE(module->getFunction("own")->hasDefaultVisibility());

    // every image keeps its own copy of an instance, and of state nobody marked
    REQUIRE(module->getFunction("instance")->hasHiddenVisibility());
    REQUIRE(module->getNamedGlobal("counter")->hasHiddenVisibility());
}
