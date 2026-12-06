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
        "#[sources: \"src/*.eco\"]\n");

    write_file(
        project.root() / "src/laws.eco",
        "public function halve(int32 $x) : int32\n"
        "{\n" + halve_body + "\n}\n\n"
        "public function is_small(int32 $x) : bool\n"
        "{\n" + is_small_body + "\n}\n\n"
        "law halve::below(int32 $x) where $x >= 0, is_small($x) => halve($x) <= $x;\n");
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

TEST_CASE("two laws of one name in two namespaces keep a lock line each", "[law_lock]")
{
    ScopedProject project("namespaced_names");

    write_file(
        project.root() / "module.eco",
        "#[module: \"locked\"]\n"
        "#[sources: \"src/*.eco\"]\n");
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
        "#[sources: \"src/*.eco\"]\n");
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
        "#[sources: \"src/*.eco\"]\n");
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
        "}\n");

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
        "#[sources: \"src/*.eco\"]\n");
    write_file(
        project.root() / "src/next.eco",
        "public function next(uint16 $x) : usize\n"
        "{\n"
        "    return ($x as usize) + 1;\n"
        "}\n\n"
        "law next_nonzero(uint16 $x) => next($x) != 0;\n");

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
