#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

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
using EchoTests::read_text;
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
        "#[sources: \"src/*.eco\"]\n"
    );

    write_file(
        project.root() / "src/laws.eco",
        "public function halve(int32 $x) : int32\n"
        "{\n    return $x / 2;\n}\n\n" + laws
    );
}

const std::string k_halved = "law halve::below(int32 $x) where $x >= 0 => halve($x) <= $x;\n";

// the last file of the store with this extension, or none
fs::path file_with_extension(const fs::path &store, const std::string &extension)
{
    fs::path found;

    for (const auto &file : fs::directory_iterator(store)) {
        if (file.path().extension() == extension) {
            found = file.path();
        }
    }

    return found;
}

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

TEST_CASE("a bound only integer rounding gives is the linear rule's, not a bit-blast", "[law_certificates]")
{
    // `i + 3` stays inside the sort only through `i / 3` rounded down, a cut ahead of the take
    ScopedProject project("rounded");
    write_project(
        project,
        "law steps_by_three(usize $i, usize $n) where $i <= $n, $n < 0xFFFFFFFFFFFFFFFF, $i % 3 == 0, "
        "$i + 3 <= $n => ($i + 3) % 3 == 0;\n"
    );

    const ProcessResult emitted = project.echoc("prove --emit-obligations obligations");
    INFO(emitted.output);
    REQUIRE(emitted.exit_code == 0);

    const std::string certificate = read_text(project.root() / "obligations/steps_by_three.cert");
    INFO(certificate.substr(0, 400));
    REQUIRE(certificate.find("linAtoms") != std::string::npos);
    REQUIRE(certificate.find("bvAtoms") == std::string::npos);
    REQUIRE(certificate.find("bvDecide") == std::string::npos);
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

TEST_CASE("a proof is kept for another program and one that does not check costs a search", "[law_certificates]")
{
    ScopedProject project("proof_store");
    const fs::path store = project.root() / "proofs-of-this-user";
    const std::vector<std::pair<std::string, std::string>> env = { { "ECO_LAW_STORE", store.string() } };
    const std::string prove = "prove laws.eco";

    write_file(
        project.root() / "laws.eco",
        "function share(int64 $x, int64 $y) : int64\n{\n    return $x / $y;\n}\n\n"
        "law share::shrinks(int64 $x, int64 $y) where $x >= 0 && $y > 0 => share($x, $y) <= $x;\n"
    );
    REQUIRE(project.echoc(prove, project.root(), env).exit_code == 0);

    size_t kept = 0;

    for (const auto &file : fs::directory_iterator(store)) {
        kept += file.path().extension() == ".proof" ? 1 : 0;
        write_file(file.path(), "(named 0 (close (refl true)))\n");
    }

    REQUIRE(kept > 0);

    const ProcessResult again = project.echoc(prove, project.root(), env);
    INFO(again.output);
    REQUIRE(again.exit_code == 0);

    // what was refused gives way to what the search found
    for (const auto &file : fs::directory_iterator(store)) {
        REQUIRE(read_text(file.path()).find("(close (refl true))") == std::string::npos);
    }
}

TEST_CASE("a loop lemma the checker could not prove is recorded, and the verdicts stay", "[law_certificates]")
{
    ScopedProject project("unproven_lemma");
    write_file(
        project.root() / "module.eco",
        "#[module: \"certified\"]\n"
        "#[sources: \"src/*.eco\"]\n"
    );

    // from an even start this loop never ends, so its lemma has no proof, and the search says so at
    // once rather than by spending its steps; one call of it unrolls
    write_file(
        project.root() / "src/laws.eco",
        "public function settle(uint32 $x) : uint32\n"
        "{\n"
        "    uint32 $n = $x;\n\n"
        "    while ($n != 1) {\n"
        "        $n = $n + 2;\n"
        "    }\n\n"
        "    return $n;\n"
        "}\n\n"
        "law settle::one() => settle(1) == 1;\n"
    );

    const ProcessResult first = project.echoc("prove");
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    const fs::path store = project.root() / "ecobuild" / "law-certificates";
    const fs::path recorded = file_with_extension(store, ".unproven");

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

TEST_CASE("a law whose search ran out is said again without a search", "[law_certificates]")
{
    ScopedProject project("exhausted_law");

    // true, but only by an induction no proof body asks for
    write_project(
        project,
        "public function steps(uint32 $n) : uint32\n"
        "{\n    if ($n == 0) {\n        return 0;\n    }\n\n    return 1 + steps($n - 1);\n}\n\n"
        "law steps::count(uint32 $n) => steps($n) == $n;\n"
    );

    const ProcessResult first = project.echoc("prove");
    INFO(first.output);
    REQUIRE(first.exit_code != 0);

    const fs::path store = project.root() / "ecobuild" / "law-certificates";
    const fs::path recorded = file_with_extension(store, ".exhausted");

    REQUIRE(!recorded.empty());

    // read back, the record skips the search and the run says what it said
    const ProcessResult again = project.echoc("prove");
    INFO(again.output);
    REQUIRE(again.output == first.output);
    REQUIRE(fs::exists(recorded));

    // one whose seal no longer matches is searched for again
    write_file(recorded, "0\n");
    const ProcessResult forged = project.echoc("prove");
    INFO(forged.output);
    REQUIRE(forged.output == first.output);
}

TEST_CASE("what the checker searched for on its own account is kept, and changes no verdict", "[law_certificates]")
{
    ScopedProject project("asides");

    // a recursion that may stop: the checker looks for a proof that it always answers, and finds none
    write_project(
        project,
        "public function halved(uint32 $n) : uint32\n"
        "{\n    if ($n == 7) {\n        die('seven');\n    }\n\n"
        "    if ($n == 0) {\n        return 0;\n    }\n\n    return halved($n / 2);\n}\n\n"
        "law halved::four() => halved(4) == 0;\n"
        "law halved::seven() => halved(7) == 0;\n"
    );

    const ProcessResult first = project.echoc("prove");
    INFO(first.output);
    REQUIRE(first.exit_code != 0);

    const fs::path store = project.root() / "ecobuild" / "law-certificates";
    const fs::path recorded = file_with_extension(store, ".asides");

    REQUIRE(!recorded.empty());

    const ProcessResult again = project.echoc("prove");
    INFO(again.output);
    REQUIRE(again.output == first.output);
    REQUIRE(fs::exists(recorded));

    // one whose seal no longer matches is not read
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
        "#[proofs: \"certificates\"]\n"
    );

    write_file(project.root() / "certificates/halve.below.cert", "(verification 00)\n(close (refl true))\n");

    const ProcessResult read = project.echoc("prove");
    INFO(read.output);
    REQUIRE(read.exit_code != 0);
    REQUIRE(read.output.find("LawCertificateRejected") != std::string::npos);

    write_file(
        project.root() / "module.eco",
        "#[module: \"certified\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[proofs: \"../elsewhere\"]\n"
    );

    const ProcessResult outside = project.echoc("prove");
    INFO(outside.output);
    REQUIRE(outside.exit_code != 0);
    REQUIRE(outside.output.find("outside the module's own directory") != std::string::npos);
}

#if !defined(_WIN32)
TEST_CASE("a checker that crashes in one law's search costs that law, and the run answers the rest", "[law_certificates]")
{
    ScopedProject project("halted");
    write_project(project, k_halved + "law halve::zero() => halve(0) == 0;\n");

    // the real checker, until the first run starts the search of the last law's line: there it crashes
    const fs::path real = fs::path(EchoTests::echoc_binary()).parent_path() / "echo-checker";
    const fs::path flag = project.root() / "crashed";
    const fs::path stand_in = project.root() / "crashing-checker";
    write_file(
        stand_in,
        "#!/bin/sh\n"
        "if [ -f '" + flag.string() + "' ]; then exec '" + real.string() + "' \"$@\"; fi\n"
        ": > '" + flag.string() + "'\n"
        "'" + real.string() + "' \"$@\" | while IFS= read -r line; do\n"
        "    printf '%s\\n' \"$line\"\n"
        "    if [ \"$line\" = 'trying law 2' ]; then exit 134; fi\n"
        "done\n"
        "exit 134\n"
    );
    fs::permissions(stand_in, fs::perms::owner_all);

    const ProcessResult proven = project.echoc("prove", project.root(), { { "ECHO_CHECKER", stand_in.string() } });
    INFO(proven.output);
    REQUIRE(fs::exists(flag));
    REQUIRE(proven.exit_code != 0);
    REQUIRE(proven.output.find("LawCheckerStopped") != std::string::npos);
    REQUIRE(proven.output.find("'halve::zero' is not proven: the checker crashed") != std::string::npos);
    REQUIRE(proven.output.find("LawCheckerUnavailable") == std::string::npos);
    REQUIRE(proven.output.find("'halve::below'") == std::string::npos);
}
#endif

#ifndef _WIN32
TEST_CASE("only a run of the checker that ends by itself, with one verdict for each law, certifies", "[law_certificates]")
{
    const fs::path real = fs::path(EchoTests::echoc_binary()).parent_path() / "echo-checker";

    struct Row
    {
        const char *name;

        // what the stand-in does with the real checker's answer
        std::string script;
        const char *said;
    };

    const std::vector<Row> rows = {
        // a second verdict takes the first back
        { "twice", "\"$REAL\" \"$@\"; echo '0 proven'\n", "answered something other than a verdict: 0 proven" },

        // it says that all is proven, and dies each time
        { "dies", "\"$REAL\" \"$@\"; exit 3\n", "crashed (exit 3) after its verdicts, and again when asked for nothing else" },

        // the first run says proven of everything and dies, the one after it answers
        {
            "changes",
            "if [ -f \"$FLAG\" ]; then \"$REAL\" \"$@\"; exit $?; fi\n: > \"$FLAG\"\necho '0 proven (hyp 0)'\necho '1 proven (hyp 0)'\nexit 3\n",
            "refuted  certified/laws.eco::halve::wrong"
        },
    };

    for (const Row &row : rows) {
        ScopedProject project(std::string("certifies_") + row.name);
        write_project(project, k_halved + "law halve::wrong(int32 $x) => halve($x) == $x;\n");

        const fs::path stand_in = project.root() / "stand-in";
        write_file(
            stand_in,
            "#!/bin/sh\nREAL='" + real.string() + "'\nFLAG='" + (project.root() / "flag").string() + "'\n" + row.script
        );
        fs::permissions(stand_in, fs::perms::owner_all);

        const ProcessResult proven = project.echoc("prove", project.root(), { { "ECHO_CHECKER", stand_in.string() } });
        INFO(row.name);
        INFO(proven.output);
        REQUIRE(proven.exit_code != 0);
        REQUIRE(proven.output.find(row.said) != std::string::npos);
        REQUIRE(proven.output.find("proven  certified/laws.eco::halve::wrong") == std::string::npos);
    }
}
#endif

TEST_CASE("a law bounding an answer's length asks for the answer handed, and the kernel proves it", "[law_certificates]")
{
    // the checker's input beside the statement is written too, so the run can be repeated by hand
    ScopedProject project("bounded");
    write_project(
        project,
        "function doubled(string::view $s) : string\n"
        "{\n"
        "    $out = '';\n"
        "    usize $i = 0;\n"
        "\n"
        "    while ($i < $s->size) {\n"
        "        law::invariant($i <= $s->size && $out->size() == $i + $i);\n"
        "        $out->push($s->byte($i));\n"
        "        $out->push($s->byte($i));\n"
        "        $i = $i + 1;\n"
        "    }\n"
        "\n"
        "    return $out;\n"
        "}\n"
        "\n"
        "law doubled::size(string::view $s) => doubled($s)->size() == $s->size + $s->size;\n"
    );

    const ProcessResult emitted = project.echoc("prove --emit-obligations obligations");
    INFO(emitted.output);
    REQUIRE(emitted.exit_code == 0);

    const std::string search = read_text(project.root() / "obligations/search.core");
    INFO(search.substr(0, 2000));
    REQUIRE(search.find("(bounded ") != std::string::npos);

    // a warm run offers the certificate the first one kept
    const std::filesystem::path store = project.root() / "ecobuild/law-certificates";
    bool kept = false;

    for (const auto &file : std::filesystem::directory_iterator(store)) {
        kept = kept || file.path().extension() == ".bounded";
    }

    REQUIRE(kept);
}

TEST_CASE("a checker past its memory limit is stopped, and nothing is recorded of the search", "[law_certificates]")
{
    ScopedProject project("memory");

    // what is held is read now and then, so the search has to take longer than that
    write_project(
        project,
        "function spread(uint64 $x) : uint64\n{\n    return ($x & 0x7f) * (($x >> 8) & 0x7f);\n}\n\n"
        "law spread::below(uint64 $x) => spread($x) == (($x >> 8) & 0x7f) * ($x & 0x7f) && spread($x) <= 16129;\n"
    );

    // no checker starts in under a megabyte
    const ProcessResult stopped = project.echoc("prove --checker-memory 1");
    INFO(stopped.output);
    REQUIRE(stopped.exit_code != 0);
    REQUIRE(stopped.output.find("LawCheckerStopped") != std::string::npos);
    REQUIRE(stopped.output.find("The law 'spread::below' is not proven: the checker held") != std::string::npos);
    REQUIRE(stopped.output.find("past the 1.0 MB it may hold") != std::string::npos);

    // how much a search held depends on the machine, so the store says nothing about it
    for (const auto &entry : fs::recursive_directory_iterator(project.root())) {
        const fs::path extension = entry.path().extension();
        INFO(entry.path().string());
        REQUIRE(extension != ".exhausted");
        REQUIRE(extension != ".unproven");
    }

    const ProcessResult proven = project.echoc("prove");
    INFO(proven.output);
    REQUIRE(proven.exit_code == 0);
    REQUIRE(proven.output.find("1 law proven") != std::string::npos);
}

TEST_CASE("a certificate may prove a lemma of its own and read it", "[law_certificates]")
{
    ScopedProject project("lemma");
    write_file(project.root() / "module.eco", "#[module: \"aside\"]\n#[sources: \"src/*.eco\"]\n");
    write_file(
        project.root() / "src/twice.eco",
        "public function twice(uint32 $n) : uint32\n{\n    return $n * 2;\n}\n\n"
        "public law twice::even(uint32 $n) => twice($n) % 2 == 0;\n"
    );

    const ProcessResult emitted = project.echoc("prove --no-stdlib --emit-obligations obligations");
    INFO(emitted.output);
    REQUIRE(emitted.exit_code == 0);

    // the builder's certificate is over `$n`, variable 0: the same proof over a fresh variable 7 is the
    // lemma, and the law is that lemma read at `$n`
    const std::string found = read_text(project.root() / "obligations/twice.even.cert");
    const size_t newline = found.find('\n');
    const std::string verification = found.substr(0, newline);
    std::string proof = found.substr(newline + 1, found.find('\n', newline + 1) - newline - 1);

    // the proof without the wrapper that says what its numbers name
    REQUIRE(proof.starts_with("(named "));
    proof = proof.substr(proof.find("(shared "));
    proof.pop_back();

    for (size_t at = proof.find("(v 0 (i 32 u))"); at != std::string::npos; at = proof.find("(v 0 (i 32 u))", at)) {
        proof.replace(at, 14, "(v 7 (i 32 u))");
    }

    const std::string goal =
        "(same (o eq b (i 32 u) (o rem (i 32 u) (i 32 u) (a 0 (i 32 u) (v 7 (i 32 u))) (n (i 32 u) 2)) (n (i 32 u) 0)) true)";
    const auto offer = [&](size_t index) {
        write_file(
            project.root() / "proofs/twice.even.cert",
            verification + "\n(lemma ((7 (i 32 u))) () " + goal + " " + proof + " (close (lemma " + std::to_string(index)
                + " ((v 0 (i 32 u))) ((leaf (v 0 (i 32 u)))) ())))\n"
        );
        fs::remove_all(project.root() / "ecobuild");
        return project.echoc("prove --no-stdlib");
    };

    const ProcessResult read = offer(0);
    INFO(read.output);
    REQUIRE(read.exit_code == 0);
    REQUIRE(read.output.find("1 law proven") != std::string::npos);

    // a lemma the proof never proved is not one it may read
    const ProcessResult unread = offer(1);
    INFO(unread.output);
    REQUIRE(unread.exit_code != 0);
    REQUIRE(unread.output.find("LawCertificateRejected") != std::string::npos);
}

TEST_CASE("a generic law proven at its carriers is read at a type of the program only where it checks", "[law_certificates]")
{
    // the corpus pins the verdicts; this pins that the kernel took the instance line, or did not
    const std::string pick =
        "function pick<T: contract::comparable<T>>(T $a, T $b) : T\n"
        "{\n    if ($a < $b) {\n        return $b;\n    }\n\n    return $a;\n}\n\n"
        "law pick::not_below<T: contract::comparable<T>>(T $a, T $b) => !(pick($a, $b) < $a)\n"
        "{\n    if ($a < $b) {\n        if ($b < $a) {\n"
        "            contract::comparable::transitive($a, $b, $a);\n"
        "            contract::comparable::irreflexive($a);\n        }\n    }\n}\n\n";

    const auto instance_verdict = [&](const std::string &name, const std::string &type) {
        ScopedProject project(name);
        write_file(project.root() / "module.eco", "#[module: \"picked\"]\n#[sources: \"src/*.eco\"]\n");
        write_file(project.root() / "src/pick.eco", pick + type);

        const ProcessResult emitted = project.echoc("prove --emit-obligations obligations");
        INFO(emitted.output);

        const std::string statement = read_text(project.root() / "obligations/statement.core");
        REQUIRE(statement.find("(instance ") != std::string::npos);

        const fs::path checker = fs::path(EchoTests::echoc_binary()).parent_path() / "echo-checker";
        const ProcessResult checked = EchoTests::run_process({ checker.string(), "check" }, EchoTests::k_default_timeout_ms, {}, {}, statement);
        INFO(checked.output);
        REQUIRE(checked.exit_code == 0);

        return checked.output.find("instance 0 proven") != std::string::npos;
    };

    const std::string ordered =
        "struct Rope : contract::comparable<Rope>\n{\n    public int32 $n;\n}\n\n"
        "operator (const Rope& $a) < (const Rope& $b) : bool\n{\n    return $a->n < $b->n;\n}\n\n"
        "function longest(Rope $a, Rope $b) : Rope\n{\n    return pick($a, $b);\n}\n\n"
        "law longest::not_below(Rope $a, Rope $b) => !(longest($a, $b) < $a);\n";

    // a conformer that breaks a law it waived: the generic law is read at nothing there
    const std::string waived =
        "struct Odd : contract::comparable<Odd>\n{\n    public int32 $n;\n\n"
        "    unsafe law transitive 'differing ones are ordered both ways';\n}\n\n"
        "operator (const Odd& $a) < (const Odd& $b) : bool\n{\n    return $a->n != $b->n;\n}\n\n"
        "function either(Odd $a, Odd $b) : Odd\n{\n    return pick($a, $b);\n}\n\n"
        "law either::not_below(Odd $a, Odd $b) => !(either($a, $b) < $a);\n";

    REQUIRE(instance_verdict("instance_taken", ordered));
    REQUIRE_FALSE(instance_verdict("instance_refused", waived));
}

TEST_CASE("a generic law is read at a type holding a string only where each answer hands back what it was handed", "[law_certificates]")
{
    // the type's laws are about handed values: a string below half the address space. the instance takes
    // each parameter handed so, and an answer must hand a handed value back
    const std::string ranked =
        "interface ranked<T>\n{\n    operator (const T& $a) < (const T& $b) : bool;\n\n"
        "    const function lower(const T& $b) : T;\n\n"
        "    law lower_not_above(const T& $a, const T& $b) => !($a < $a->lower($b));\n}\n\n"
        "function floor<T: ranked<T>>(T $a, T $b) : T\n{\n    return $a->lower($b);\n}\n\n"
        "law floor::not_above<T: ranked<T>>(T $a, T $b) => !($a < floor($a, $b))\n"
        "{\n    ranked::lower_not_above($a, $b);\n}\n\n";

    const auto instance_verdict = [&](const std::string &name, const std::string &type) {
        ScopedProject project(name);
        write_file(project.root() / "module.eco", "#[module: \"ranked\"]\n#[sources: \"src/*.eco\"]\n");
        write_file(project.root() / "src/ranked.eco", ranked + type);

        const ProcessResult emitted = project.echoc("prove --emit-obligations obligations");
        INFO(emitted.output);

        const std::string statement = read_text(project.root() / "obligations/statement.core");
        REQUIRE(statement.find("(instance ") != std::string::npos);

        const fs::path checker = fs::path(EchoTests::echoc_binary()).parent_path() / "echo-checker";
        const ProcessResult checked = EchoTests::run_process({ checker.string(), "check" }, EchoTests::k_default_timeout_ms, {}, {}, statement);
        INFO(checked.output);
        REQUIRE(checked.exit_code == 0);

        return checked.output.find("instance 0 proven") != std::string::npos;
    };

    const std::string kept =
        "struct Name : ranked<Name>\n{\n    public string $text;\n\n"
        "    const function lower(const Name& $b) : Name\n    {\n"
        "        if ($b->text->view() < $this->text->view()) {\n            return $b;\n        }\n\n"
        "        return $this;\n    }\n}\n\n"
        "operator (const Name& $a) < (const Name& $b) : bool\n{\n    return $a->text->view() < $b->text->view();\n}\n\n"
        "function lowest(Name $a, Name $b) : Name\n{\n    return floor($a, $b);\n}\n\n"
        "law lowest::not_above(Name $a, Name $b) => !($a < lowest($a, $b));\n";

    // two strings joined may pass half the address space: an answer the type's laws say nothing of
    const std::string outgrown =
        "struct Twice : ranked<Twice>\n{\n    public string $text;\n\n"
        "    const function lower(const Twice& $b) : Twice\n    {\n"
        "        return Twice($this->text->concat($b->text));\n    }\n}\n\n"
        "operator (const Twice& $a) < (const Twice& $b) : bool\n{\n    return $a->text->size() > $b->text->size();\n}\n\n"
        "function lowest(Twice $a, Twice $b) : Twice\n{\n    return floor($a, $b);\n}\n\n"
        "law lowest::not_above(Twice $a, Twice $b) => !($a < lowest($a, $b));\n";

    REQUIRE(instance_verdict("handed_instance_taken", kept));
    REQUIRE_FALSE(instance_verdict("handed_instance_refused", outgrown));
}

TEST_CASE("an invariant's obligation at a type is read from the one at its carriers only where that one holds", "[law_certificates]")
{
    // the corpus pins the verdicts; this pins that the obligation at the type was the instance line taken
    const std::string acc =
        "interface Stepper<S>\n{\n    function step(usize $n) : void;\n    const function width() : usize;\n\n"
        "    law steps(S $s, usize $n) where $n > 0 => law::defined($s->step($n));\n}\n\n"
        "struct Acc<C: Stepper<C>>\n{\n    private C $state;\n    private usize $pending;\n\n"
        "    law below() => $this->pending < 64;\n\n"
        "    public constructor(C $s)\n    {\n        $this->state = $s;\n        $this->pending = 0;\n    }\n\n"
        "    public const function peek() : usize\n    {\n        return $this->pending;\n    }\n\n";

    const std::string tenths =
        "struct Tenths : Stepper<Tenths>\n{\n    public uint8 $x;\n\n"
        "    public function step(usize $n) : void\n    {\n        $this->x = $this->x + ((10 / $n) as uint8);\n    }\n\n"
        "    public const function width() : usize\n    {\n        return 2;\n    }\n}\n\n"
        "function run(uint8 $x, usize $n) : usize\n{\n    $a = Acc<Tenths>(Tenths($x));\n    $a->go($n);\n    return $n;\n}\n";

    // whether the instance line stating the obligation of `go` at `Acc<Tenths>` was taken
    const auto instance_verdict = [&](const std::string &name, const std::string &go) {
        ScopedProject project(name);
        write_file(project.root() / "module.eco", "#[module: \"stepped\"]\n#[sources: \"src/*.eco\"]\n");
        // a law about every type builds the struct at its carrier
        write_file(
            project.root() / "src/acc.eco",
            acc + go + "}\n\nlaw Acc::peek::below<C: Stepper<C>>(Acc<C> $a) => $a->peek() < 64;\n\n" + tenths
        );

        const ProcessResult emitted = project.echoc("prove --emit-obligations obligations");
        INFO(emitted.output);

        const std::string statement = read_text(project.root() / "obligations/statement.core");
        size_t index = 0;
        std::optional<size_t> found;

        for (size_t at = statement.find("(instance \""); at != std::string::npos; at = statement.find("(instance \"", at + 1), index++) {
            if (statement.compare(at, 34, "(instance \"Acc<Tenths>::go::below\"") == 0) {
                found = index;
            }
        }

        REQUIRE(found.has_value());

        const fs::path checker = fs::path(EchoTests::echoc_binary()).parent_path() / "echo-checker";
        const ProcessResult checked = EchoTests::run_process({ checker.string(), "check" }, EchoTests::k_default_timeout_ms, {}, {}, statement);
        INFO(checked.output);
        REQUIRE(checked.exit_code == 0);

        return checked.output.find("instance " + std::to_string(*found) + " proven") != std::string::npos;
    };

    const std::string kept =
        "    public function go(usize $n) : void\n    {\n"
        "        $this->state->step($n % 8 + 1);\n        $this->pending = ($this->pending + $n) % 64;\n    }\n";

    // at the carriers the width is any number, so the obligation there does not hold: Tenths' own is searched for
    const std::string widthed =
        "    public function go(usize $n) : void\n    {\n"
        "        $this->state->step($n % 8 + 1);\n        $this->pending = $this->state->width();\n    }\n";

    REQUIRE(instance_verdict("obligation_instance_taken", kept));
    REQUIRE_FALSE(instance_verdict("obligation_instance_refused", widthed));
}
