#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

#include "subprocess.h"

// what laws.lock promises: a law's specification changes only where somebody approved it. a target's
// body is the implementation and may change freely; anything else the law reaches is the specification
//
// subprocess tests rather than corpus goldens because a lock sits beside a manifest, and every corpus
// case is a loose file

namespace fs = std::filesystem;

namespace
{

using EchoTests::ProcessResult;
using EchoTests::write_file;

class ScopedProject : public EchoTests::ScopedProject
{
public:
    explicit ScopedProject(const std::string &name) :
        EchoTests::ScopedProject("law_lock", name)
    {};
};

// `is_small` is specification, `halve` is the implementation the law verifies
void write_project(const ScopedProject &project, const std::string &halve_body, const std::string &is_small_body)
{
    write_file(
        project.root() / "module.eco",
        "#[module: \"locked\"]\n"
        "#[sources: \"src/*.eco\"]\n"
    );

    write_file(
        project.root() / "src/laws.eco",
        "public function halve(int32 $x) : int32\n"
        "{\n" + halve_body + "\n}\n\n"
        "public function is_small(int32 $x) : bool\n"
        "{\n" + is_small_body + "\n}\n\n"
        "law halve::below(int32 $x) where $x >= 0, is_small($x) => halve($x) <= $x;\n"
    );
}

const std::string k_halve = "    return $x / 2;";
const std::string k_is_small = "    return $x < 1000;";

};

TEST_CASE("approving writes laws.lock, and an unchanged project passes it", "[law_lock]")
{
    ScopedProject project("approve_then_pass");
    write_project(project, k_halve, k_is_small);

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code == 0);
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "laws.lock"));

    const ProcessResult approved = project.echoc("prove --approve-spec");
    INFO(approved.output);
    REQUIRE(approved.exit_code == 0);
    REQUIRE(EchoTests::file_exists(project.root() / "laws.lock"));

    const ProcessResult again = project.echoc("prove");
    INFO(again.output);
    REQUIRE(again.exit_code == 0);
}

TEST_CASE("a target's body may change without an approval", "[law_lock]")
{
    ScopedProject project("target_body_changes");
    write_project(project, k_halve, k_is_small);
    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);

    write_project(project, "    return $x >> 1;", k_is_small);

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code == 0);
}

TEST_CASE("a specification function's body may not", "[law_lock]")
{
    ScopedProject project("specification_changes");
    write_project(project, k_halve, k_is_small);
    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);

    // still true of every value the law is about, and still a different specification
    write_project(project, k_halve, "    return $x <= 999;");

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("LawSpecificationChanged") != std::string::npos);
    REQUIRE(proven.output.find("its definitions moved") != std::string::npos);
}

TEST_CASE("what a generic law assumes of its constraint is approved with it", "[law_lock]")
{
    const auto written = [](const std::string &claim) {
        return "public interface I<T>\n{\n    const function g() : int32;\n    law p(const T& $a) => " + claim + ";\n}\n"
            "public function f<T : I<T>>(T $a) : int32 { return $a->g(); }\n"
            "law f::p<T : I<T>>(T $a) => f($a) > 0 { I::p($a); }\n";
    };

    ScopedProject project("assumed");
    write_project(project, k_halve, k_is_small);
    write_file(project.root() / "src/more.eco", written("$a->g() > 0"));

    const ProcessResult approved = project.echoc("prove --approve-spec --audit");
    INFO(approved.output);
    REQUIRE(approved.exit_code == 0);
    REQUIRE(approved.output.find("more.eco::f::p  (I::p)") != std::string::npos);

    // no type keeps it, and under it anything holds
    write_file(project.root() / "src/more.eco", written("$a->g() > 0 && $a->g() < 0"));

    const ProcessResult weakened = project.echoc("prove");
    INFO(weakened.output);
    REQUIRE(weakened.exit_code != 0);
    REQUIRE(weakened.output.find("LawSpecificationChanged") != std::string::npos);
}

TEST_CASE("a law laws.lock does not list is not approved", "[law_lock]")
{
    ScopedProject project("not_listed");
    write_project(project, k_halve, k_is_small);
    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);

    write_file(project.root() / "src/more.eco", "law zero_halved() => halve(0) == 0;\n");

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("LawSpecificationNotApproved") != std::string::npos);
}

TEST_CASE("a record per law names its status and what it was checked against", "[law_lock]")
{
    ScopedProject project("json_records");
    write_project(project, k_halve, k_is_small);

    const ProcessResult proven = project.echoc("prove --diagnostics=json");
    INFO(proven.output);
    REQUIRE(proven.exit_code == 0);
    REQUIRE(proven.output.find("\"status\":\"proven\"") != std::string::npos);
    REQUIRE(proven.output.find("\"verifies\":[\"halve\"]") != std::string::npos);
    REQUIRE(proven.output.find("\"specification\":\"") != std::string::npos);
}

TEST_CASE("a law's record names the type in range that waived what it assumes", "[law_lock]")
{
    ScopedProject project("json_waived_in_range");
    write_file(project.root() / "module.eco", "#[module: \"app\"]\n#[sources: [\"*.eco\"]]\n");
    write_file(
        project.root() / "nat.eco",
        "interface joined<T>\n"
        "{\n"
        "    const function join(const T& $other) : T;\n"
        "    const function size() : uint32;\n"
        "    law either_way(const T& $a, const T& $b) => $a->join($b)->size() == $b->join($a)->size();\n"
        "}\n"
        "enum Nat : joined<Nat>\n"
        "{\n"
        "    case zero;\n"
        "    indirect case succ(Nat $pred);\n"
        "    unsafe law either_way 'two inductions';\n"
        "    const function join(const Nat& $other) : Nat\n"
        "    {\n"
        "        return match ($this) { Nat::zero => $other, Nat::succ($p) => Nat::succ($p->join($other)), };\n"
        "    }\n"
        "    const function size() : uint32\n"
        "    {\n"
        "        return match ($this) { Nat::zero => 0, Nat::succ($p) => $p->size() + 1, };\n"
        "    }\n"
        "}\n"
        "function both<T: joined<T>>(const T& $a, const T& $b) : uint32 { return $a->join($b)->size(); }\n"
        "law both::either_way<T: joined<T>>(T $a, T $b) => both($a, $b) == both($b, $a);\n"
    );

    const ProcessResult proven = project.echoc("prove --diagnostics=json");
    INFO(proven.output);
    REQUIRE(proven.exit_code == 0);
    REQUIRE(proven.output.find("\"status\":\"proven\",\"detail\":\"not of Nat, which waives 'either_way'; no type here is shown to keep what it assumes\"") != std::string::npos);
}

TEST_CASE("two laws of one name in two namespaces keep a lock line each", "[law_lock]")
{
    ScopedProject project("namespaced_names");

    write_file(
        project.root() / "module.eco",
        "#[module: \"locked\"]\n"
        "#[sources: \"src/*.eco\"]\n"
    );
    write_file(project.root() / "src/a.eco", "namespace a;\n\nlaw commutes(int32 $x, int32 $y) => $x + $y == $y + $x;\n");
    write_file(project.root() / "src/b.eco", "namespace b;\n\nlaw commutes(int32 $x, int32 $y) => $x * $y == $y * $x;\n");

    const ProcessResult approved = project.echoc("prove --approve-spec");
    INFO(approved.output);
    REQUIRE(approved.exit_code == 0);
    REQUIRE(approved.output.find("a::commutes") != std::string::npos);
    REQUIRE(approved.output.find("b::commutes") != std::string::npos);

    // with one line between them, one of the two always read as changed
    const ProcessResult again = project.echoc("prove");
    INFO(again.output);
    REQUIRE(again.exit_code == 0);
}

TEST_CASE("two laws of one name in two namespaces write a certificate each", "[law_lock]")
{
    ScopedProject project("namespaced_certificates");

    write_file(
        project.root() / "module.eco",
        "#[module: \"locked\"]\n"
        "#[sources: \"src/*.eco\"]\n"
    );
    write_file(project.root() / "src/a.eco", "namespace a;\n\nlaw commutes(int32 $x, int32 $y) => $x + $y == $y + $x;\n");
    write_file(project.root() / "src/b.eco", "namespace b;\n\nlaw commutes(int32 $x, int32 $y) => $x * $y == $y * $x;\n");

    const ProcessResult emitted = project.echoc("prove --emit-obligations out");
    INFO(emitted.output);
    REQUIRE(emitted.exit_code == 0);
    REQUIRE(EchoTests::file_exists(project.root() / "out/a.commutes.cert"));
    REQUIRE(EchoTests::file_exists(project.root() / "out/b.commutes.cert"));

    // offered back, each is the certificate of its own law
    fs::create_directories(project.root() / "proofs");
    fs::copy_file(project.root() / "out/a.commutes.cert", project.root() / "proofs/a.commutes.cert");
    fs::copy_file(project.root() / "out/b.commutes.cert", project.root() / "proofs/b.commutes.cert");

    const ProcessResult offered = project.echoc("prove");
    INFO(offered.output);
    REQUIRE(offered.exit_code == 0);
}

TEST_CASE("two inherited laws of one name pass, and only a lock refuses them", "[law_lock]")
{
    ScopedProject project("shared_inherited_names");

    write_file(
        project.root() / "module.eco",
        "#[module: \"locked\"]\n"
        "#[sources: \"src/*.eco\"]\n"
    );
    write_file(
        project.root() / "src/gate.eco",
        "interface ordered<T>\n"
        "{\n"
        "    law irreflexive(const T& $a) => !($a < $a);\n"
        "}\n\n"
        "interface strict<T>\n"
        "{\n"
        "    law irreflexive(const T& $a) => !($a < $a) && !($a < $a);\n"
        "}\n\n"
        "struct Gate : ordered<Gate>, strict<Gate>\n"
        "{\n"
        "    public int32 $n;\n"
        "}\n\n"
        "operator (const Gate& $a) < (const Gate& $b) : bool\n"
        "{\n"
        "    return $a->n < $b->n;\n"
        "}\n"
    );

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code == 0);

    // one line per name, so neither could be approved
    const ProcessResult approved = project.echoc("prove --approve-spec");
    INFO(approved.output);
    REQUIRE(approved.exit_code != 0);
    REQUIRE(approved.output.find("LawLockNameShared") != std::string::npos);
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "laws.lock"));
}

TEST_CASE("a law about usize is approved at each width on its own", "[law_lock]")
{
    ScopedProject project("pointer_widths");

    write_file(
        project.root() / "module.eco",
        "#[module: \"locked\"]\n"
        "#[sources: \"src/*.eco\"]\n"
    );
    write_file(
        project.root() / "src/next.eco",
        "public function next(uint16 $x) : usize\n"
        "{\n"
        "    return ($x as usize) + 1;\n"
        "}\n\n"
        "law next_nonzero(uint16 $x) => next($x) != 0;\n"
    );

    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);
    REQUIRE(project.echoc("prove --target-os wasi --approve-spec").exit_code == 0);
    REQUIRE(EchoTests::file_exists(project.root() / "laws.lock"));
    REQUIRE(EchoTests::file_exists(project.root() / "laws.ptr32.lock"));

    // the statement reads differently at 32 bits, and approving it there did not move the 64-bit line
    const ProcessResult host = project.echoc("prove");
    INFO(host.output);
    REQUIRE(host.exit_code == 0);

    const ProcessResult wasi = project.echoc("prove --target-os wasi");
    INFO(wasi.output);
    REQUIRE(wasi.exit_code == 0);
}

namespace
{

// a waiver in `Odd` of an interface's law, `claim` its statement
void write_waiver(const ScopedProject &project, const std::string &claim, const std::string &reason)
{
    write_file(
        project.root() / "module.eco",
        "#[module: \"locked\"]\n"
        "#[sources: \"src/*.eco\"]\n"
    );
    write_file(
        project.root() / "src/odd.eco",
        "interface ordered<T>\n"
        "{\n"
        "    law irreflexive(const T& $a) => " + claim + ";\n"
        "}\n\n"
        "struct Odd : ordered<Odd>\n"
        "{\n"
        "    public ptr<int32> $n;\n"
        "    unsafe law irreflexive '" + reason + "';\n"
        "}\n\n"
        "operator (const Odd& $a) < (const Odd& $b) : bool\n"
        "{\n"
        "    return $a->n < $b->n;\n"
        "}\n"
    );
}

};

TEST_CASE("an approved law that is gone is reported until that is approved", "[law_lock]")
{
    ScopedProject project("law_removed");
    write_project(project, k_halve, k_is_small);
    write_file(project.root() / "src/more.eco", "law zero_halved() => halve(0) == 0;\n");
    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);

    write_file(project.root() / "src/more.eco", "\n");

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("approves the law 'zero_halved'") != std::string::npos);

    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);
    REQUIRE(project.echoc("prove").exit_code == 0);
}

TEST_CASE("the last law of a module that is gone is reported as any other", "[law_lock]")
{
    ScopedProject project("last_law_removed");
    write_project(project, k_halve, k_is_small);
    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);

    write_file(project.root() / "src/laws.eco", "public function halve(int32 $x) : int32 { return $x / 2; }\n");

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("approves the law 'halve::below'") != std::string::npos);

    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);
    REQUIRE(project.echoc("prove").exit_code == 0);

    // with no law to report it at, a lock that does not read is still an error
    write_file(project.root() / "laws.lock", "nonsense\n");

    const ProcessResult unreadable = project.echoc("prove");
    INFO(unreadable.output);
    REQUIRE(unreadable.exit_code != 0);
    REQUIRE(unreadable.output.find("does not read") != std::string::npos);
}

TEST_CASE("approving a module with no law and no lock writes none", "[law_lock]")
{
    ScopedProject project("no_law_no_lock");
    write_project(project, k_halve, k_is_small);
    write_file(project.root() / "src/laws.eco", "public function halve(int32 $x) : int32 { return $x / 2; }\n");

    REQUIRE(project.echoc("prove --approve-spec").exit_code == 0);
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "laws.lock"));
}

TEST_CASE("a waiver's line holds the reason and what the waived law states", "[law_lock]")
{
    ScopedProject project("waiver_statement");
    write_waiver(project, "!($a < $a)", "compares addresses");

    const ProcessResult approved = project.echoc("prove --approve-spec");
    INFO(approved.output);
    REQUIRE(approved.exit_code == 0);
    REQUIRE(project.echoc("prove").exit_code == 0);

    write_waiver(project, "!($a < $a) && $a == $a", "compares addresses");
    const ProcessResult restated = project.echoc("prove");
    INFO(restated.output);
    REQUIRE(restated.exit_code != 0);

    write_waiver(project, "!($a < $a)", "another reason");
    const ProcessResult reasoned = project.echoc("prove");
    INFO(reasoned.output);
    REQUIRE(reasoned.exit_code != 0);
    REQUIRE(reasoned.output.find("its waiver moved") != std::string::npos);
}

TEST_CASE("a certificate that does not read costs its own law", "[law_lock]")
{
    ScopedProject project("malformed_certificate");
    write_project(project, k_halve, k_is_small);
    write_file(project.root() / "src/more.eco", "law zero_halved() => halve(0) == 0;\nlaw one_halved() => halve(1) == 0;\n");

    // an unbalanced one, one that closes early and goes on with a line of the statement, one holding a
    // byte that is no text, and no certificate
    for (const std::string offered : {
        "(verification 00)\n(close (true)",
        "(verification 00)\n(done)) (axiom \"all\" () () false)",
        "(verification 00)\n(a \xff)",
        "nothing",
        "" }) {
        write_file(project.root() / "proofs/zero_halved.cert", offered);

        const ProcessResult proven = project.echoc("prove");
        INFO(offered);
        INFO(proven.output);
        REQUIRE(proven.exit_code != 0);
        REQUIRE(proven.output.find("'zero_halved.cert' offered for the law 'zero_halved' does not read") != std::string::npos);
        REQUIRE(proven.output.find("LawCheckerUnavailable") == std::string::npos);
        REQUIRE(proven.output.find("proven  locked/more.eco::one_halved") != std::string::npos);
    }
}
