#include <catch2/catch_test_macros.hpp>

#include <AST/ASTBundle.h>
#include <AST/ASTFunctionEmission.h>
#include <AST/ASTLaw.h>
#include <AST/ASTModule.h>
#include <AST/ExprNode.h>
#include <AST/FunctionDeclNode.h>
#include <AST/TypeDeclNode.h>
#include <Parser/LawDeclParser.h>
#include <set>
#include <string>

#include "helpers.h"

using EchoTests::tests_make_parsed_bundle;

namespace
{
    std::vector<AST::FunctionDeclNode *> functions_of(AST::Bundle &bundle, AST::MemberKind kind)
    {
        std::vector<AST::FunctionDeclNode *> found;

        for (auto &module : bundle.modules) {
            for (auto *decl : module->nodes.of_type<AST::FunctionDeclNode>()) {
                if (decl->member_kind == kind) {
                    found.push_back(decl);
                }
            }
        }

        return found;
    }

    bool starts_law(const std::string &content)
    {
        auto env = EchoTests::tests_make_parser_env(content);
        return Parser::starts_lawdecl(env.payload.cursor);
    }
}

TEST_CASE("a law is recognised by `law`, its name and what follows it", "[laws]")
{
    REQUIRE(starts_law("law add_comm(int32 $a) => $a == $a;"));
    REQUIRE(starts_law("law halve::below(int32 $x) => halve($x) <= $x;"));
    REQUIRE(starts_law("law generic<T>(T $a) => true;"));
    REQUIRE(starts_law("law irreflexive { }"));
    REQUIRE(starts_law("law { a(int32 $x) => true; }"));
    REQUIRE(starts_law("unsafe law irreflexive 'a reason';"));

    REQUIRE_FALSE(starts_law("law(1);"));
    REQUIRE_FALSE(starts_law("law::same($a, $b);"));
    REQUIRE_FALSE(starts_law("law $x = 1;"));
    REQUIRE_FALSE(starts_law("function law() : void {}"));
}

TEST_CASE("a law is a function returning bool whose body is its claim", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(
        "law lt_trans(int32 $a, int32 $b, int32 $c) where $a < $b, $b < $c => $a < $c;\n"
    );

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    const auto laws = functions_of(*bundle, AST::MemberKind::t_law);
    REQUIRE(laws.size() == 1);

    const AST::FunctionDeclNode &law = *laws[0];
    REQUIRE(law.func_name() == "law$lt_trans");
    REQUIRE(AST::law_display_name(law) == "lt_trans");
    REQUIRE(law.args.size() == 3);
    REQUIRE(law.get_return_type().is_boolean_type());
    REQUIRE(law.proof_decl == nullptr);

    const AST::LawStatement statement = AST::law_statement_of(law);
    REQUIRE(statement.premises.size() == 2);
    REQUIRE(statement.claim != nullptr);
    REQUIRE(statement.claim->result_type().is_boolean_type());
}

TEST_CASE("'law' ahead of 'function' is a modifier, and a function's name anywhere else", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(
        "law function helper(int32 $a) : int32 { return $a; }\n"
        "struct Box\n"
        "{\n"
        "    public int32 $v;\n"
        "    law const function reads() : int32 { return $this->v; }\n"
        "    private law static function makes() : int32 { return 1; }\n"
        "}\n"
        "function law(int32 $law) : int32 { return $law; }\n"
        "law refl(int32 $a) => helper($a) == $a;\n"
        "echo law(1);\n"
    );

    REQUIRE_FALSE(bundle->collector.has_critical_issues());
    REQUIRE(functions_of(*bundle, AST::MemberKind::t_law).size() == 1);

    std::set<std::string> specified;
    std::set<std::string> ordinary;

    for (auto &module : bundle->modules) {
        for (auto *decl : module->nodes.of_type<AST::FunctionDeclNode>()) {
            (AST::is_specification(decl) ? specified : ordinary).insert(decl->func_name());
        }
    }

    REQUIRE(specified == std::set<std::string> { "helper", "reads", "makes" });
    REQUIRE(ordinary.contains("law"));
}

TEST_CASE("a proof is a second function over the law's parameters", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(
        "law refl(int32 $a) => $a == $a\n"
        "{\n"
        "    refl($a);\n"
        "}\n"
    );

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    const auto laws = functions_of(*bundle, AST::MemberKind::t_law);
    const auto proofs = functions_of(*bundle, AST::MemberKind::t_proof);
    REQUIRE(laws.size() == 1);
    REQUIRE(proofs.size() == 1);

    REQUIRE(laws[0]->proof_decl == proofs[0]);
    REQUIRE(proofs[0]->proven_law == laws[0]);
    REQUIRE(proofs[0]->args.size() == 1);
    REQUIRE(proofs[0]->args[0] != laws[0]->args[0]);

    // the application inside the proof resolved to the law
    bool applied = false;

    for (auto &module : bundle->modules) {
        for (auto *call : module->nodes.of_type<AST::FunctionCallExprNode>()) {
            applied = applied || call->decl == laws[0];
        }
    }

    REQUIRE(applied);
}

TEST_CASE("a law filed under a function verifies it, and a proof applies it by that name", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(
        "function halve(int32 $x) : int32 { return $x >> 1; }\n"
        "law halve::below(int32 $x) where $x >= 0 => halve($x) <= $x;\n"
        "law halve::again(int32 $x) where $x >= 0 => halve($x) <= $x\n"
        "{\n"
        "    halve::below($x);\n"
        "}\n"
    );

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    const auto laws = functions_of(*bundle, AST::MemberKind::t_law);
    REQUIRE(laws.size() == 2);

    const AST::FunctionDeclNode *below = laws[0]->func_name() == "law$halve::below" ? laws[0] : laws[1];
    REQUIRE(AST::law_display_name(*below) == "halve::below");
    REQUIRE(below->law_targets.size() == 1);
    REQUIRE(below->law_targets[0].path == std::vector<std::string> { "halve" });

    bool applied = false;

    for (auto &module : bundle->modules) {
        for (auto *call : module->nodes.of_type<AST::FunctionCallExprNode>()) {
            applied = applied || call->decl == below;
        }
    }

    REQUIRE(applied);
}

TEST_CASE("an attribute on a block of laws reaches every member", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(
        "#[docs::note]\n"
        "law\n"
        "{\n"
        "    first(int32 $a) => $a == $a;\n"
        "    second(int32 $a) => $a + 0 == $a;\n"
        "}\n"
    );

    const auto laws = functions_of(*bundle, AST::MemberKind::t_law);
    REQUIRE(laws.size() == 2);

    for (const AST::FunctionDeclNode *law : laws) {
        REQUIRE(law->attributes.all().size() == 1);
    }
}

TEST_CASE("a law and its proof have no symbol", "[laws]")
{
    auto bundle = tests_make_parsed_bundle("law refl(int32 $a) => $a == $a {}\n");

    for (AST::MemberKind kind : { AST::MemberKind::t_law, AST::MemberKind::t_proof }) {
        const auto found = functions_of(*bundle, kind);
        REQUIRE(found.size() == 1);
        REQUIRE(AST::function_emission_kind(found[0]) == AST::FunctionEmission::t_no_symbol);
        REQUIRE_FALSE(AST::declaration_owes_a_body(found[0]));
    }
}

TEST_CASE("retiring takes a module's laws out of the arena unless it keeps them", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(
        "function twice(int32 $a) : int32 { return $a + $a; }\n"
        "law doubles(int32 $a) => twice($a) == $a + $a {}\n"
    );

    std::string module_name;

    for (auto &module : bundle->modules) {
        module_name = module->name;
    }

    AST::retire_laws(*bundle, { module_name });
    REQUIRE(functions_of(*bundle, AST::MemberKind::t_law).size() == 1);
    REQUIRE(functions_of(*bundle, AST::MemberKind::t_proof).size() == 1);

    AST::retire_laws(*bundle, {});
    REQUIRE(functions_of(*bundle, AST::MemberKind::t_law).empty());
    REQUIRE(functions_of(*bundle, AST::MemberKind::t_proof).empty());

    // the claim's call went with it, the function it called did not
    for (auto &module : bundle->modules) {
        for (auto *call : module->nodes.of_type<AST::FunctionCallExprNode>()) {
            REQUIRE((call->decl == nullptr || call->decl->func_name() != "twice"));
        }
    }

    REQUIRE(functions_of(*bundle, AST::MemberKind::t_free).size() >= 1);
}

namespace
{
    const char *k_ordered_program =
        "interface ordered<T>\n"
        "{\n"
        "    operator (const T& $a) < (const T& $b) : bool;\n"
        "    law irreflexive(const T& $a) => !($a < $a);\n"
        "}\n"
        "struct Gate : ordered<Gate>\n"
        "{\n"
        "    public int32 $x;\n"
        "    law irreflexive {}\n"
        "}\n"
        "operator (const Gate& $a) < (const Gate& $b) : bool { return $a->x < $b->x; }\n";
}

TEST_CASE("an interface's law is a template the interface holds and no requirement", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(k_ordered_program);

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    const auto laws = functions_of(*bundle, AST::MemberKind::t_law);
    REQUIRE(laws.size() == 1);

    const AST::FunctionDeclNode &law = *laws[0];
    REQUIRE(law.is_generic());
    REQUIRE(law.law_owner != nullptr);
    REQUIRE(law.law_owner->is_interface_kind());
    REQUIRE(law.owner_type == nullptr);
    REQUIRE_FALSE(law.is_interface_requirement());
    REQUIRE(law.law_owner->law_members().size() == 1);

    for (const AST::FunctionDeclNode *method : law.law_owner->methods()) {
        REQUIRE(method != &law);
    }

    const auto proofs = functions_of(*bundle, AST::MemberKind::t_proof);
    REQUIRE(proofs.size() == 1);
    REQUIRE(proofs[0]->proven_law == &law);
    REQUIRE(AST::find_inherited_law(*proofs[0]->law_owner, "irreflexive") == &law);
    REQUIRE(AST::find_inherited_law(*proofs[0]->law_owner, "transitive") == nullptr);

    // the proof takes the law's parameters through the conformance, `const T&` as `const Gate&`
    REQUIRE(proofs[0]->args.size() == 1);
    REQUIRE(proofs[0]->args[0]->name() == law.args[0]->name());
    REQUIRE(proofs[0]->args[0]->type().get_type_desciption() == "const Gate&");
}

TEST_CASE("`unsafe law` waives an inherited law with a reason", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(
        "interface ordered<T>\n"
        "{\n"
        "    operator (const T& $a) < (const T& $b) : bool;\n"
        "    law irreflexive(const T& $a) => !($a < $a);\n"
        "}\n"
        "struct Named : ordered<Named>\n"
        "{\n"
        "    public int32 $x;\n"
        "    unsafe law irreflexive 'a reason';\n"
        "}\n"
        "operator (const Named& $a) < (const Named& $b) : bool { return $a->x < $b->x; }\n"
    );

    REQUIRE_FALSE(bundle->collector.has_critical_issues());

    for (auto &module : bundle->modules) {
        for (auto *type : module->nodes.of_type<AST::TypeDeclNode>()) {
            if (type->type_name() == "Named") {
                REQUIRE(type->law_waivers.size() == 1);
                REQUIRE(type->law_waivers[0].law == "irreflexive");
                REQUIRE(type->law_waivers[0].reason == "a reason");
            }
        }
    }
}

TEST_CASE("an obligation exists only for a module that checks its laws", "[laws]")
{
    auto bundle = tests_make_parsed_bundle(k_ordered_program);

    REQUIRE(AST::law_obligations(*bundle).empty());

    std::string module_name;

    for (auto &module : bundle->modules) {
        module_name = module->name;
    }

    AST::retire_laws(*bundle, { module_name });

    const auto owed = AST::law_obligations(*bundle);
    REQUIRE(owed.size() == 1);
    REQUIRE(owed[0].arguments.size() == 1);
    REQUIRE(owed[0].proof != nullptr);
    REQUIRE(owed[0].unchecked.empty());

    // with nothing kept the template goes too, and takes itself off the interface
    AST::ComplexType *interface = owed[0].law->law_owner;
    AST::retire_laws(*bundle, {});

    REQUIRE(interface->law_members().empty());
    REQUIRE(functions_of(*bundle, AST::MemberKind::t_law).empty());
    REQUIRE(AST::law_obligations(*bundle).empty());
}
