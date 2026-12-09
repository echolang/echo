#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "subprocess.h"

// what becomes of a law the kernel was asked about: a certificate offered from proofs/ that does not
// check, one written for a law as it used to be, no kernel at all, a counterexample, and the
// certificates echoc keeps between runs
//
// subprocess tests rather than corpus goldens because proofs/ and the certificate store sit beside a
// manifest, and every corpus case is a loose file

namespace fs = std::filesystem;

namespace
{

using EchoTests::ProcessResult;
using EchoTests::write_file;

class ScopedProject : public EchoTests::ScopedProject
{
public:
    explicit ScopedProject(const std::string &name) :
        EchoTests::ScopedProject("law_certificates", name)
    {};
};

void write_project(const ScopedProject &project, const std::string &laws)
{
    write_file(
        project.root() / "module.eco",
        "#[module: \"certified\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(
        project.root() / "src/laws.eco",
        "public function halve(int32 $x) : int32\n"
        "{\n    return $x / 2;\n}\n\n" + laws);
}

const std::string k_halved = "law halve::below(int32 $x) where $x >= 0 => halve($x) <= $x;\n";

// the value of `"key":"..."` in the first record that has one
std::string json_field(const std::string &output, const std::string &key)
{
    const std::string marker = "\"" + key + "\":\"";
    const size_t at = output.find(marker);

    if (at == std::string::npos) {
        return "";
    }

    const size_t start = at + marker.size();
    return output.substr(start, output.find('"', start) - start);
}

std::string read_text(const fs::path &path)
{
    std::ifstream in(path);
    std::stringstream out;
    out << in.rdbuf();
    return out.str();
}

};

TEST_CASE("a certificate from proofs/ that does not check is rejected", "[law_certificates]")
{
    ScopedProject project("rejected");
    write_project(project, k_halved);

    const std::string verification = json_field(project.echoc("prove --diagnostics=json").output, "verification");
    REQUIRE_FALSE(verification.empty());

    write_file(project.root() / "proofs/halve.below.cert", "(verification " + verification + ")\n(close (refl true))\n");

    const ProcessResult proven = project.echoc("prove --diagnostics=json");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("LawCertificateRejected") != std::string::npos);
    REQUIRE(proven.output.find("\"status\":\"rejected\"") != std::string::npos);
    REQUIRE(proven.output.find("the derivation shows") != std::string::npos);
}

TEST_CASE("one written for what the law checked before is stale", "[law_certificates]")
{
    ScopedProject project("stale");
    write_project(project, k_halved);
    write_file(project.root() / "proofs/halve.below.cert", "(verification 00)\n(close (refl true))\n");

    const ProcessResult proven = project.echoc("prove --diagnostics=json");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("\"status\":\"stale\"") != std::string::npos);
}

TEST_CASE("a certificate the kernel wrote is accepted from proofs/", "[law_certificates]")
{
    ScopedProject project("accepted");
    write_project(project, k_halved);

    const ProcessResult emitted = project.echoc("prove --emit-obligations obligations");
    INFO(emitted.output);
    REQUIRE(emitted.exit_code == 0);
    REQUIRE(EchoTests::file_exists(project.root() / "obligations/statement.core"));
    REQUIRE(read_text(project.root() / "obligations/certificate.grammar").find("PROOF") != std::string::npos);

    write_file(project.root() / "proofs/halve.below.cert", read_text(project.root() / "obligations/halve.below.cert"));

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code == 0);
}

TEST_CASE("with no checker to ask, a law is unchecked", "[law_certificates]")
{
    ScopedProject project("no_checker");
    write_project(project, k_halved);

    const ProcessResult proven = project.echoc(
        "prove --diagnostics=json",
        project.root(),
        { { "ECHO_CHECKER", (project.root() / "missing-checker").string() } }
    );
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("LawCheckerUnavailable") != std::string::npos);
    REQUIRE(proven.output.find("\"status\":\"unchecked\"") != std::string::npos);
}

TEST_CASE("a counterexample is refuted once the kernel has evaluated it", "[law_certificates]")
{
    ScopedProject project("refuted");
    write_project(project, "law halved_smaller(int32 $x) where $x > 0 => halve($x) < $x - 1;\n");

    const ProcessResult proven = project.echoc("prove --diagnostics=json");
    INFO(proven.output);
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("\"status\":\"refuted\"") != std::string::npos);
    REQUIRE_FALSE(json_field(proven.output, "counterexample").empty());
}

TEST_CASE("what the kernel accepted is kept for the next run, and only that", "[law_certificates]")
{
    ScopedProject project("cached");
    write_project(project, k_halved);
    REQUIRE(project.echoc("prove").exit_code == 0);

    const fs::path store = project.root() / "ecobuild" / "law-certificates";
    INFO(store.string());
    REQUIRE(fs::is_directory(store));

    size_t kept = 0;

    for (const auto &file : fs::directory_iterator(store)) {
        if (file.path().extension() == ".cert") {
            kept++;
            // a certificate that no longer matches its seal is ignored rather than trusted
            write_file(file.path(), "(close (refl true))\n");
        }
    }

    REQUIRE(kept > 0);

    const ProcessResult again = project.echoc("prove");
    INFO(again.output);
    REQUIRE(again.exit_code == 0);

    // a law that is gone takes its certificate with it
    write_project(project, "law zero_halved() => halve(0) == 0;\n");
    REQUIRE(project.echoc("prove").exit_code == 0);

    size_t now = 0;

    for (const auto &file : fs::directory_iterator(store)) {
        now += file.path().extension() == ".cert" ? 1 : 0;
    }

    REQUIRE(now == 1);
}

TEST_CASE("a loop lemma the checker could not prove is recorded, and the verdicts stay", "[law_certificates]")
{
    ScopedProject project("unproven_lemma");
    write_file(
        project.root() / "module.eco",
        "#[module: \"certified\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    // nothing shows this loop ends, so its lemma has no proof; one call of it unrolls
    write_file(
        project.root() / "src/laws.eco",
        "public function settle(uint32 $x) : uint32\n"
        "{\n"
        "    uint32 $n = $x;\n\n"
        "    while ($n > 1) {\n"
        "        if ($n % 2 == 0) {\n"
        "            $n = $n / 2;\n"
        "        }\n"
        "        else {\n"
        "            $n = 3 * $n + 1;\n"
        "        }\n"
        "    }\n\n"
        "    return $n;\n"
        "}\n\n"
        "law settle::one() => settle(1) == 1;\n");

    const ProcessResult first = project.echoc("prove");
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    const fs::path store = project.root() / "ecobuild" / "law-certificates";
    fs::path recorded;

    for (const auto &file : fs::directory_iterator(store)) {
        if (file.path().extension() == ".unproven") {
            recorded = file.path();
        }
    }

    REQUIRE(!recorded.empty());

    // read back, the record skips the search and changes no verdict
    const ProcessResult again = project.echoc("prove");
    INFO(again.output);
    REQUIRE(again.exit_code == 0);
    REQUIRE(again.output == first.output);
    REQUIRE(fs::exists(recorded));

    // one whose seal no longer matches is searched for again
    write_file(recorded, "forged\n");
    const ProcessResult forged = project.echoc("prove");
    INFO(forged.output);
    REQUIRE(forged.output == first.output);
}

TEST_CASE("#[proofs:] moves where certificates are read from, inside the module", "[law_certificates]")
{
    ScopedProject project("proofs_attribute");
    write_project(project, k_halved);
    write_file(
        project.root() / "module.eco",
        "#[module: \"certified\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[proofs: \"certificates\"]\n");

    write_file(project.root() / "certificates/halve.below.cert", "(verification 00)\n(close (refl true))\n");

    const ProcessResult read = project.echoc("prove");
    INFO(read.output);
    REQUIRE(read.exit_code != 0);
    REQUIRE(read.output.find("LawCertificateRejected") != std::string::npos);

    write_file(
        project.root() / "module.eco",
        "#[module: \"certified\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[proofs: \"../elsewhere\"]\n");

    const ProcessResult outside = project.echoc("prove");
    INFO(outside.output);
    REQUIRE(outside.exit_code != 0);
    REQUIRE(outside.output.find("outside the module's own directory") != std::string::npos);
}
