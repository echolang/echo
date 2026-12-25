#include <catch2/catch_test_macros.hpp>

#include <string>

#include "subprocess.h"

// a law outside a target's scope holds in every program that compiles it, whatever a scope adds.
// subprocess tests because a target is a thing a manifest declares, and a corpus case has none

namespace
{

using EchoTests::ProcessResult;
using EchoTests::write_file;

class ScopedProject : public EchoTests::ScopedProject
{
public:
    explicit ScopedProject(const std::string &name) :
        EchoTests::ScopedProject("law_programs", name)
    {};
};

const std::string k_library =
    "namespace app;\n"
    "public function g(int64 $x) : int32 { return 1; }\n"
    "public function f(int32 $x) : int32 { return g($x); }\n";

const std::string k_closer = "namespace app;\npublic function g(int32 $x) : int32 { return 2; }\n";

void write_manifest(const ScopedProject &project, const std::string &targets)
{
    write_file(project.root() / "module.eco", "#[module: \"two\"]\n#[sources: [\"src/lib.eco\"]]\n" + targets);
}

};

TEST_CASE("an overload only the tests compile proves nothing of the program", "[law_programs]")
{
    ScopedProject project("test_scope");
    write_manifest(project, "#[target: test] { #[sources: [\"tests/*.eco\"]] }\n");
    write_file(project.root() / "src/lib.eco", k_library + "law f::two(int32 $x) => f($x) == 2;\n");
    write_file(project.root() / "tests/closer.eco", k_closer);

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("refuted  two/lib.eco::app::f::two") != std::string::npos);
    REQUIRE(proven.output.find("as its consumers compile it") != std::string::npos);

    REQUIRE(project.echoc("test --prove").exit_code != 0);
}

TEST_CASE("nor does one only one of two programs compiles", "[law_programs]")
{
    ScopedProject project("exe_scope");
    write_manifest(
        project,
        "#[target: exe { name: \"a\", entry: \"src/a.eco\" }] { #[sources: [\"src/a.eco\"]] }\n"
        "#[target: exe { name: \"b\", entry: \"src/b.eco\" }] { #[sources: [\"src/b.eco\", \"src/closer.eco\"]] }\n"
    );
    write_file(project.root() / "src/lib.eco", k_library + "law f::one(int32 $x) => f($x) == 1;\n");
    write_file(project.root() / "src/a.eco", "echo app::f(1);\n");
    write_file(project.root() / "src/b.eco", "echo app::f(1);\n");
    write_file(project.root() / "src/closer.eco", k_closer);

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("the target 'b'") != std::string::npos);
    REQUIRE(proven.output.find("the target 'a'") == std::string::npos);
    REQUIRE(proven.output.find("refuted  two/lib.eco::app::f::one") != std::string::npos);
}

TEST_CASE("nor one a scope's dependency declares", "[law_programs]")
{
    ScopedProject project("scoped_depends");
    write_manifest(
        project,
        "#[target: exe { name: \"b\", entry: \"src/b.eco\" }] { #[sources: [\"src/b.eco\"]] #[depends: \"other\"] }\n"
    );
    write_file(project.root() / "src/lib.eco", k_library + "law f::one(int32 $x) => f($x) == 1;\n");
    write_file(project.root() / "src/b.eco", "echo app::f(1);\n");
    write_file(project.root() / "other/module.eco", "#[module: \"other\"]\n#[sources: \"*.eco\"]\n");
    write_file(project.root() / "other/closer.eco", k_closer);

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("refuted  two/lib.eco::app::f::one") != std::string::npos);
}

TEST_CASE("a law in a program's own scope is proven there, once", "[law_programs]")
{
    ScopedProject project("law_in_a_scope");
    write_manifest(
        project,
        "#[target: exe { name: \"b\", entry: \"src/b.eco\" }] { #[sources: [\"src/b.eco\"]] }\n"
    );
    write_file(project.root() / "src/lib.eco", k_library + "law f::one(int32 $x) => f($x) == 1;\n");
    write_file(project.root() / "src/b.eco", "function h(int32 $x) : int32 { return app::f($x); }\nlaw h::one(int32 $x) => h($x) == 1;\necho h(1);\n");

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code == 0);
    REQUIRE(proven.output.find("2 laws proven") != std::string::npos);

    // one lock for the module, and every program's laws in it
    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);
    REQUIRE(project.echoc("prove").exit_code == 0);
}

TEST_CASE("a law about every type leaves out what any of the programs leaves out", "[law_programs]")
{
    ScopedProject project("waived_in_one");
    write_manifest(
        project,
        "#[target: exe { name: \"a\", entry: \"src/a.eco\" }] { #[sources: [\"src/a.eco\"]] }\n"
        "#[target: exe { name: \"b\", entry: \"src/b.eco\" }] { #[sources: [\"src/b.eco\"]] }\n"
    );
    write_file(
        project.root() / "src/lib.eco",
        "public interface sized<T>\n{\n    const function size() : int32;\n\n    law above(T $t) => $t->size() > 0;\n}\n\n"
        "public struct One : sized<One>\n{\n    public int32 $n;\n\n    public const function size() : int32\n    {\n        return 1;\n    }\n}\n\n"
        "public function ok<T: sized<T>>(const T& $t) : bool\n{\n    return $t->size() > 0;\n}\n\n"
        "law ok::always<T: sized<T>>(T $t) => ok($t);\n"
    );
    write_file(project.root() / "src/a.eco", "echo ok(One(1));\n");
    write_file(
        project.root() / "src/b.eco",
        // false of one value in 2^64, so the search finds none and the waiver stands
        "struct Bad : sized<Bad>\n{\n    public uint64 $n;\n\n    unsafe law above 'known';\n\n"
        "    public const function size() : int32\n    {\n"
        "        uint64 $a = ($this->n ^ ($this->n >> 33)) * 18397679294719823053;\n"
        "        uint64 $b = ($a ^ ($a >> 29)) * 14181476777654086739;\n\n"
        "        if (($b ^ ($b >> 32)) == 15079266949879912809) {\n            return 0;\n        }\n\n"
        "        return 1;\n    }\n}\n\necho ok(Bad(5));\n"
    );

    const ProcessResult listed = project.echoc("prove");
    INFO(listed.output);
    REQUIRE(listed.exit_code == 0);
    REQUIRE(listed.output.find("proven  two/lib.eco::ok::always  (not of Bad, which waives 'above')") != std::string::npos);

    const ProcessResult records = project.echoc("prove --diagnostics=json");
    INFO(records.output);
    REQUIRE(records.output.find("\"detail\":\"not of Bad, which waives 'above'\"") != std::string::npos);
}

TEST_CASE("a type that keeps what a law assumes is enough in one of the programs", "[law_programs]")
{
    ScopedProject project("kept_in_one");
    write_manifest(project, "#[target: exe { name: \"b\", entry: \"src/b.eco\" }] { #[sources: [\"src/b.eco\"]] }\n");
    write_file(
        project.root() / "src/lib.eco",
        "public interface sized<T>\n{\n    const function size() : int32;\n\n    law above(T $t) => $t->size() > 0;\n}\n\n"
        "public function ok<T: sized<T>>(const T& $t) : bool\n{\n    return $t->size() > 0;\n}\n\n"
        "law ok::always<T: sized<T>>(T $t) => ok($t);\n"
    );
    write_file(project.root() / "src/b.eco", "echo 1;\n");

    const std::string unkept = "(no type here is shown to keep what it assumes)";
    const ProcessResult without = project.echoc("prove");
    INFO(without.output);
    REQUIRE(without.exit_code == 0);
    REQUIRE(without.output.find(unkept) != std::string::npos);

    write_file(
        project.root() / "src/b.eco",
        "struct One : sized<One>\n{\n    public int32 $n;\n\n    public const function size() : int32\n    {\n        return 1;\n    }\n}\n\necho ok(One(1));\n"
    );

    const ProcessResult with = project.echoc("prove");
    INFO(with.output);
    REQUIRE(with.exit_code == 0);
    REQUIRE(with.output.find(unkept) == std::string::npos);
}

TEST_CASE("an error of a later program that breaks no law is shown", "[law_programs]")
{
    ScopedProject project("shared_name");
    write_manifest(
        project,
        "#[target: exe { name: \"b\", entry: \"src/b.eco\" }] { #[sources: [\"src/b.eco\", \"src/more.eco\"]] }\n"
    );
    write_file(project.root() / "src/lib.eco", k_library + "law f::one(int32 $x) => f($x) == 1;\n");
    write_file(project.root() / "src/b.eco", "echo app::f(1);\n");
    write_file(project.root() / "src/more.eco", "namespace app;\n");
    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);

    // two laws of one name, which nothing but a lock minds
    write_file(
        project.root() / "src/more.eco",
        "namespace app;\n"
        "interface ordered<T>\n{\n    law irreflexive(const T& $a) => !($a < $a);\n}\n\n"
        "interface strict<T>\n{\n    law irreflexive(const T& $a) => !($a < $a) && !($a < $a);\n}\n\n"
        "struct Gate : ordered<Gate>, strict<Gate>\n{\n    public int32 $n;\n}\n\n"
        "operator (const Gate& $a) < (const Gate& $b) : bool\n{\n    return $a->n < $b->n;\n}\n"
    );

    for (const std::string command : {"prove", "prove --approve-spec"}) {
        const ProcessResult proven = project.echoc(command);
        INFO(proven.output);
        REQUIRE(proven.exit_code != 0);
        REQUIRE(proven.output.find("LawLockNameShared") != std::string::npos);
    }
}

TEST_CASE("a law that fails in every program is reported once", "[law_programs]")
{
    ScopedProject project("fails_twice");
    write_manifest(project, "#[target: exe { name: \"b\", entry: \"src/b.eco\" }] { #[sources: [\"src/b.eco\"]] }\n");
    write_file(project.root() / "src/lib.eco", k_library + "law f::two(int32 $x) => f($x) == 2;\n");
    write_file(project.root() / "src/b.eco", "echo app::f(1);\n");

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("the target 'b'") == std::string::npos);
}

TEST_CASE("a lock is left alone where the first program does not parse", "[law_programs]")
{
    ScopedProject project("tests_do_not_parse");
    write_manifest(
        project,
        "#[target: test] { #[sources: [\"tests/*.eco\"]] }\n"
        "#[target: exe { name: \"b\", entry: \"src/b.eco\" }] { #[sources: [\"src/b.eco\"]] }\n"
    );
    const std::string helper = "function h(int32 $x) : int32 { return app::f($x); }\nlaw h::one(int32 $x) => h($x) == 1;\n";
    write_file(project.root() / "src/lib.eco", k_library + "law f::one(int32 $x) => f($x) == 1;\n");
    write_file(project.root() / "src/b.eco", "echo app::f(1);\n");
    write_file(project.root() / "tests/helper.eco", helper);
    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);

    write_file(project.root() / "tests/helper.eco", helper + "function broken( {\n");

    const ProcessResult plain = project.echoc("prove");
    INFO(plain.output);
    REQUIRE(plain.exit_code != 0);
    REQUIRE(plain.output.find("declares no such law any more") == std::string::npos);
    REQUIRE(project.echoc("prove --approve-spec").exit_code != 0);

    // the approval of the tests' own law is still there
    write_file(project.root() / "tests/helper.eco", helper);
    const ProcessResult again = project.echoc("prove");
    INFO(again.output);
    REQUIRE(again.exit_code == 0);
}
