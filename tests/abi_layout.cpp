#include <catch2/catch_test_macros.hpp>

#include <Compiler/LLVM/Codegen/ClassLayout.h>
#include <Compiler/LLVM/Codegen/IfaceValue.h>

// **Echo ABI 1**, the half the compiler owns: a program and a framework built by two releases read
// each other's class blocks, typeinfo and interface values through these indices. a value changing
// here breaks every framework built before it, so it is a new ABI. the standard library's layouts
// are tests_eco/abi/echo_abi_1

TEST_CASE("ABI 1: a class block is two counts, its typeinfo, then the payload", "[abi]")
{
    using namespace Compiler::LLVM;

    STATIC_REQUIRE(ClassBox::strong_index == 0);
    STATIC_REQUIRE(ClassBox::weak_index == 1);
    STATIC_REQUIRE(ClassBox::typeinfo_index == 2);
    STATIC_REQUIRE(ClassBox::payload_index == 3);
    STATIC_REQUIRE(ClassBox::deiniting_count == -(1LL << 62));
}

TEST_CASE("ABI 1: a typeinfo is its conformances, its flags and the deinit that releases any object", "[abi]")
{
    using namespace Compiler::LLVM;

    STATIC_REQUIRE(ClassTypeInfo::conformance_count_index == 0);
    STATIC_REQUIRE(ClassTypeInfo::conformances_index == 1);
    STATIC_REQUIRE(ClassTypeInfo::flags_index == 2);
    STATIC_REQUIRE(ClassTypeInfo::deinit_index == 3);
    STATIC_REQUIRE(ClassTypeInfo::atomic_flag == 1);

    STATIC_REQUIRE(ClassConformance::identity_index == 0);
    STATIC_REQUIRE(ClassConformance::vtable_index == 1);
}

TEST_CASE("ABI 1: an interface value is the object then the vtable, whose slot 0 releases it", "[abi]")
{
    using namespace Compiler::LLVM;

    STATIC_REQUIRE(IfaceValue::object_index == 0);
    STATIC_REQUIRE(IfaceValue::vtable_index == 1);
    STATIC_REQUIRE(IfaceValue::vtable_release_slot == 0);
    STATIC_REQUIRE(IfaceValue::first_method_slot == 1);
}
