#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "Parser/ManifestParser.h"
#include "Parser/ManifestPackage.h"
#include "Compiler/ModuleCache.h"
#include "Compiler/SettledPath.h"
#include "subprocess.h"

// what the module system promises a *project* rather than a compilation: that `echoc run` in a directory
// holding a module.eco needs no arguments, and that a module's compiled identity is a function of its own
// sources and its dependencies' - never of whoever happens to be consuming it.
//
// these are subprocess tests rather than corpus goldens for two reasons the .test format cannot express: the
// working directory is the thing under test in half of them, and a cache key folds in the LLVM version and the
// host triple, so no digest is comparable across machines. Substring assertions on `--explain cache` are, and
// that is what is checked.

namespace fs = std::filesystem;

namespace
{

// the shared process primitives - see subprocess.h
using EchoTests::ProcessResult;
using EchoTests::quoted;
using EchoTests::run_capturing;
using EchoTests::line_starting_with;
using EchoTests::write_file;

// the scratch project, under this suite's own directory
class ScopedProject : public EchoTests::ScopedProject
{
public:
    explicit ScopedProject(const std::string &name) :
        EchoTests::ScopedProject("module_cache", name)
    {};
};


// the hex in `  cachelib  bf2d4bf22f2e09d0  miss` - the miss/hit word is not the key
std::string cache_key(const std::string &line)
{
    std::istringstream fields(line);
    std::string name;
    std::string key;
    fields >> name >> key;
    return key;
}

bool files_are_identical(const fs::path &a, const fs::path &b)
{
    std::error_code ec;
    if (!fs::is_regular_file(a, ec) || !fs::is_regular_file(b, ec)) {
        return false;
    }

    if (fs::file_size(a, ec) != fs::file_size(b, ec)) {
        return false;
    }

    std::ifstream in_a(a, std::ios::binary);
    std::ifstream in_b(b, std::ios::binary);

    std::ostringstream bytes_a;
    std::ostringstream bytes_b;
    bytes_a << in_a.rdbuf();
    bytes_b << in_b.rdbuf();

    return bytes_a.str() == bytes_b.str();
}

// a small library any of these cases can depend on
void write_library(const fs::path &directory, const std::string &module_name)
{
    write_file(directory / "module.eco",
        "#[module: \"" + module_name + "\"]\n"
        "#[version: \"0.1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(directory / "src" / "lib.eco",
        "namespace " + module_name + ";\n"
        "\n"
        "public function twice(int32 $n) : int32\n"
        "{\n"
        "    return $n * 2;\n"
        "}\n");
}

// a project that vendors `libhello` and calls into it
void write_vendored(const fs::path &root, const std::string &app_source = "echo libhello::answer();\n")
{
    write_file(root / "module.eco",
        "#[module: \"pkgapp\"]\n"
        "#[version: \"0.1.0\"]\n"
        "#[requires: \"libhello\" { version: \"^1.0\", source: git \"https://example.com/libhello\" }]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(root / "src" / "app.eco", app_source);
    write_file(root / "vendor" / "libhello" / "module.eco",
        "#[module: \"libhello\"]\n"
        "#[version: \"1.0.0\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(root / "vendor" / "libhello" / "src" / "hello.eco",
        "namespace libhello;\n"
        "public function answer() : int32 { return 42; }\n");
}

void write_inline_library(const fs::path &directory, const std::string &module_name)
{
    write_file(directory / "module.eco",
        "#[module: \"" + module_name + "\"]\n"
        "#[version: \"0.1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(directory / "src" / "lib.eco",
        "namespace " + module_name + ";\n"
        "\n"
        "#[inline]\n"
        "public function twice(int32 $n) : int32\n"
        "{\n"
        "    return $n * 2;\n"
        "}\n");
}

void write_coverage_app(const fs::path &directory, const std::string &lib_name)
{
    write_file(directory / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(directory / "app.eco",
        "test doubles\n"
        "{\n"
        "    assert(" + lib_name + "::twice(21) == 42);\n"
        "}\n");
}

std::optional<size_t> coverage_map_counters(const fs::path &map, const std::string &module)
{
    std::ifstream in(map);
    if (!in) {
        return std::nullopt;
    }

    std::stringstream buf;
    buf << in.rdbuf();
    const std::string json = buf.str();

    const std::string needle = "\"name\": \"" + module + "\"";
    const size_t pos = json.find(needle);
    if (pos == std::string::npos) {
        return std::nullopt;
    }

    const size_t counters = json.find("\"counters\": [", pos);
    if (counters == std::string::npos) {
        return std::nullopt;
    }

    const size_t next = json.find("\"name\":", pos + needle.size());
    const size_t end = next == std::string::npos ? json.size() : next;

    size_t n = 0;
    for (size_t p = counters; p < end; ) {
        p = json.find("\"local\":", p);
        if (p == std::string::npos || p >= end) {
            break;
        }

        n += 1;
        p += 8;
    }

    return n;
}

std::optional<size_t> ecocov_module_counts(const fs::path &path, const std::string &module)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }

    char header[160] {};
    in.read(header, sizeof(header));
    if (!in || std::memcmp(header, "ECOCOV", 6) != 0) {
        return std::nullopt;
    }

    uint32_t version = 0;
    uint32_t n_modules = 0;
    std::memcpy(&version, header + 8, sizeof(version));
    std::memcpy(&n_modules, header + 12, sizeof(n_modules));
    if (version != 2) {
        return std::nullopt;
    }

    for (uint32_t i = 0; i < n_modules; i++) {
        uint32_t name_len = 0;
        uint32_t n = 0;
        in.read(reinterpret_cast<char *>(&name_len), sizeof(name_len));
        in.read(reinterpret_cast<char *>(&n), sizeof(n));
        if (!in) {
            return std::nullopt;
        }

        const uint32_t name_bytes = (name_len + 3u) & ~3u;
        std::string name(name_bytes, '\0');
        if (name_bytes > 0) {
            in.read(name.data(), static_cast<std::streamsize>(name_bytes));
            if (!in) {
                return std::nullopt;
            }
        }

        name.resize(name_len);
        in.seekg(static_cast<std::streamoff>(n) * static_cast<std::streamoff>(sizeof(uint32_t)), std::ios::cur);
        if (name == module) {
            return n;
        }
    }

    return std::nullopt;
}

std::optional<size_t> first_ecocov_counts(const fs::path &tests_dir, const std::string &module)
{
    std::error_code ec;
    if (!fs::exists(tests_dir, ec)) {
        return std::nullopt;
    }

    for (const auto &entry : fs::directory_iterator(tests_dir, ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".ecocov") {
            continue;
        }

        if (auto n = ecocov_module_counts(entry.path(), module)) {
            return n;
        }
    }

    return std::nullopt;
}

fs::path first_module_object(const fs::path &directory, const std::string &module)
{
    std::error_code ec;
    if (!fs::exists(directory, ec)) {
        return {};
    }

    for (const auto &entry : fs::directory_iterator(directory, ec)) {
        const fs::path path = entry.path();
        if (path.extension() == ".o" && path.stem().string().rfind(module + "-", 0) == 0) {
            return path;
        }
    }

    return {};
}

bool file_contains(const fs::path &path, std::string_view needle)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }

    std::ostringstream buf;
    buf << in.rdbuf();
    return buf.str().find(needle) != std::string::npos;
}

};

TEST_CASE("a project directory needs no arguments", "[cache][project]")
{
    ScopedProject project("zero_arg");

    write_file(project.root() / "module.eco",
        "#[module: \"greeter\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "src" / "app.eco", "echo 41 + 1;\n");

    SECTION("run discovers the manifest in the working directory")
    {
        const ProcessResult result = project.echoc("run", project.root());

        REQUIRE(result.exit_code == 0);
        REQUIRE(result.output.find("42") != std::string::npos);
    }

    SECTION("build discovers it too, and the binary runs")
    {
        const ProcessResult built = project.echoc("build -o app", project.root());
        REQUIRE(built.exit_code == 0);

        const ProcessResult ran = EchoTests::run_binary(project.root() / "app");
        REQUIRE(ran.exit_code == 0);
        REQUIRE(ran.output.find("42") != std::string::npos);
    }

    SECTION("the entry module is the manifest's own, not a hardcoded name")
    {
        // the manifest calls its module `greeter`, and nothing in it mentions `main`. Requiring
        // `#[module: "main"]` to make a project runnable would put the compiler's internals in every
        // user's manifest
        const ProcessResult result = project.echoc("run --explain cache", project.root());

        REQUIRE(result.exit_code == 0);
        REQUIRE_FALSE(line_starting_with(result.output, "greeter").empty());
        REQUIRE(line_starting_with(result.output, "main").empty());
    }
}

TEST_CASE("a directory with no manifest and no sources says so", "[cache][project]")
{
    ScopedProject project("no_manifest");

    const ProcessResult result = project.echoc("run", project.root());

    REQUIRE(result.exit_code == 1);
    REQUIRE(result.output.find("module.eco") != std::string::npos);
}

TEST_CASE("a cache key is stable, and moves only for what changed", "[cache]")
{
    ScopedProject project("key_stability");

    write_library(project.root() / "lib", "cachelib");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo cachelib::twice(21);\n");

    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult first = project.echoc(args, app_dir);
    REQUIRE(first.exit_code == 0);
    REQUIRE(first.output.find("42") != std::string::npos);

    const std::string lib_before = line_starting_with(first.output, "cachelib");
    const std::string app_before = line_starting_with(first.output, "app");
    const std::string stdlib_before = line_starting_with(first.output, "stdlib");

    REQUIRE_FALSE(lib_before.empty());
    REQUIRE_FALSE(app_before.empty());

    SECTION("the same inputs hash the same way twice")
    {
        const ProcessResult second = project.echoc(args, app_dir);

        REQUIRE(cache_key(line_starting_with(second.output, "cachelib")) == cache_key(lib_before));
        REQUIRE(cache_key(line_starting_with(second.output, "app")) == cache_key(app_before));
        REQUIRE(cache_key(line_starting_with(second.output, "stdlib")) == cache_key(stdlib_before));

        // `run` stores objects now, so a second compile of the same library is a hit
        REQUIRE(line_starting_with(second.output, "cachelib").find("hit") != std::string::npos);
        REQUIRE(line_starting_with(second.output, "stdlib").find("hit") != std::string::npos);
    }

    SECTION("editing a body only the library's object reads moves its key and nothing else")
    {
        write_file(project.root() / "lib" / "src" / "lib.eco",
            "namespace cachelib;\n"
            "\n"
            "public function twice(int32 $n) : int32\n"
            "{\n"
            "    int32 $twice = $n + $n;\n"
            "\n"
            "    return $twice;\n"
            "}\n");

        const ProcessResult after = project.echoc(args, app_dir);
        INFO(after.output);
        REQUIRE(after.output.find("42") != std::string::npos);

        REQUIRE(cache_key(line_starting_with(after.output, "cachelib")) != cache_key(lib_before));

        // a dependent folds the library's interface, which a non-generic body is not part of - lines
        // added inside it included
        REQUIRE(cache_key(line_starting_with(after.output, "app")) == cache_key(app_before));

        // and nothing below it in the order is disturbed
        REQUIRE(cache_key(line_starting_with(after.output, "stdlib")) == cache_key(stdlib_before));
    }

    SECTION("editing the library's interface moves its key and its dependent's, but not the stdlib's")
    {
        write_file(project.root() / "lib" / "src" / "lib.eco",
            "namespace cachelib;\n"
            "\n"
            "public function twice(int32 $n, int32 $by = 2) : int32\n"
            "{\n"
            "    return $n * $by;\n"
            "}\n");

        const ProcessResult after = project.echoc(args, app_dir);
        INFO(after.output);
        REQUIRE(after.output.find("42") != std::string::npos);

        REQUIRE(cache_key(line_starting_with(after.output, "cachelib")) != cache_key(lib_before));

        // transitively, without a second graph walk: a dependency contributes its interface
        REQUIRE(cache_key(line_starting_with(after.output, "app")) != cache_key(app_before));
        REQUIRE(line_starting_with(after.output, "app").find("miss") != std::string::npos);

        REQUIRE(cache_key(line_starting_with(after.output, "stdlib")) == cache_key(stdlib_before));
    }

    SECTION("editing the application does not move the library's key")
    {
        write_file(project.root() / "app" / "app.eco", "echo cachelib::twice(50);\n");

        const ProcessResult after = project.echoc(args, app_dir);

        REQUIRE(cache_key(line_starting_with(after.output, "cachelib")) == cache_key(lib_before));
        REQUIRE(cache_key(line_starting_with(after.output, "app")) != cache_key(app_before));
    }

    SECTION("debug and release are different builds of the same source")
    {
        const ProcessResult debug = project.echoc(args + " --debug", app_dir);
        const ProcessResult release = project.echoc(args + " --release", app_dir);

        REQUIRE_FALSE(line_starting_with(debug.output, "cachelib").empty());
        REQUIRE(line_starting_with(debug.output, "cachelib")
            != line_starting_with(release.output, "cachelib"));
    }

    SECTION("two subtargets are different builds of the same source")
    {
        // the mirror of the section above, and it exists for the same reason: `--target-cpu` changes
        // the instructions in every module that has a loop, so a key that ignored it would serve one
        // subtarget's object to the other - unsound rather than merely ineffective.
        //
        // `generic` against `native` and not against the baseline: the baseline *is* what an unflagged
        // build resolves to, so comparing against it would pass with the CPU folded in and pass just as
        // happily with it left out
        const ProcessResult generic = project.echoc(args + " --target-cpu=generic", app_dir);
        const ProcessResult native = project.echoc(args + " --target-cpu=native", app_dir);

        REQUIRE_FALSE(line_starting_with(generic.output, "cachelib").empty());
        REQUIRE(line_starting_with(generic.output, "cachelib")
            != line_starting_with(native.output, "cachelib"));

        // and the feature string is a second input, not a spelling of the first
        const ProcessResult featured =
            project.echoc(args + " --target-cpu=generic --target-features=+crc", app_dir);

        REQUIRE(line_starting_with(featured.output, "cachelib")
            != line_starting_with(generic.output, "cachelib"));
    }

    SECTION("stripping the type tags is a different build of the same source")
    {
        // `--no-tbaa` drops every `!tbaa` codegen would have planted, so a tagged object served to an
        // untagged build is the one differential the flag exists for coming back with the wrong answer
        const ProcessResult untagged = project.echoc(args + " --no-tbaa", app_dir);

        REQUIRE(untagged.exit_code == 0);
        REQUIRE(cache_key(line_starting_with(untagged.output, "cachelib")) != cache_key(lib_before));
        REQUIRE(cache_key(line_starting_with(untagged.output, "stdlib")) != cache_key(stdlib_before));
    }

    SECTION("a miss names the file that changed rather than reporting a digest")
    {
        // the record is written by a build, so there is nothing to compare against on the very first run -
        // which is itself the correct answer, and why an unexplainable miss prints no reason at all
        const std::string line = line_starting_with(first.output, "cachelib");
        REQUIRE(line.find("miss") != std::string::npos);
    }

#if !defined(_WIN32)
    SECTION("profiling is a different object, and an unprofiled rebuild is not")
    {
        // `--profile` implies `-g` and `--track-allocations`, so the comparison holds those
        // constant. the extra fold is the flag itself, and it is **only when the flag is on**
        const std::string matched = args
            + " --release --optimize module --track-allocations -g";
        const ProcessResult unprofiled = project.echoc(matched, app_dir);
        REQUIRE(unprofiled.exit_code == 0);
        const std::string lib_plain = line_starting_with(unprofiled.output, "cachelib");
        const std::string stdlib_plain = line_starting_with(unprofiled.output, "stdlib");
        REQUIRE_FALSE(lib_plain.empty());

        const ProcessResult again = project.echoc(matched, app_dir);
        REQUIRE(cache_key(line_starting_with(again.output, "cachelib")) == cache_key(lib_plain));
        REQUIRE(line_starting_with(again.output, "cachelib").find("hit") != std::string::npos);

        const ProcessResult profiled = project.echoc(args + " --profile --release", app_dir);
        REQUIRE(profiled.exit_code == 0);
        const std::string lib_profiled = line_starting_with(profiled.output, "cachelib");
        REQUIRE(cache_key(lib_profiled) != cache_key(lib_plain));
        REQUIRE(cache_key(line_starting_with(profiled.output, "stdlib")) != cache_key(stdlib_plain));

        const ProcessResult calls = project.echoc(args + " --profile-calls --release", app_dir);
        REQUIRE(calls.exit_code == 0);
        REQUIRE(cache_key(line_starting_with(calls.output, "cachelib")) != cache_key(lib_profiled));
    }
#endif
}

// **the invariant the whole module cache rests on.** A module's emitted code has to be a function of its own
// source: generic instantiations and other compiler-generated definitions are emitted into the unit that
// *references* them, so a consumer cannot cause a definition to appear in the library's object.
//
// if this fails, caching is unsound rather than merely ineffective - the object stored for one application
// would be the wrong object for the next.
//
// **written once and asked twice**, because the answer has to be the same with the baseline pipeline off.
// It was not: `GlobalDCE` inside that pipeline was the only thing dropping the shared definitions a consumer
// had caused to be emitted here, so the invariant held on an ordinary build and broke under `--optimize
// none` - which `-g` implies, which is how it was found. That discard is part of the object writer now
TEST_CASE("every partition of a multi-file build verifies, and names only what it holds", "[cache][partition]")
{
    // ECO_VERIFY_PARTITIONS=1 verifies each piece and stops when a body names a global its partition
    // did not collect. two files on each side, so both the library and the entry unit are split, with
    // an inline helper, a generic and a static reached across files
    ScopedProject project("partition_verify");

    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"parts\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "lib" / "src" / "a.eco",
        "namespace parts;\n"
        "\n"
        "public struct Holder<T>\n"
        "{\n"
        "    T $value;\n"
        "\n"
        "    function get() : T\n"
        "    {\n"
        "        return $this->value;\n"
        "    }\n"
        "}\n"
        "\n"
        "#[inline]\n"
        "public function hot(int32 $n) : int32 { return $n + 1; }\n"
        "\n"
        "public function base() : int32 { return hot(counter::$start); }\n");

    write_file(project.root() / "lib" / "src" / "b.eco",
        "namespace parts;\n"
        "\n"
        "public struct counter\n"
        "{\n"
        "    public static int32 $start = 40;\n"
        "}\n"
        "\n"
        "public function total() : int32 { return Holder<int32>(base())->get() + hot(0); }\n");

    write_file(project.root() / "app" / "module.eco",
        "#[module: \"partsapp\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "app" / "src" / "main.eco", "echo helper();\necho word();\n");

    write_file(project.root() / "app" / "src" / "helper.eco",
        "function helper() : int32 { return parts::total(); }\n"
        "\n"
        "function word() : string { return parts::Holder<string>('ok')->get(); }\n");

    for (const std::string flags : { "", " -g" }) {
        INFO("flags:" << flags);

        const ProcessResult built = project.echoc(
            "build -o out" + flags + " --build-dir " + quoted(project.root() / ("cache" + std::to_string(flags.size()))),
            project.root() / "app",
            { { "ECO_VERIFY_PARTITIONS", "1" } });

        INFO(built.output);
        REQUIRE(built.exit_code == 0);

        const ProcessResult ran = EchoTests::run_binary(project.root() / "app" / "out");
        REQUIRE(ran.exit_code == 0);
        REQUIRE(ran.output.find("42") != std::string::npos);
        REQUIRE(ran.output.find("ok") != std::string::npos);
    }
}

static void check_consumer_independence(const std::string &suite, const std::string &extra_flags)
{
    ScopedProject project(suite);

    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"shared\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    // a generic and an `#[inline]` beside an ordinary function, so all three placements are exercised
    write_file(project.root() / "lib" / "src" / "lib.eco",
        "namespace shared;\n"
        "\n"
        "public struct Holder<T>\n"
        "{\n"
        "    T $value;\n"
        "\n"
        "    function get() : T\n"
        "    {\n"
        "        return $this->value;\n"
        "    }\n"
        "}\n"
        "\n"
        "#[inline]\n"
        "public function hot(int32 $n) : int32 { return $n + 1; }\n"
        "\n"
        "public function plain(int32 $n) : int32 { return $n * 2; }\n"
        "\n"
        "public const usize PAGE = 4096;\n"
        "\n"
        // an owning struct whose teardown is a synthesized body rather than a written destructor. it is
        // built into the module that declares the *type* - here the library - so the question this asks is
        // whether a consumer tearing one down can put a definition in the library's object. it must not:
        // the body is emitted into every unit that references it, with linkonce_odr linkage
        "public struct Journal\n"
        "{\n"
        "    private array<int32> $entries;\n"
        "\n"
        "    constructor()\n"
        "    {\n"
        "        $this->entries = array<int32>();\n"
        "    }\n"
        "\n"
        "    function add(int32 $v) : void { $this->entries->push($v); }\n"
        "\n"
        "    const function count() : usize { return $this->entries->count(); }\n"
        "}\n"
        "\n"
        // and the library tears one down itself, so its own object legitimately holds a copy either way
        "public function journal_of(int32 $v) : usize\n"
        "{\n"
        "    Journal $j = Journal();\n"
        "    $j->add($v);\n"
        "    return $j->count();\n"
        "}\n");

    // two applications that use the library differently: one instantiates the generic over int32 and calls
    // the inline function, the other instantiates over a type *it* declares and calls only the plain one
    //
    // both also read the library's compile-time constant, which is the shape that would break this in a way
    // the generic does not: a constant is expanded into a *clone* of its value, and cloning it into the
    // declaring module's arena rather than the consuming one would put a node the application emits into the
    // library's collection - so the library's object would grow a copy per consumer
    // one of them tears the library's owning struct down and the other only calls through it, which is the
    // asymmetry that would show up as a definition appearing in the library's object for one build and not
    // the other
    write_file(project.root() / "app_a" / "app.eco",
        "shared::Holder<int32> $h = shared::Holder<int32>(7);\n"
        "echo $h->get();\n"
        "echo shared::hot(1);\n"
        "usize $page = shared::PAGE;\n"
        "echo $page;\n"
        "shared::Journal $j = shared::Journal();\n"
        "$j->add(2);\n"
        "echo $j->count();\n");

    write_file(project.root() / "app_b" / "app.eco",
        "struct Local { int32 $x; }\n"
        "operator (const Local& $a) == (const Local& $b) : bool { return $a->x == $b->x; }\n"
        "shared::Holder<Local> $h = shared::Holder<Local>(Local(3));\n"
        "echo $h->get()->x;\n"
        "echo shared::plain(4);\n"
        "usize $half = shared::PAGE / 2;\n"
        "echo $half;\n"
        "echo shared::journal_of(5);\n"
        // **and a stdlib generic instantiated over a type only this application declares.** This is the
        // sharp half: `map<Local, int32>`'s seat, find and slot hash are t_odr_shared bodies that call
        // `hash::of(Local&)` and `operator ==(Local&, Local&)`, which nothing but app_b defines - so a
        // copy of one landing in the *stdlib's* object makes that object unusable by every other program
        // that is served it. The library above cannot show this: its own object holds nothing that
        // reaches back into a consumer
        "map<Local, int32> $m;\n"
        "$m[Local(6)] = 6;\n"
        "echo $m[Local(6)];\n");

    // a namespace is a file-level statement, so the hash overload cannot share app.eco
    write_file(project.root() / "app_b" / "hash.eco",
        "namespace hash;\n"
        "public function of(const Local& $k) : uint64 { return 3; }\n");

    const fs::path manifest = project.root() / "lib" / "module.eco";
    const fs::path cache_a = project.root() / "cache_a";
    const fs::path cache_b = project.root() / "cache_b";

    const auto build = [&](const std::string &app, const fs::path &cache, const std::string &sources) {
        return project.echoc(
            "build " + extra_flags + " -o out -m " + quoted(manifest) + " --build-dir " + quoted(cache)
                + " " + sources,
            project.root() / app);
    };

    const ProcessResult a = build("app_a", cache_a, "app.eco");
    const ProcessResult b = build("app_b", cache_b, "app.eco hash.eco");

    REQUIRE(a.exit_code == 0);
    REQUIRE(b.exit_code == 0);

    // both programs must actually run, or "the objects agree" would be a statement about two broken builds
    const ProcessResult ran_a = EchoTests::run_binary(project.root() / "app_a" / "out");
    const ProcessResult ran_b = EchoTests::run_binary(project.root() / "app_b" / "out");

    REQUIRE(ran_a.exit_code == 0);
    REQUIRE(ran_b.exit_code == 0);
    REQUIRE(ran_a.output.find("7") != std::string::npos);
    REQUIRE(ran_b.output.find("3") != std::string::npos);

    // the library's key must be identical, because none of its own inputs differ between the two builds
    const std::string key_a = line_starting_with(
        project.echoc("build " + extra_flags + " -o out -m " + quoted(manifest) + " --build-dir "
            + quoted(cache_a) + " --explain cache app.eco", project.root() / "app_a").output, "shared");

    const std::string key_b = line_starting_with(
        project.echoc("build " + extra_flags + " -o out -m " + quoted(manifest) + " --build-dir "
            + quoted(cache_b) + " --explain cache app.eco hash.eco", project.root() / "app_b").output,
        "shared");

    REQUIRE_FALSE(key_a.empty());
    REQUIRE(key_a == key_b);

    // **and the objects those keys name must be byte-identical.**
    //
    // This is the half that would catch a regression the key cannot: the key is computed from source, so it
    // agrees by construction, while the object is what codegen actually produced. If a consumer can influence
    // the library's object, these differ while the keys match - and the cache would hand app_b the object
    // built for app_a.
    std::vector<fs::path> objects_a;
    for (const auto &entry : fs::recursive_directory_iterator(cache_a)) {
        if (entry.path().extension() == ".o") {
            objects_a.push_back(entry.path());
        }
    }

    // the library was compiled fresh into both stores, so there is something to compare
    REQUIRE_FALSE(objects_a.empty());

    for (const fs::path &object : objects_a) {
        const fs::path counterpart = cache_b / fs::relative(object, cache_a);

        INFO("library object: " << fs::relative(object, cache_a).string());
        REQUIRE(files_are_identical(object, counterpart));
    }
}

TEST_CASE("a library's object does not depend on which application consumes it", "[cache][odr]")
{
    check_consumer_independence("consumer_independence", "");
}

// the same claim with the baseline pipeline off, which is the build a `-g` session gets. Before the
// unreferenced-definition discard moved into the object writer, app_b's `Holder<Local>` survived into the
// *library's* object here and the two stores held two different files under one key
TEST_CASE("a library's object does not depend on its consumer with the pipeline off", "[cache][odr]")
{
    check_consumer_independence("consumer_independence_noopt", "--optimize none");
}

TEST_CASE("a library's object does not depend on how many emit workers ran", "[cache][odr]")
{
    // ECO_JOBS=1 stays in the driver's LLVMContext; several jobs snapshot bitcode and parse it into a
    // worker's own. the object is a function of the IR, so the two stores must agree byte for byte -
    // otherwise the cache would hand a serial build the object a parallel one wrote, or the reverse
    ScopedProject project("emit_jobs");

    write_library(project.root() / "lib", "shared");

    write_file(project.root() / "app" / "app.eco", "echo shared::twice(21);\n");

    const fs::path manifest = project.root() / "lib" / "module.eco";

    const auto build = [&](
        const std::string &jobs,
        const fs::path &cache
    ) {
        return project.echoc(
            "build -o out -m " + quoted(manifest) + " --build-dir " + quoted(cache) + " app.eco",
            project.root() / "app",
            { { "ECO_JOBS", jobs } });
    };

    const fs::path serial_dir = project.root() / "cache_serial";
    const fs::path parallel_dir = project.root() / "cache_parallel";

    const ProcessResult serial = build("1", serial_dir);
    const ProcessResult parallel = build("8", parallel_dir);

    REQUIRE(serial.exit_code == 0);
    REQUIRE(parallel.exit_code == 0);

    const ProcessResult ran_serial = EchoTests::run_binary(project.root() / "app" / "out");
    REQUIRE(ran_serial.exit_code == 0);
    REQUIRE(ran_serial.output.find("42") != std::string::npos);

    std::vector<fs::path> serial_objects;
    for (const auto &entry : fs::recursive_directory_iterator(serial_dir)) {
        if (entry.path().extension() == ".o") {
            serial_objects.push_back(entry.path());
        }
    }

    REQUIRE_FALSE(serial_objects.empty());

    for (const fs::path &object : serial_objects) {
        const fs::path counterpart = parallel_dir / fs::relative(object, serial_dir);

        INFO("object: " << fs::relative(object, serial_dir).string());
        REQUIRE(files_are_identical(object, counterpart));
    }
}

TEST_CASE("a stored object is reused, and a changed source is not", "[cache][store]")
{
    ScopedProject project("store");

    write_library(project.root() / "lib", "storelib");
    write_file(project.root() / "app" / "app.eco", "echo storelib::twice(21);\n");

    const fs::path app_dir = project.root() / "app";
    // a flag may sit either side of the filename: Compiler::parse_command_line recognises a positional
    // at any position. The parser this replaced declared sources "remaining", so a flag written after one
    // was read as another source file and reported as a missing one
    const std::string flags =
        "build -o out -m " + quoted(project.root() / "lib")
        + " --build-dir " + quoted(project.build_dir()) + " --explain cache";

    const std::string args = flags + " app.eco";

    const ProcessResult cold = project.echoc(args, app_dir);
    REQUIRE(cold.exit_code == 0);
    REQUIRE(line_starting_with(cold.output, "storelib").find("miss") != std::string::npos);

    // the artifact and its record, both under the module's own directory in the store
    fs::path stored_object;
    for (const auto &entry : fs::recursive_directory_iterator(project.build_dir())) {
        if (entry.path().extension() == ".o" && entry.path().filename().string().rfind("storelib", 0) == 0) {
            stored_object = entry.path();
        }
    }

    REQUIRE_FALSE(stored_object.empty());

    SECTION("a second build reuses it")
    {
        const ProcessResult warm = project.echoc(args, app_dir);

        REQUIRE(warm.exit_code == 0);
        REQUIRE(line_starting_with(warm.output, "storelib").find("hit") != std::string::npos);

        // and the program still works, which is the only thing a reused object is for
        const ProcessResult ran = EchoTests::run_binary(app_dir / "out");
        REQUIRE(ran.exit_code == 0);
        REQUIRE(ran.output.find("42") != std::string::npos);
    }

    SECTION("the entry module is never reused, and says so rather than reporting a changed input")
    {
        // `app` here is loose sources rather than a manifest, so it is not even a candidate; the case that
        // matters is a *project* whose own manifest is the program. It must miss every time, and the reason
        // has to read as "this is the program" rather than as a file having changed
        ScopedProject inner("store_entry");
        write_file(inner.root() / "module.eco", "#[module: \"selfprog\"]\n#[sources: \"*.eco\"]\n");
        write_file(inner.root() / "app.eco", "echo 1;\n");

        const std::string inner_args =
            "build -o out --build-dir " + quoted(inner.build_dir()) + " --explain cache";

        inner.echoc(inner_args, inner.root());

        // an edit, so the program stamp has nothing to answer for and the cache plan is what speaks
        write_file(inner.root() / "app.eco", "echo 2;\n");

        const ProcessResult second = inner.echoc(inner_args, inner.root());

        const std::string line = line_starting_with(second.output, "selfprog");
        REQUIRE(line.find("miss") != std::string::npos);
        REQUIRE(line.find("never cached") != std::string::npos);
    }

    SECTION("editing the library invalidates it and names the file")
    {
        write_file(project.root() / "lib" / "src" / "lib.eco",
            "namespace storelib;\n"
            "\n"
            "public function twice(int32 $n) : int32\n"
            "{\n"
            "    return $n + $n;\n"
            "}\n");

        const ProcessResult after = project.echoc(args, app_dir);

        REQUIRE(after.exit_code == 0);

        const std::string line = line_starting_with(after.output, "storelib");
        REQUIRE(line.find("miss") != std::string::npos);
        REQUIRE(line.find("lib.eco") != std::string::npos);

        // the old artifact is left alone rather than overwritten - the key is in the filename, so two builds
        // of two revisions coexist and switching back is a hit
        std::error_code ec;
        REQUIRE(fs::is_regular_file(stored_object, ec));
    }

    SECTION("an optimized build reuses nothing, because it is whole-program")
    {
        const ProcessResult optimized = project.echoc(flags + " --optimize whole app.eco", app_dir);

        REQUIRE(optimized.exit_code == 0);
        REQUIRE(optimized.output.find("bypassed") != std::string::npos);
        REQUIRE(line_starting_with(optimized.output, "storelib").find("miss") != std::string::npos);
    }

    SECTION("an unwritable store is not an error")
    {
#if defined(_WIN32)
        SKIP("std::filesystem permissions do not make a directory unwritable for its owner on Windows");
#endif
        // a read-only library directory, a toolchain installed system-wide, a full disk. A cache is an
        // optimization, so the only correct answer is to compile the module and not keep the result - failing
        // the build over a missed optimization would make the cache a liability
        ScopedProject inner("store_readonly");
        write_library(inner.root() / "lib", "rolib");
        write_file(inner.root() / "app" / "app.eco", "echo rolib::twice(21);\n");

        std::error_code ec;
        fs::permissions(inner.root() / "lib", fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace, ec);

        // no --build-dir, so the default store is `ecobuild` inside that unwritable directory
        const ProcessResult result = inner.echoc(
            "build -o out -m " + quoted(inner.root() / "lib") + " --explain cache app.eco",
            inner.root() / "app");

        // permissions restored before any assertion, so a failure cannot leave an undeletable directory behind
        fs::permissions(inner.root() / "lib", fs::perms::owner_all, fs::perm_options::replace, ec);

        REQUIRE(result.exit_code == 0);

        const std::string line = line_starting_with(result.output, "rolib");
        REQUIRE(line.find("miss") != std::string::npos);
        REQUIRE(line.find("not writable") != std::string::npos);

        // and the program is still there and still correct
        const ProcessResult ran = EchoTests::run_binary(inner.root() / "app" / "out");
        REQUIRE(ran.exit_code == 0);
        REQUIRE(ran.output.find("42") != std::string::npos);
    }

    SECTION("the standard library does not cache into the compiler's own tree")
    {
        // the stdlib manifest lives wherever this compiler was built from, which is nobody's project. Writing
        // there means every user's build scribbles in the toolchain, and against an installed compiler that
        // directory is read-only - so the build would fail rather than merely not cache
        ScopedProject inner("store_stdlib_home");
        write_file(inner.root() / "app.eco", "echo 1;\n");

        const ProcessResult result = inner.echoc(
            "build -o out --explain cache app.eco", inner.root());

        REQUIRE(result.exit_code == 0);
        REQUIRE_FALSE(line_starting_with(result.output, "stdlib").empty());

        // STDLIB_SOURCE_DIR is the compiler's own source tree, and nothing may appear in it
        std::error_code ec;
        REQUIRE_FALSE(fs::exists(fs::path(STDLIB_SOURCE_DIR) / "ecobuild", ec));
    }

    SECTION("a deleted artifact is rebuilt rather than fatal")
    {
        std::error_code ec;
        fs::remove(stored_object, ec);

        const ProcessResult after = project.echoc(args, app_dir);

        REQUIRE(after.exit_code == 0);
        REQUIRE(line_starting_with(after.output, "storelib").find("miss") != std::string::npos);

        const ProcessResult ran = EchoTests::run_binary(app_dir / "out");
        REQUIRE(ran.output.find("42") != std::string::npos);
    }

    SECTION("an empty artifact is rebuilt rather than linked")
    {
        std::ofstream(stored_object, std::ios::binary | std::ios::trunc);

        const ProcessResult after = project.echoc(args, app_dir);

        INFO(after.output);
        REQUIRE(after.exit_code == 0);
        REQUIRE(line_starting_with(after.output, "storelib").find("miss") != std::string::npos);

        const ProcessResult ran = EchoTests::run_binary(app_dir / "out");
        REQUIRE(ran.output.find("42") != std::string::npos);

        std::error_code ec;
        REQUIRE(fs::file_size(stored_object, ec) > 0);
        REQUIRE_FALSE(ec);

        for (const auto &entry : fs::recursive_directory_iterator(project.build_dir())) {
            REQUIRE(entry.path().filename().string().find(".tmp-") == std::string::npos);
        }
    }
}

TEST_CASE("a vendor path change alone does not change a module's key", "[cache][packages]")
{
    // paths are folded as basenames, so copying a vendored tree to another directory must not
    // perturb the hex. swapping the *content* of vendor/libhello would, and that is the point
    auto hex_of = [](const std::string &output, const std::string &module) {
        const std::string line = line_starting_with(output, module);
        std::istringstream fields(line);
        std::string name;
        std::string hex;
        fields >> name >> hex;
        return hex;
    };

    ScopedProject first("vendor_here");
    write_vendored(first.root());

    const ProcessResult a = first.echoc("build -o app --explain cache");
    REQUIRE(a.exit_code == 0);
    INFO(a.output);

    const std::string hello_a = hex_of(a.output, "libhello");
    const std::string app_a = hex_of(a.output, "pkgapp");
    REQUIRE_FALSE(hello_a.empty());
    REQUIRE_FALSE(app_a.empty());

    ScopedProject second("vendor_elsewhere");
    write_vendored(second.root());

    const ProcessResult b = second.echoc("build -o app --explain cache");
    REQUIRE(b.exit_code == 0);
    INFO(b.output);

    REQUIRE(hex_of(b.output, "libhello") == hello_a);
    REQUIRE(hex_of(b.output, "pkgapp") == app_a);
}

TEST_CASE("a vendored copy elsewhere shares a store, and its miss names what moved", "[cache][packages]")
{
    // two projects vendoring the same package, built into one store. The key folds file names and never
    // directories, so the second copy is a hit; and when it is not, the reason must be the one that moved
    // the key, never "'module.eco' is new" for a manifest that only lives somewhere else
    ScopedProject first("vendor_store_first");
    write_vendored(first.root());

    const std::string args = "build -o app --explain cache --build-dir " + quoted(first.build_dir());

    const ProcessResult a = first.echoc(args);
    REQUIRE(a.exit_code == 0);
    INFO(a.output);

    SECTION("an identical copy at another path is a hit")
    {
        ScopedProject second("vendor_store_second");
        write_vendored(second.root());

        const ProcessResult b = second.echoc(args);
        REQUIRE(b.exit_code == 0);
        INFO(b.output);

        REQUIRE(line_starting_with(b.output, "libhello").find("hit") != std::string::npos);
    }

    SECTION("a copy whose consumer declares an extension misses, and says so")
    {
        ScopedProject second("vendor_store_conversion");
        write_vendored(second.root(),
            "struct Tag { int32 $n; }\n"
            "extension Tag\n"
            "{\n"
            "    #[implicit]\n"
            "    static function from(int32 $n) : Tag { return Tag($n); }\n"
            "}\n"
            "echo libhello::answer();\n");

        const ProcessResult b = second.echoc(args);
        REQUIRE(b.exit_code == 0);
        INFO(b.output);

        const std::string line = line_starting_with(b.output, "libhello");
        REQUIRE(line.find("miss") != std::string::npos);
        REQUIRE(line.find("'app.eco'") != std::string::npos);
        REQUIRE(line.find("extension") != std::string::npos);
    }
}

TEST_CASE("an interface edit misses the module's dependents and nothing parsed beside them", "[cache]")
{
    // otherlib is parsed ahead of cachelib and is no dependency of it, so cachelib cannot reach it and
    // nothing otherlib declares is in cachelib's key. midlib depends on otherlib and misses, saying why
    ScopedProject project("preceding_module");

    write_library(project.root() / "other", "otherlib");
    write_library(project.root() / "lib", "cachelib");
    write_file(project.root() / "mid" / "module.eco",
        "#[module: \"midlib\"]\n"
        "#[depends: \"../other\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "mid" / "src" / "lib.eco",
        "namespace midlib;\n"
        "\n"
        "public function four(int32 $n) : int32\n"
        "{\n"
        "    return otherlib::twice(otherlib::twice($n));\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../other\"]\n"
        "#[depends: \"../mid\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo cachelib::twice(midlib::four(1));\n");

    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult first = project.echoc(args, app_dir);
    REQUIRE(first.exit_code == 0);
    INFO(first.output);

    // one more public declaration changes what otherlib's dependents can see
    write_file(project.root() / "other" / "src" / "lib.eco",
        "namespace otherlib;\n"
        "\n"
        "public function twice(int32 $n) : int32\n"
        "{\n"
        "    return $n * 2;\n"
        "}\n"
        "\n"
        "public function thrice(int32 $n) : int32\n"
        "{\n"
        "    return $n * 3;\n"
        "}\n");

    const ProcessResult after = project.echoc(args, app_dir);
    REQUIRE(after.exit_code == 0);
    INFO(after.output);

    REQUIRE(after.output.find("\n8\n") != std::string::npos);
    REQUIRE(line_starting_with(after.output, "cachelib").find("hit") != std::string::npos);

    const std::string line = line_starting_with(after.output, "midlib");
    REQUIRE(line.find("miss") != std::string::npos);
    REQUIRE(line.find("the interface of its dependency 'otherlib' changed") != std::string::npos);
}

TEST_CASE("an interface edit misses a dependent that reaches it through another", "[cache]")
{
    // app declares only midlib, and reaches otherlib through it. app's key folds midlib's outward
    // digest, so that digest has to carry otherlib's
    ScopedProject project("transitive_interface");

    write_library(project.root() / "other", "otherlib");
    write_file(project.root() / "mid" / "module.eco",
        "#[module: \"midlib\"]\n"
        "#[depends: \"../other\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "mid" / "src" / "lib.eco",
        "namespace midlib;\n"
        "\n"
        "public function four(int32 $n) : int32\n"
        "{\n"
        "    return otherlib::twice(otherlib::twice($n));\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../mid\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo otherlib::twice(midlib::four(1));\n");

    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult first = project.echoc(args, app_dir);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    write_file(project.root() / "other" / "src" / "lib.eco",
        "namespace otherlib;\n"
        "\n"
        "public function twice(int32 $n) : int32\n"
        "{\n"
        "    return $n * 2;\n"
        "}\n"
        "\n"
        "public function thrice(int32 $n) : int32\n"
        "{\n"
        "    return $n * 3;\n"
        "}\n");

    const ProcessResult after = project.echoc(args, app_dir);
    INFO(after.output);
    REQUIRE(after.exit_code == 0);
    REQUIRE(after.output.find("\n8\n") != std::string::npos);
    REQUIRE(line_starting_with(after.output, "midlib").find("miss") != std::string::npos);
    REQUIRE(line_starting_with(after.output, "app").find("miss") != std::string::npos);
}

TEST_CASE("a module cannot name a module it does not depend on", "[cache]")
{
    // cachelib is parsed after otherlib in this program. that it could once name otherlib anyway was
    // what put every earlier module in its key
    ScopedProject project("undeclared_reach");

    write_library(project.root() / "other", "otherlib");
    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"cachelib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "lib" / "src" / "lib.eco",
        "namespace cachelib;\n"
        "\n"
        "public function twice(int32 $n) : int32\n"
        "{\n"
        "    return otherlib::twice($n);\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../other\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo cachelib::twice(1);\n");

    const ProcessResult run = project.echoc(
        "run --build-dir " + quoted(project.build_dir()), project.root() / "app");
    INFO(run.output);

    REQUIRE(run.exit_code != 0);
    REQUIRE(run.output.find(
        "is declared in the module 'otherlib', which the module 'cachelib' does not depend on")
        != std::string::npos);
}

// both modules add to one namespace's overload set. lib does not depend on other, so other's exact
// match is no candidate for lib's call - lib's object is the same with or without other beside it
TEST_CASE("an unreachable module's overload neither competes nor hides", "[cache]")
{
    ScopedProject project("unreachable_overload");

    write_file(project.root() / "other" / "module.eco",
        "#[module: \"otherlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "other" / "src" / "lib.eco",
        "namespace shared;\n"
        "\n"
        "public function pick(int32 $x) : string\n"
        "{\n"
        "    return 'other';\n"
        "}\n");
    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"cachelib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "lib" / "src" / "lib.eco",
        "namespace shared;\n"
        "\n"
        "public function pick(int64 $x) : string\n"
        "{\n"
        "    return 'lib';\n"
        "}\n"
        "\n"
        "public function run() : string\n"
        "{\n"
        "    int32 $n = 5;\n"
        "    return pick($n);\n"
        "}\n");

    const auto write_app = [&](const std::string &depends) {
        const std::string manifest = "#[module: \"app\"]\n" + depends + "#[sources: \"*.eco\"]\n";
        write_file(project.root() / "app" / "module.eco", manifest);
        write_file(project.root() / "app" / "app.eco", "echo shared::run();\n");
    };

    // other parsed first, so it is registered when lib's call is resolved
    write_app("#[depends: \"../other\"]\n#[depends: \"../lib\"]\n");
    const ProcessResult beside = project.echoc(
        "run --build-dir " + quoted(project.build_dir() / "beside"), project.root() / "app");
    INFO(beside.output);
    REQUIRE(beside.exit_code == 0);
    REQUIRE(beside.output == "lib\n");

    write_app("#[depends: \"../lib\"]\n");
    const ProcessResult alone = project.echoc(
        "run --build-dir " + quoted(project.build_dir() / "alone"), project.root() / "app");
    INFO(alone.output);
    REQUIRE(alone.exit_code == 0);
    REQUIRE(alone.output == "lib\n");
}

TEST_CASE("resolve_package_dir does not pick an ancestor vendor/", "[cache][packages]")
{
    ScopedProject project("walk_bound");
    const fs::path app = project.root() / "app";
    const fs::path ancestor_vendor = project.root() / "vendor";
    fs::create_directories(app);
    fs::create_directories(ancestor_vendor);
    // the stop: an ancestor `module.eco` is a project, not a package. without it the
    // bounded walk would keep climbing and could hit an unrelated vendor/ on the machine
    write_file(project.root() / "module.eco", "#[module: \"walk_bound\"]\n");

    const fs::path got = Parser::resolve_package_dir(app, {});
    REQUIRE(got == Compiler::canonical_or_absolute(app / "vendor"));
    REQUIRE(got != Compiler::canonical_or_absolute(ancestor_vendor));
}

TEST_CASE("resolve_package_dir from inside a vendored package is the vendor dir", "[cache][packages]")
{
    ScopedProject project("inside_vendor");
    const fs::path pkg = project.root() / "vendor" / "libhello";
    fs::create_directories(pkg);

    const fs::path got = Parser::resolve_package_dir(pkg, {});
    REQUIRE(got == Compiler::canonical_or_absolute(project.root() / "vendor"));
}

TEST_CASE("resolve_package_dir from a vendor-prefixed package is still vendor/", "[cache][packages]")
{
    ScopedProject project("inside_prefixed");
    const fs::path pkg = project.root() / "vendor" / "echolang" / "libhello";
    fs::create_directories(pkg);

    const fs::path got = Parser::resolve_package_dir(pkg, {});
    REQUIRE(got == Compiler::canonical_or_absolute(project.root() / "vendor"));
}

TEST_CASE("a package name may be a vendor prefix", "[cache][packages]")
{
    REQUIRE(Parser::package_name_is_usable("libcurl"));
    REQUIRE(Parser::package_name_is_usable("echolang/libcurl"));
    REQUIRE(Parser::package_name_is_usable("github.com/echolang/libcurl"));
    REQUIRE_FALSE(Parser::package_name_is_usable("../escape"));
    REQUIRE_FALSE(Parser::package_name_is_usable("foo/../bar"));
    REQUIRE_FALSE(Parser::package_name_is_usable("foo//bar"));
    REQUIRE_FALSE(Parser::package_name_is_usable("/abs"));
    REQUIRE_FALSE(Parser::package_name_is_usable("foo/"));
    REQUIRE_FALSE(Parser::package_name_is_usable("foo\\bar"));

    std::string too_deep = "a";
    for (int i = 1; i < Parser::k_max_package_name_depth; i++) {
        too_deep += "/a";
    }
    REQUIRE(Parser::package_name_is_usable(too_deep));
    REQUIRE_FALSE(Parser::package_name_is_usable(too_deep + "/a"));
}

TEST_CASE("a prefixed #[requires:] resolves under vendor/<prefix>/", "[cache][packages]")
{
    ScopedProject project("prefixed_require");

    write_file(project.root() / "module.eco",
        "#[module: \"prefapp\"]\n"
        "#[requires: \"echolang/libhello\" { version: \"^1.0\", source: git \"https://example.com/libhello\" }]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "src" / "app.eco", "echo libhello::answer();\n");
    write_file(project.root() / "vendor" / "echolang" / "libhello" / "module.eco",
        "#[module: \"libhello\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "vendor" / "echolang" / "libhello" / "src" / "hello.eco",
        "namespace libhello;\n"
        "public function answer() : int32 { return 42; }\n");

    const ProcessResult ran = project.echoc("run");
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output.find("42") != std::string::npos);
}

TEST_CASE("`--package-dir` overrides the vendor search", "[cache][packages]")
{
    ScopedProject project("package_dir_override");

    write_file(project.root() / "module.eco",
        "#[module: \"overapp\"]\n"
        "#[requires: \"libhello\" { version: \"^1.0\", source: git \"https://example.com/libhello\" }]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "src" / "app.eco", "echo libhello::answer();\n");
    write_file(project.root() / "pkgs" / "libhello" / "module.eco",
        "#[module: \"libhello\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "pkgs" / "libhello" / "src" / "hello.eco",
        "namespace libhello;\n"
        "public function answer() : int32 { return 42; }\n");

    const ProcessResult missing = project.echoc("run");
    REQUIRE(missing.exit_code != 0);
    REQUIRE(missing.output.find("not in 'vendor/'") != std::string::npos);

    const ProcessResult missing_override = project.echoc("run --package-dir missing_pkgs");
    REQUIRE(missing_override.exit_code != 0);
    REQUIRE(missing_override.output.find("not in 'vendor/'") != std::string::npos);
    REQUIRE(missing_override.output.find("path dependency") == std::string::npos);

    const ProcessResult found = project.echoc("run --package-dir pkgs");
    INFO(found.output);
    REQUIRE(found.exit_code == 0);
    REQUIRE(found.output.find("42") != std::string::npos);
}

TEST_CASE("changing an embedded file moves the module key", "[cache][embed]")
{
    ScopedProject project("embed_asset");

    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"embedlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "lib" / "src" / "lib.eco",
        "namespace embedlib;\n"
        "\n"
        "public function banner() : string\n"
        "{\n"
        "    return std::embed::text(\"n.txt\");\n"
        "}\n");
    write_file(project.root() / "lib" / "src" / "n.txt", "one\n");

    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo embedlib::banner();\n");

    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult first = project.echoc(args, app_dir);
    REQUIRE(first.exit_code == 0);
    INFO(first.output);

    // the first compile discovers the embed and writes the sidecar; the next key then
    // folds n.txt, so it is a different hex from the sources-only first key
    const ProcessResult warmed = project.echoc(args, app_dir);
    REQUIRE(warmed.exit_code == 0);
    INFO(warmed.output);

    const std::string lib_before = line_starting_with(warmed.output, "embedlib");
    REQUIRE_FALSE(lib_before.empty());

    const ProcessResult hit = project.echoc(args, app_dir);
    REQUIRE(hit.exit_code == 0);
    REQUIRE(cache_key(line_starting_with(hit.output, "embedlib")) == cache_key(lib_before));
    REQUIRE(line_starting_with(hit.output, "embedlib").find("hit") != std::string::npos);

    write_file(project.root() / "lib" / "src" / "n.txt", "two\n");

    const ProcessResult after = project.echoc(args, app_dir);
    REQUIRE(after.exit_code == 0);
    INFO(after.output);
    REQUIRE(cache_key(line_starting_with(after.output, "embedlib")) != cache_key(lib_before));
    REQUIRE(after.output.find("n.txt") != std::string::npos);
}

TEST_CASE("an embed sidecar is per configuration, so a later compile cannot clobber another", "[cache][embed]")
{
    ScopedProject project("embed_sidecar_identity");

    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"embedlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "lib" / "src" / "lib.eco",
        "namespace embedlib;\n"
        "\n"
        "public function banner() : string\n"
        "{\n"
        "    #[if: extra]\n"
        "    return std::embed::text(\"n.txt\");\n"
        "    #[else]\n"
        "    return \"none\";\n"
        "    #[end]\n"
        "}\n");
    write_file(project.root() / "lib" / "src" / "n.txt", "one\n");

    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo embedlib::banner();\n");

    const std::string extra = "run --define extra --explain cache --build-dir " + quoted(project.build_dir());
    const std::string plain = "run --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult first = project.echoc(extra, app_dir);
    REQUIRE(first.exit_code == 0);
    INFO(first.output);

    const ProcessResult warmed = project.echoc(extra, app_dir);
    REQUIRE(warmed.exit_code == 0);
    INFO(warmed.output);
    REQUIRE(warmed.output.find("one") != std::string::npos);

    const std::string extra_before = line_starting_with(warmed.output, "embedlib");
    REQUIRE_FALSE(extra_before.empty());

    // a compile that embeds nothing used to truncate `{name}.embed-inputs`; changing n.txt
    // then hit the sources-only extra object with the old bytes
    const ProcessResult without = project.echoc(plain, app_dir);
    REQUIRE(without.exit_code == 0);
    INFO(without.output);
    REQUIRE(without.output.find("none") != std::string::npos);

    write_file(project.root() / "lib" / "src" / "n.txt", "two\n");

    const ProcessResult after = project.echoc(extra, app_dir);
    REQUIRE(after.exit_code == 0);
    INFO(after.output);
    REQUIRE(cache_key(line_starting_with(after.output, "embedlib")) != cache_key(extra_before));
    REQUIRE(after.output.find("two") != std::string::npos);
    REQUIRE(after.output.find("n.txt") != std::string::npos);
}

TEST_CASE("echoc test reuses a library object the way run does", "[cache]")
{
    ScopedProject project("test_reuses_library");

    write_library(project.root() / "lib", "cachelib");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco",
        "echo cachelib::twice(21);\n"
        "\n"
        "test doubles\n"
        "{\n"
        "    assert(cachelib::twice(21) == 42);\n"
        "}\n");

    const std::string cache = " --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult ran = project.echoc("run" + cache, app_dir);
    REQUIRE(ran.exit_code == 0);
    INFO(ran.output);
    REQUIRE(ran.output.find("42") != std::string::npos);
    REQUIRE(ran.output.find("bypassed") == std::string::npos);

    const std::string lib_before = line_starting_with(ran.output, "cachelib");
    REQUIRE_FALSE(lib_before.empty());

    const ProcessResult tested = project.echoc("test" + cache, app_dir);
    REQUIRE(tested.exit_code == 0);
    INFO(tested.output);
    REQUIRE(tested.output.find("doubles") != std::string::npos);
    REQUIRE(tested.output.find("bypassed") == std::string::npos);
    REQUIRE(cache_key(line_starting_with(tested.output, "cachelib")) == cache_key(lib_before));
    REQUIRE(line_starting_with(tested.output, "cachelib").find("hit") != std::string::npos);
}

// `run` drops a module's laws in the token filter and `test --prove` parses them, while both store the object under
// one key. That is sound only because a law is never emitted, so the object has to come out byte for byte
// the same either way. Two cold stores, so each side really compiled it
TEST_CASE("a library's object does not depend on whether its laws were parsed", "[cache][odr]")
{
    ScopedProject project("laws_parsed_or_not");

    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"lawlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "lib" / "src" / "lib.eco",
        "namespace lawlib;\n"
        "\n"
        "public function twice(int32 $n) : int32\n"
        "{\n"
        "    return $n * 2;\n"
        "}\n"
        "\n"
        "law doubles(int32 $n) where $n < 1000, $n > -1000 => twice($n) == $n + $n;\n"
        "\n"
        "public interface ranked\n"
        "{\n"
        "    const function rank() : int32;\n"
        "\n"
        "    law stable(const Self& $a) => $a->rank() == $a->rank();\n"
        "}\n"
        "\n"
        "public struct Level : ranked\n"
        "{\n"
        "    public int32 $value;\n"
        "\n"
        "    const function rank() : int32 { return $this->value; }\n"
        "\n"
        "    law stable { }\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco",
        "echo lawlib::twice(21);\n"
        "\n"
        "test doubles\n"
        "{\n"
        "    assert(lawlib::twice(21) == 42);\n"
        "}\n");

    const fs::path app_dir = project.root() / "app";
    const fs::path ran_store = project.root() / "cache_run";
    const fs::path tested_store = project.root() / "cache_test";

    const ProcessResult ran = project.echoc("run --explain cache --build-dir " + quoted(ran_store), app_dir);
    REQUIRE(ran.exit_code == 0);
    INFO(ran.output);
    REQUIRE(ran.output.find("42") != std::string::npos);

    const ProcessResult tested = project.echoc("test --prove --explain cache --build-dir " + quoted(tested_store), app_dir);
    REQUIRE(tested.exit_code == 0);
    INFO(tested.output);
    REQUIRE(cache_key(line_starting_with(tested.output, "lawlib"))
        == cache_key(line_starting_with(ran.output, "lawlib")));

    // the library's and the standard library's, both of which carry laws. the app compiled its tests under
    // `test` and so is a different object under a different key
    size_t compared = 0;

    for (const char *module : { "lawlib", "stdlib" }) {
        for (const auto &entry : fs::directory_iterator(ran_store / module)) {
            if (entry.path().extension() != ".o") {
                continue;
            }

            const fs::path counterpart = tested_store / module / entry.path().filename();

            INFO("object: " << module << "/" << entry.path().filename().string());
            REQUIRE(fs::exists(counterpart));
            REQUIRE(files_are_identical(entry.path(), counterpart));
            compared++;
        }
    }

    REQUIRE(compared >= 2);
}

TEST_CASE("coverage without stdlib leaves the stdlib key alone", "[cache][coverage]")
{
    ScopedProject project("coverage_stdlib_key");

    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"cachelib\"]\n"
        "#[version: \"0.1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "lib" / "src" / "lib.eco",
        "namespace cachelib;\n"
        "\n"
        "public function names() : map<string, string>\n"
        "{\n"
        "    map<string, string> $m = [];\n"
        "    $m->set('a', 'b');\n"
        "    return $m;\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco",
        "test doubles\n"
        "{\n"
        "    assert(cachelib::names()->has('a'));\n"
        "}\n");

    const std::string cache = " --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult plain = project.echoc("test" + cache, app_dir);
    REQUIRE(plain.exit_code == 0);
    const std::string stdlib_before = line_starting_with(plain.output, "stdlib");
    REQUIRE_FALSE(stdlib_before.empty());

    const ProcessResult covered = project.echoc("test --coverage" + cache, app_dir);
    REQUIRE(covered.exit_code == 0);
    INFO(covered.output);
    REQUIRE(cache_key(line_starting_with(covered.output, "stdlib")) == cache_key(stdlib_before));
    REQUIRE(cache_key(line_starting_with(covered.output, "cachelib"))
        != cache_key(line_starting_with(plain.output, "cachelib")));

    const fs::path stdlib_object = first_module_object(project.build_dir() / "stdlib", "stdlib");
    REQUIRE_FALSE(stdlib_object.empty());
    REQUIRE_FALSE(file_contains(stdlib_object, "__eco_cov_init"));

    const ProcessResult after = project.echoc("test" + cache, app_dir);
    INFO(after.output);
    REQUIRE(after.exit_code == 0);
    REQUIRE(cache_key(line_starting_with(after.output, "stdlib")) == cache_key(stdlib_before));
    REQUIRE(line_starting_with(after.output, "stdlib").find("hit") != std::string::npos);
}

TEST_CASE("a second coverage run reuses an instrumented library", "[cache][coverage]")
{
    ScopedProject project("coverage_reuses_library");

    write_library(project.root() / "lib", "cachelib");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco",
        "test doubles\n"
        "{\n"
        "    assert(cachelib::twice(21) == 42);\n"
        "}\n");

    const std::string cache = " --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult first = project.echoc("test --coverage" + cache, app_dir);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);
    REQUIRE(first.output.find("coverage") != std::string::npos);

    const std::string lib_before = line_starting_with(first.output, "cachelib");
    REQUIRE_FALSE(lib_before.empty());

    const fs::path map = project.build_dir() / "coverage" / "map.json";
    const auto first_n = coverage_map_counters(map, "cachelib");
    REQUIRE(first_n.has_value());

    const ProcessResult second = project.echoc("test --coverage" + cache, app_dir);
    REQUIRE(second.exit_code == 0);
    INFO(second.output);
    REQUIRE(second.output.find("bypassed") == std::string::npos);
    REQUIRE(cache_key(line_starting_with(second.output, "cachelib")) == cache_key(lib_before));
    REQUIRE(line_starting_with(second.output, "cachelib").find("hit") != std::string::npos);
    REQUIRE(second.output.find("coverage") != std::string::npos);
    REQUIRE(coverage_map_counters(map, "cachelib") == first_n);
}

TEST_CASE("coverage of an inline library body does not hang", "[cache][coverage]")
{
    ScopedProject project("coverage_inline_odr");

    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"inlinelib\"]\n"
        "#[version: \"0.1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "lib" / "src" / "lib.eco",
        "namespace inlinelib;\n"
        "\n"
        "#[inline]\n"
        "public function twice(int32 $n) : int32\n"
        "{\n"
        "    return $n * 2;\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco",
        "test doubles\n"
        "{\n"
        "    assert(inlinelib::twice(21) == 42);\n"
        "}\n");

    const ProcessResult covered = project.echoc(
        "test --coverage --timeout 5000 --build-dir " + quoted(project.build_dir()),
        project.root() / "app");
    INFO(covered.output);
    REQUIRE(covered.exit_code == 0);
    REQUIRE(covered.output.find("coverage") != std::string::npos);
}

TEST_CASE("coverage map files are relative to the module directory", "[cache][coverage]")
{
    ScopedProject project("coverage_relative_paths");

    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: test] {\n"
        "    #[sources: \"tests/*.eco\"]\n"
        "}\n");
    write_file(project.root() / "app" / "src" / "util.eco",
        "function product(int32 $n) : int32\n"
        "{\n"
        "    return $n * 2;\n"
        "}\n");
    write_file(project.root() / "app" / "tests" / "util.eco",
        "function helper(int32 $n) : int32\n"
        "{\n"
        "    return $n + 1;\n"
        "}\n");
    write_file(project.root() / "app" / "src" / "app.eco",
        "test doubles\n"
        "{\n"
        "    assert(product(21) == 42);\n"
        "}\n");

    const ProcessResult covered = project.echoc(
        "test --coverage --build-dir " + quoted(project.build_dir()),
        project.root() / "app");
    REQUIRE(covered.exit_code == 0);
    INFO(covered.output);

    const fs::path map = project.build_dir() / "coverage" / "map.json";
    REQUIRE(fs::exists(map));
    std::ifstream in(map);
    std::stringstream buf;
    buf << in.rdbuf();
    const std::string json = buf.str();
    INFO(json);

    REQUIRE(json.find("\"v\": 2") != std::string::npos);
    REQUIRE(json.find("src/util.eco") != std::string::npos);
    REQUIRE(json.find("tests/util.eco") == std::string::npos);
}

TEST_CASE("coverage of an inline library keeps the map on a hit", "[cache][coverage]")
{
    ScopedProject project("coverage_inline_map_hit");

    write_inline_library(project.root() / "lib", "cachelib");
    write_coverage_app(project.root() / "app", "cachelib");

    const std::string cache = " --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";
    const fs::path map = project.build_dir() / "coverage" / "map.json";
    const fs::path tests = project.build_dir() / "coverage" / "tests";

    const ProcessResult first = project.echoc("test --coverage" + cache, app_dir);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    const auto first_n = coverage_map_counters(map, "cachelib");
    REQUIRE(first_n.has_value());
    REQUIRE(*first_n > 0);
    REQUIRE(first_ecocov_counts(tests, "cachelib") == first_n);

    const ProcessResult second = project.echoc("test --coverage" + cache, app_dir);
    INFO(second.output);
    REQUIRE(second.exit_code == 0);
    REQUIRE(line_starting_with(second.output, "cachelib").find("hit") != std::string::npos);
    REQUIRE(coverage_map_counters(map, "cachelib") == first_n);
    REQUIRE(first_ecocov_counts(tests, "cachelib") == first_n);
}

TEST_CASE("coverage map survives deleting the consumer coverage dir", "[cache][coverage]")
{
    ScopedProject project("coverage_map_beside_object");

    write_inline_library(project.root() / "lib", "cachelib");
    write_coverage_app(project.root() / "app", "cachelib");

    const std::string cache = " --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";
    const fs::path map = project.build_dir() / "coverage" / "map.json";
    const fs::path tests = project.build_dir() / "coverage" / "tests";

    const ProcessResult first = project.echoc("test --coverage" + cache, app_dir);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    const auto first_n = coverage_map_counters(map, "cachelib");
    REQUIRE(first_n.has_value());
    REQUIRE(*first_n > 0);

    const fs::path lib_object = first_module_object(project.build_dir() / "cachelib", "cachelib");
    REQUIRE_FALSE(lib_object.empty());
    REQUIRE(fs::exists(lib_object.parent_path() / (lib_object.stem().string() + ".covmap.json")));

    fs::remove_all(project.build_dir() / "coverage");
    fs::remove_all(project.build_dir() / "app");

    const ProcessResult second = project.echoc("test --coverage" + cache, app_dir);
    INFO(second.output);
    REQUIRE(second.exit_code == 0);
    REQUIRE(line_starting_with(second.output, "cachelib").find("hit") != std::string::npos);
    REQUIRE(coverage_map_counters(map, "cachelib") == first_n);
    REQUIRE(first_ecocov_counts(tests, "cachelib") == first_n);
}

TEST_CASE("a coverage object without its map is a miss", "[cache][coverage]")
{
    ScopedProject project("coverage_missing_sidecar");

    write_inline_library(project.root() / "lib", "cachelib");
    write_coverage_app(project.root() / "app", "cachelib");

    const std::string cache = " --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult first = project.echoc("test --coverage" + cache, app_dir);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);
    REQUIRE(line_starting_with(first.output, "cachelib").find("miss") != std::string::npos);

    const fs::path lib_object = first_module_object(project.build_dir() / "cachelib", "cachelib");
    REQUIRE_FALSE(lib_object.empty());
    fs::remove(lib_object.parent_path() / (lib_object.stem().string() + ".covmap.json"));

    const ProcessResult second = project.echoc("test --coverage" + cache, app_dir);
    INFO(second.output);
    REQUIRE(second.exit_code == 0);
    REQUIRE(line_starting_with(second.output, "cachelib").find("miss") != std::string::npos);
}

TEST_CASE("a coverage object with a corrupt map is a miss", "[cache][coverage]")
{
    ScopedProject project("coverage_corrupt_sidecar");

    write_inline_library(project.root() / "lib", "cachelib");
    write_coverage_app(project.root() / "app", "cachelib");

    const std::string cache = " --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";
    const fs::path map = project.build_dir() / "coverage" / "map.json";

    const ProcessResult first = project.echoc("test --coverage" + cache, app_dir);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    const auto first_n = coverage_map_counters(map, "cachelib");
    REQUIRE(first_n.has_value());

    const fs::path lib_object = first_module_object(project.build_dir() / "cachelib", "cachelib");
    REQUIRE_FALSE(lib_object.empty());
    write_file(lib_object.parent_path() / (lib_object.stem().string() + ".covmap.json"), "{not json\n");

    const ProcessResult second = project.echoc("test --coverage" + cache, app_dir);
    INFO(second.output);
    REQUIRE(second.exit_code == 0);
    REQUIRE(line_starting_with(second.output, "cachelib").find("miss") != std::string::npos);
    REQUIRE(coverage_map_counters(map, "cachelib") == first_n);
}

// an instance over a type sees what an extension gave it from any module, and an instance is emitted
// into whichever module references it - so an extension file is in every user module's key
TEST_CASE("a sibling extension is in every user module's key", "[cache]")
{
    ScopedProject project("sibling_conversion");

    write_file(project.root() / "errlib" / "module.eco",
        "#[module: \"errlib\"]\n"
        "#[version: \"0.1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "errlib" / "src" / "lib.eco",
        "public enum Low\n"
        "{\n"
        "    case gone;\n"
        "}\n"
        "\n"
        "public enum High\n"
        "{\n"
        "    case notFound(string $what);\n"
        "}\n"
        "\n"
        "public function low() : result<int32, Low>\n"
        "{\n"
        "    return .error(.gone);\n"
        "}\n");

    write_file(project.root() / "convertlib" / "module.eco",
        "#[module: \"convertlib\"]\n"
        "#[version: \"0.1.0\"]\n"
        "#[depends: \"../errlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "convertlib" / "src" / "conv.eco",
        "extension High\n"
        "{\n"
        "    #[implicit]\n"
        "    public static function from(Low $e) : High\n"
        "    {\n"
        "        return .notFound('the record');\n"
        "    }\n"
        "}\n");
    write_file(project.root() / "convertlib" / "src" / "extra.eco",
        "public function dummy() : int32\n"
        "{\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "public function high() : result<int32, High>\n"
        "{\n"
        "    int32 $v = try low();\n"
        "    return .ok($v);\n"
        "}\n");

    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../errlib\"]\n"
        "#[depends: \"../convertlib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo high()->failed();\n");

    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());
    const fs::path app_dir = project.root() / "app";

    const ProcessResult first = project.echoc(args, app_dir);
    REQUIRE(first.exit_code == 0);
    INFO(first.output);

    const std::string err_before = line_starting_with(first.output, "errlib");
    const std::string conv_before = line_starting_with(first.output, "convertlib");
    const std::string stdlib_before = line_starting_with(first.output, "stdlib");

    REQUIRE_FALSE(err_before.empty());
    REQUIRE_FALSE(conv_before.empty());

    SECTION("editing the sibling's extension moves errlib, not the stdlib")
    {
        write_file(project.root() / "convertlib" / "src" / "conv.eco",
            "extension High\n"
            "{\n"
            "    #[implicit]\n"
            "    public static function from(Low $e) : High\n"
            "    {\n"
            "        return .notFound('elsewhere');\n"
            "    }\n"
            "}\n");

        const ProcessResult after = project.echoc(args, app_dir);
        REQUIRE(after.exit_code == 0);
        INFO(after.output);

        REQUIRE(cache_key(line_starting_with(after.output, "errlib")) != cache_key(err_before));
        REQUIRE(cache_key(line_starting_with(after.output, "stdlib")) == cache_key(stdlib_before));

        // none of errlib's own files changed, so the reason has to be the sibling's, by name - not a
        // compiler change, which is what a record of files alone would call it
        const std::string line = line_starting_with(after.output, "errlib");
        REQUIRE(line.find("'conv.eco'") != std::string::npos);
        REQUIRE(line.find("extension") != std::string::npos);
    }

    SECTION("editing a file of the sibling with no extension does not move errlib")
    {
        write_file(project.root() / "convertlib" / "src" / "extra.eco",
            "public function dummy() : int32\n"
            "{\n"
            "    return 1;\n"
            "}\n"
            "\n"
            "public function high() : result<int32, High>\n"
            "{\n"
            "    int32 $v = try low();\n"
            "    return .ok($v);\n"
            "}\n");

        const ProcessResult after = project.echoc(args, app_dir);
        REQUIRE(after.exit_code == 0);
        INFO(after.output);

        REQUIRE(cache_key(line_starting_with(after.output, "errlib")) == cache_key(err_before));
        REQUIRE(cache_key(line_starting_with(after.output, "convertlib")) != cache_key(conv_before));
    }

    SECTION("editing the application does not move errlib")
    {
        write_file(project.root() / "app" / "app.eco", "echo high()->failed();\necho dummy();\n");

        const ProcessResult after = project.echoc(args, app_dir);
        REQUIRE(after.exit_code == 0);
        INFO(after.output);

        REQUIRE(cache_key(line_starting_with(after.output, "errlib")) == cache_key(err_before));
    }
}

TEST_CASE("only what can declare an extension puts a source in the extension set", "[cache]")
{
    using Compiler::source_declares_an_extension;

    SECTION("a declaration counts, however it is spelled")
    {
        REQUIRE(source_declares_an_extension("extension nexus::Problem\n{\n}\n"));
        REQUIRE(source_declares_an_extension("public extension Money { }"));
        REQUIRE(source_declares_an_extension("namespace a;\n\n    extension\n    Box<int32> {}"));
        REQUIRE(source_declares_an_extension("} extension ::app::Thing {"));
        REQUIRE(source_declares_an_extension("/* closed */ extension Foo {"));
    }

    SECTION("a conversion a type declares itself does not: whoever converts reaches the type's module")
    {
        REQUIRE_FALSE(source_declares_an_extension("struct X {\n    #[implicit]\n    static function from(int32 $v) : X;\n}"));
    }

    SECTION("the identifier extension elsewhere does not")
    {
        REQUIRE_FALSE(source_declares_an_extension("$q->send($to, $extension: 'pdf');"));
        REQUIRE_FALSE(source_declares_an_extension("string $key = \"{$tag}.{$d->extension}\";"));
        REQUIRE_FALSE(source_declares_an_extension("$ext = Pictures::extension($type);"));
        REQUIRE_FALSE(source_declares_an_extension("return .error(.extension('app', $detail));"));
        REQUIRE_FALSE(source_declares_an_extension("public static function extension(const string& $type) : string"));
        REQUIRE_FALSE(source_declares_an_extension("public const string $extension;"));
        REQUIRE_FALSE(source_declares_an_extension("// an extension is a short word after the last dot\n"));
        REQUIRE_FALSE(source_declares_an_extension("/**\n * every extension of the app\n */\n"));
        REQUIRE_FALSE(source_declares_an_extension(" * The CRM itself, as an extension: its providers\n"));
        REQUIRE_FALSE(source_declares_an_extension("nothing to see"));
    }
}
