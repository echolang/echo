#include <catch2/catch_test_macros.hpp>

#include <AST/ASTBundle.h>
#include <AST/AssignNode.h>
#include <AST/FunctionDeclNode.h>
#include <AST/TypeDeclNode.h>
#include <AST/VarDeclNode.h>
#include <AST/ASTVisibility.h>

#include "helpers.h"

using namespace AST;

using EchoTests::has_issue_containing;
using EchoTests::type_named;

namespace
{
    TypeDeclNode *require_type(Bundle &bundle, const std::string &name)
    {
        auto *decl = type_named(bundle.modules.find_module("test"), name);
        REQUIRE(decl != nullptr);
        return decl;
    }

    const AssignNode *nth_assign(const FunctionDeclNode *ctor, size_t index)
    {
        REQUIRE(ctor != nullptr);
        REQUIRE(ctor->body != nullptr);

        size_t seen = 0;
        for (const auto &child : ctor->body->children) {
            if (child.node() == nullptr || child.node()->get_node_type() != NodeType::n_assign) {
                continue;
            }

            if (seen == index) {
                return static_cast<const AssignNode *>(child.node());
            }

            seen++;
        }

        return nullptr;
    }

    size_t init_assignments(const FunctionDeclNode *ctor)
    {
        REQUIRE(ctor != nullptr);
        REQUIRE(ctor->body != nullptr);

        size_t n = 0;
        for (const auto &child : ctor->body->children) {
            if (child.node() != nullptr && child.node()->get_node_type() == NodeType::n_assign) {
                n++;
            }
        }

        return n;
    }
}

TEST_CASE("a promoted constructor parameter becomes a property and is seated", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Point {\n"
        "    constructor(public int32 $x, public int32 $y) {}\n"
        "}\n");

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto *point = require_type(*bundle, "Point");
    REQUIRE(point->properties().size() == 2);
    REQUIRE(point->properties()[0]->name() == "x");
    REQUIRE(point->properties()[1]->name() == "y");
    REQUIRE(point->properties()[0]->from_constructor_promotion);
    REQUIRE(point->properties()[1]->from_constructor_promotion);
    REQUIRE_FALSE(point->properties()[0]->promotes_property());
    REQUIRE_FALSE(point->properties()[1]->promotes_property());
    REQUIRE(point->properties()[0]->visibility == Visibility::t_public);
    REQUIRE(point->synthesized_constructor() == nullptr);
    REQUIRE(point->constructors().size() == 1);

    auto *ctor = point->constructors()[0];
    REQUIRE(ctor->args.size() == 2);
    REQUIRE(ctor->args[0]->promotes_property());
    REQUIRE(ctor->args[1]->promotes_property());
    REQUIRE(init_assignments(ctor) == 2);

    auto *first = nth_assign(ctor, 0);
    REQUIRE(first != nullptr);
    REQUIRE(first->is_initialization);
    REQUIRE(first->hands_over_value);
}

TEST_CASE("ordinary constructor parameters are not promoted", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Chevron {\n"
        "    constructor(public int32 $symbol, int32 $n) {\n"
        "        $this->symbol = $this->symbol % $n;\n"
        "    }\n"
        "}\n");

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto *chevron = require_type(*bundle, "Chevron");
    REQUIRE(chevron->properties().size() == 1);
    REQUIRE(chevron->properties()[0]->name() == "symbol");

    auto *ctor = chevron->constructors()[0];
    REQUIRE(ctor->args.size() == 2);
    REQUIRE(ctor->args[0]->promotes_property());
    REQUIRE_FALSE(ctor->args[1]->promotes_property());
}

TEST_CASE("promoted properties land in type-body source order", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Mix {\n"
        "    int32 $a = 0;\n"
        "    constructor(public int32 $b) {}\n"
        "    int32 $c = 0;\n"
        "}\n");

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto *mix = require_type(*bundle, "Mix");
    REQUIRE(mix->properties().size() == 3);
    REQUIRE(mix->properties()[0]->name() == "a");
    REQUIRE(mix->properties()[1]->name() == "b");
    REQUIRE(mix->properties()[2]->name() == "c");
    REQUIRE_FALSE(mix->properties()[0]->from_constructor_promotion);
    REQUIRE(mix->properties()[1]->from_constructor_promotion);
}

TEST_CASE("a later constructor may promote the same name", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Point {\n"
        "    constructor(public int32 $x, public int32 $y) {}\n"
        "    constructor(public int32 $x) { $this->y = 0; }\n"
        "}\n");

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto *point = require_type(*bundle, "Point");
    REQUIRE(point->properties().size() == 2);
    REQUIRE(point->constructors().size() == 2);
    REQUIRE(point->constructors()[0]->args[0]->promotes_property());
    REQUIRE(point->constructors()[1]->args[0]->promotes_property());
}

TEST_CASE("visibility on a function parameter is refused", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "function f(public int32 $x) : void {}\n");

    REQUIRE(has_issue_containing(*bundle, "on a parameter declares a property"));
}

TEST_CASE("a body-declared property cannot also be promoted", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Point {\n"
        "    int32 $x;\n"
        "    constructor(public int32 $x) {}\n"
        "}\n");

    REQUIRE(has_issue_containing(*bundle, "already a property"));
}

TEST_CASE("a promoted property cannot be redeclared in the type body", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Point {\n"
        "    constructor(public int32 $x) {}\n"
        "    int32 $x;\n"
        "}\n");

    REQUIRE(has_issue_containing(*bundle, "already a property"));
    auto *point = require_type(*bundle, "Point");
    REQUIRE(point->properties().size() == 1);
    REQUIRE(point->properties()[0]->from_constructor_promotion);
}

TEST_CASE("a copy constructor cannot promote its source", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Point {\n"
        "    constructor(public Point& $other) {}\n"
        "}\n");

    REQUIRE(has_issue_containing(*bundle, "copy constructor"));
    auto *point = require_type(*bundle, "Point");
    REQUIRE(point->properties().empty());
}

TEST_CASE("a private promoted parameter is a private property", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct ZPM {\n"
        "    constructor(private int32 $used, public int32 $capacity) {}\n"
        "}\n");

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto *zpm = require_type(*bundle, "ZPM");
    REQUIRE(zpm->properties().size() == 2);
    REQUIRE(zpm->properties()[0]->is_private());
    REQUIRE(zpm->properties()[1]->visibility == Visibility::t_public);
}

TEST_CASE("an internal promoted parameter is an internal property", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Gate {\n"
        "    constructor(internal int32 $x) {}\n"
        "}\n");

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto *gate = require_type(*bundle, "Gate");
    REQUIRE(gate->properties().size() == 1);
    REQUIRE(gate->properties()[0]->visibility == Visibility::t_module);
    REQUIRE(gate->properties()[0]->from_constructor_promotion);
    REQUIRE_FALSE(gate->properties()[0]->promotes_property());
}

TEST_CASE("a body that assigns a promoted field is not seated twice", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Chevron {\n"
        "    constructor(public int32 $symbol) {\n"
        "        $this->symbol = $symbol % 39;\n"
        "    }\n"
        "}\n");

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto *ctor = require_type(*bundle, "Chevron")->constructors()[0];
    REQUIRE(init_assignments(ctor) == 1);
    auto *assign = nth_assign(ctor, 0);
    REQUIRE(assign != nullptr);
    REQUIRE(assign->is_initialization);
    REQUIRE_FALSE(assign->hands_over_value);
}

TEST_CASE("a promoted parameter's default stays on the parameter", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct ZPM {\n"
        "    constructor(public int32 $capacity = 4096) {}\n"
        "}\n");

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    auto *zpm = require_type(*bundle, "ZPM");
    REQUIRE(zpm->properties().size() == 1);
    REQUIRE(zpm->properties()[0]->init_expr == nullptr);
    REQUIRE(zpm->constructors()[0]->args[0]->init_expr != nullptr);
}

TEST_CASE("a promoted parameter default does not fill a sibling constructor", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "struct Pair {\n"
        "    constructor(public int32 $x = 1) {}\n"
        "    constructor() {}\n"
        "}\n");

    REQUIRE(has_issue_containing(*bundle, "not assigned on all paths"));
}

TEST_CASE("visibility on an arrow-closure parameter is refused", "[property_promotion]")
{
    auto bundle = EchoTests::tests_make_parsed_bundle(
        "function run() : void {\n"
        "    function<int32(int32)> $f = (public int32 $x) => $x;\n"
        "}\n");

    REQUIRE(has_issue_containing(*bundle, "on a parameter declares a property"));
}
