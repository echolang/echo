#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "Compiler/CodegenTarget.h"
#include "Compiler/HostTool.h"
#include "subprocess.h"

// what `#[target:]` promises: that a module can hold several programs, that only the one being built runs,
// and that everything else in the module is shared by all of them.
//
// subprocess tests rather than corpus goldens because the corpus cannot express any of this. Every `.test`
// case appends its own `.eco` file as a positional and a `-o` beside it, so the harness always takes the
// "loose sources become the main module" branch - and a target is by definition a thing a *manifest*
// declares. The manifest *refusals* are goldens, under tests_eco/errors/, since those only need a bad
// module.eco reached with `-m`.

namespace fs = std::filesystem;

namespace
{

using EchoTests::ProcessResult;
using EchoTests::write_file;

class ScopedProject : public EchoTests::ScopedProject
{
public:
    explicit ScopedProject(const std::string &name) :
        EchoTests::ScopedProject("build_targets", name)
    {};
};

fs::path default_lib(const fs::path &dir, const std::string &stem = "greeter")
{
    return dir / Compiler::CodegenTarget{}.library_file_name(stem);
}

// PE export table vs ELF/Mach-O dynsym. llvm-nm --extern-only on a Windows .dll
// with no COFF symbol table prints "no symbols" and exits 0
ProcessResult exported_symbols(const fs::path &lib)
{
#if defined(_WIN32)
    return EchoTests::run_process({ "llvm-readobj", "--coff-exports", lib.string() });
#else
    return EchoTests::run_process(
        { "llvm-nm", "--extern-only", "--defined-only", lib.string() }
    );
#endif
}

bool has_export(const std::string &listing, const std::string &name)
{
#if defined(_WIN32)
    // llvm-readobj prints `Name: bump`. a substring `bump` would also hit a
    // scratch path that happens to contain the word
    return listing.find("Name: " + name) != std::string::npos;
#else
    std::istringstream in(listing);
    std::string line;
    while (std::getline(in, line)) {
        const auto pos = line.find_last_of(" \t");
        std::string sym = pos == std::string::npos ? line : line.substr(pos + 1);
        if (sym == name || sym == "_" + name) {
            return true;
        }
    }

    return false;
#endif
}

// a project with two programs over one shared function. **the two entries print different things**, which
// is the whole assertion this suite exists for: before targets, `main` was the concatenation of every file
// root of the module, so a second entry file would have run inside the first program rather than beside it
void write_two_target_project(const ScopedProject &project)
{
    write_file(project.root() / "module.eco",
        "#[module: \"twotarget\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"clock\", entry: \"src/clock_main.eco\" }]\n"
        "#[target: exe { name: \"serve\", entry: \"src/serve_main.eco\" }]\n");

    write_file(project.root() / "src/shared.eco",
        "function banner(string $who) : void\n"
        "{\n"
        "    echo($who);\n"
        "}\n");

    write_file(project.root() / "src/clock_main.eco", "banner(\"CLOCK\");\n");
    write_file(project.root() / "src/serve_main.eco", "banner(\"SERVE\");\n");
}

void write_lib_only(const ScopedProject &project, const std::string &source)
{
    write_file(project.root() / "module.eco",
        "#[module: \"onlylib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: lib { name: \"greeter\" }]\n");
    write_file(project.root() / "src/lib.eco", source);
}

void require_lib_exports(const std::string &case_name, const std::string &echoc_args)
{
    ScopedProject project(case_name);
    write_lib_only(project,
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult built = project.echoc(echoc_args);
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const fs::path lib = default_lib(project.root() / "ecobuild");
    REQUIRE(EchoTests::file_exists(lib));

    const ProcessResult nm = exported_symbols(lib);
    INFO(nm.output);
    if (nm.exit_code != 0) {
        SKIP("no tool to list dynamic exports");
    }

    REQUIRE(has_export(nm.output, "add"));
    REQUIRE_FALSE(has_export(nm.output, "__eco_abort"));
}

void write_exe_and_lib(const ScopedProject &project)
{
    write_file(project.root() / "module.eco",
        "#[module: \"both\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n"
        "#[target: lib { name: \"greeter\" }]\n");
    write_file(project.root() / "src/main.eco", "echo 1;\n");
    write_file(project.root() / "src/lib.eco",
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");
}

};

TEST_CASE("a build with no target named builds every one the manifest declares", "[targets]")
{
    ScopedProject project("builds_every_target");
    write_two_target_project(project);

    const ProcessResult built = project.echoc("build");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    REQUIRE(EchoTests::file_exists(project.root() / "ecobuild/clock"));
    REQUIRE(EchoTests::file_exists(project.root() / "ecobuild/serve"));
}

// **a dump of the declarations is an answer, not a build.** tools ask for it - a generator in a
// `before_build` hook once per build - and none of them wants the program it describes compiled,
// optimized and linked a second time on the way out
TEST_CASE("printing the declarations builds nothing", "[targets]")
{
    ScopedProject project("decls_only");
    write_two_target_project(project);

    const ProcessResult dumped = project.echoc("build -p decls");
    INFO(dumped.output);

    REQUIRE(dumped.exit_code == 0);
    REQUIRE(dumped.output.find("\"modules\"") != std::string::npos);
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "ecobuild/clock"));
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "ecobuild/serve"));
}

TEST_CASE("each target runs its own entry file and nothing of the other's", "[targets]")
{
    ScopedProject project("entries_do_not_mix");
    write_two_target_project(project);

    REQUIRE(project.echoc("build").exit_code == 0);

    const ProcessResult clock = EchoTests::run_binary(project.root() / "ecobuild/clock");
    const ProcessResult serve = EchoTests::run_binary(project.root() / "ecobuild/serve");

    INFO("clock: " << clock.output << "\nserve: " << serve.output);

    // the shared function reached both, and neither ran the other's top level
    REQUIRE(clock.output.find("CLOCK") != std::string::npos);
    REQUIRE(clock.output.find("SERVE") == std::string::npos);
    REQUIRE(serve.output.find("SERVE") != std::string::npos);
    REQUIRE(serve.output.find("CLOCK") == std::string::npos);
}

TEST_CASE("`--target` builds the one named and leaves the others alone", "[targets]")
{
    ScopedProject project("one_target_only");
    write_two_target_project(project);

    const ProcessResult built = project.echoc("build --target clock");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    REQUIRE(EchoTests::file_exists(project.root() / "ecobuild/clock"));
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "ecobuild/serve"));
}

TEST_CASE("`-o` overrides where one target's binary goes", "[targets]")
{
    ScopedProject project("output_override");
    write_two_target_project(project);

    const ProcessResult built = project.echoc("build --target clock -o elsewhere");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    REQUIRE(EchoTests::file_exists(project.root() / "elsewhere"));
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "ecobuild/clock"));
}

TEST_CASE("one path cannot name several binaries", "[targets]")
{
    ScopedProject project("output_for_several");
    write_two_target_project(project);

    const ProcessResult built = project.echoc("build -o everything");
    INFO(built.output);

    REQUIRE(built.exit_code != 0);
    REQUIRE(built.output.find("names one file") != std::string::npos);
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "everything"));
}

TEST_CASE("run takes exactly one program, and says which there were", "[targets]")
{
    ScopedProject project("run_needs_one");
    write_two_target_project(project);

    const ProcessResult ran = project.echoc("run");
    INFO(ran.output);

    REQUIRE(ran.exit_code != 0);
    REQUIRE(ran.output.find("clock") != std::string::npos);
    REQUIRE(ran.output.find("serve") != std::string::npos);

    const ProcessResult named = project.echoc("run --target serve");
    INFO(named.output);
    REQUIRE(named.exit_code == 0);
    REQUIRE(named.output.find("SERVE") != std::string::npos);
    REQUIRE(named.output.find("CLOCK") == std::string::npos);
}

TEST_CASE("running one target after the other runs the one that was named", "[targets]")
{
    ScopedProject project("run_alternates");
    write_two_target_project(project);

    // both name one object file, and `run` keeps the binary it linked last
    for (const char *name : { "clock", "serve", "clock", "serve", "serve" }) {
        const bool clock = std::string(name) == "clock";
        const ProcessResult ran = project.echoc(std::string("run --target ") + name);

        INFO(name << ": " << ran.output);
        REQUIRE(ran.exit_code == 0);
        REQUIRE((ran.output.find("CLOCK") != std::string::npos) == clock);
        REQUIRE((ran.output.find("SERVE") != std::string::npos) == !clock);
    }
}

TEST_CASE("an application lays out a cached library's enum as the library did", "[targets][cache]")
{
    ScopedProject project("cached_enum_layout");

    write_file(project.root() / "lib/module.eco", "#[module: \"lib\"]\n#[sources: \"*.eco\"]\n");
    write_file(project.root() / "lib/body.eco",
        "public enum Body { case none; indirect case list(int8 $s, Body? $rest, int64 $line); }\n"
        "public function lines(const Body& $b) : int64\n"
        "{\n"
        "    return match ($b) { .none => 0 as int64, .list($s, $rest, $line) => $line + others($rest) };\n"
        "}\n"
        "public function others(Body? $b) : int64\n"
        "{\n"
        "    $x = guard $b else { return 0; };\n"
        "    return lines($x);\n"
        "}\n");
    write_file(project.root() / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"lib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");

    // `Body?` is the first thing this unit lays out once the library comes from the cache
    const std::string source =
        "function first(Body? $b) : int8\n"
        "{\n"
        "    $x = guard $b else { return 0; };\n"
        "    return match ($x) { .none => 1 as int8, .list($s, $r, $l) => $s };\n"
        "}\n"
        "Body $b = .list(3, Body::list(4, null, 20), 10);\n"
        "echo lines($b);\n"
        "echo first($b);\n";

    for (const std::string &edit : { std::string(), std::string("echo 5;\n") }) {
        write_file(project.root() / "src/main.eco", source + edit);

        const ProcessResult built = project.echoc("build");
        INFO(built.output);
        REQUIRE(built.exit_code == 0);

        const ProcessResult ran = EchoTests::run_binary(project.root() / "ecobuild/app");
        INFO(ran.output);
        REQUIRE(ran.exit_code == 0);
        REQUIRE(ran.output == (edit.empty() ? "30\n3\n" : "30\n3\n5\n"));
    }
}

TEST_CASE("a target that was never declared is refused with the ones that were", "[targets]")
{
    ScopedProject project("unknown_target");
    write_two_target_project(project);

    const ProcessResult built = project.echoc("build --target nope");
    INFO(built.output);

    REQUIRE(built.exit_code != 0);
    REQUIRE(built.output.find("no target called 'nope'") != std::string::npos);
    REQUIRE(built.output.find("clock, serve") != std::string::npos);
}

TEST_CASE("top level code in a file no target claims is refused", "[targets]")
{
    ScopedProject project("shared_top_level_code");
    write_two_target_project(project);

    // at the root of the *shared* file, which every target compiles and none of them runs
    write_file(project.root() / "src/shared.eco",
        "function banner(string $who) : void\n"
        "{\n"
        "    echo($who);\n"
        "}\n"
        "\n"
        "echo(\"this cannot run\");\n");

    const ProcessResult built = project.echoc("build");
    INFO(built.output);

    REQUIRE(built.exit_code != 0);
    REQUIRE(built.output.find("TopLevelCodeOutsideEntry") != std::string::npos);
    REQUIRE(built.output.find("shared.eco") != std::string::npos);
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "ecobuild/clock"));
}

TEST_CASE("the other target's entry file is not refused for holding its own program", "[targets]")
{
    ScopedProject project("other_entry_is_not_shared");
    write_two_target_project(project);

    const ProcessResult built = project.echoc("build --target clock");
    INFO(built.output);

    // serve_main.eco is top-level code in a file this program does not run, and it is *not* the mistake
    // the case above is - it is the other program. Only a file no target claims is
    REQUIRE(built.exit_code == 0);
    REQUIRE(built.output.find("TopLevelCodeOutsideEntry") == std::string::npos);
}

TEST_CASE("a module with no target is the one program it always was", "[targets]")
{
    ScopedProject project("no_targets_declared");

    write_file(project.root() / "module.eco",
        "#[module: \"plain\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    // two file roots with code in both, which is the shape a target narrows and a target-less module
    // still concatenates - the behaviour every project compiled before targets existed relies on
    write_file(project.root() / "src/a.eco", "echo(\"A\");\n");
    write_file(project.root() / "src/b.eco", "echo(\"B\");\n");

    // and `-o` is still required, now refused where the manifest is known rather than by the parser
    const ProcessResult without_output = project.echoc("build");
    INFO(without_output.output);
    REQUIRE(without_output.exit_code != 0);
    REQUIRE(without_output.output.find("--output") != std::string::npos);

    const ProcessResult ran = project.echoc("run");
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output.find("A") != std::string::npos);
    REQUIRE(ran.output.find("B") != std::string::npos);
}

TEST_CASE("a dependency's targets are its own and reach no consumer", "[targets]")
{
    ScopedProject project("targets_do_not_travel");

    write_file(project.root() / "lib/module.eco",
        "#[module: \"libwithtargets\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"tool\", entry: \"src/tool_main.eco\" }]\n");

    write_file(project.root() / "lib/src/api.eco",
        "public function greet() : void\n"
        "{\n"
        "    echo(\"HELLO\");\n"
        "}\n");

    // the library's own program. A consumer must not run this, and must not inherit the target either
    write_file(project.root() / "lib/src/tool_main.eco", "echo(\"LIBTOOL\");\n");

    write_file(project.root() / "app/module.eco",
        "#[module: \"appofit\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"app\", entry: \"src/app_main.eco\" }]\n");

    write_file(project.root() / "app/src/app_main.eco", "greet();\n");

    const ProcessResult built = project.echoc("build", project.root() / "app");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    // the consumer built its own target and not the library's
    REQUIRE(EchoTests::file_exists(project.root() / "app/ecobuild/app"));
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "app/ecobuild/tool"));
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "lib/ecobuild/tool"));

    const ProcessResult ran = EchoTests::run_binary(project.root() / "app/ecobuild/app");

    INFO(ran.output);
    REQUIRE(ran.output.find("HELLO") != std::string::npos);
    REQUIRE(ran.output.find("LIBTOOL") == std::string::npos);
}

TEST_CASE("two targets of one module share their dependencies' cached objects", "[targets]")
{
    ScopedProject project("targets_share_the_cache");

    write_file(project.root() / "lib/module.eco",
        "#[module: \"sharedlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "lib/src/api.eco",
        "public function greet(string $who) : void\n"
        "{\n"
        "    echo($who);\n"
        "}\n");

    write_file(project.root() / "app/module.eco",
        "#[module: \"twoofthem\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"one\", entry: \"src/one.eco\" }]\n"
        "#[target: exe { name: \"two\", entry: \"src/two.eco\" }]\n");

    write_file(project.root() / "app/src/one.eco", "greet(\"ONE\");\n");
    write_file(project.root() / "app/src/two.eco", "greet(\"TWO\");\n");

    const ProcessResult built = project.echoc("build --explain cache", project.root() / "app");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    // **the first target writes the library's object and the second reuses it**, which is the property
    // that makes a second target cost its own code rather than the whole project's. It is also the
    // condition under which a library object depending on its consumer would be served wrongly - see
    // todo/M12 - so this case is where that would first show
    REQUIRE(built.output.find("sharedlib") != std::string::npos);
    REQUIRE(built.output.find("hit") != std::string::npos);
}

TEST_CASE("a native lib target writes a shared library", "[targets]")
{
    ScopedProject project("native_lib");
    write_file(project.root() / "module.eco",
        "#[module: \"onlylib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: lib { name: \"greeter\" }]\n");
    write_file(project.root() / "src/lib.eco",
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult built = project.echoc("build --no-stdlib");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const fs::path lib = default_lib(project.root() / "ecobuild");
    REQUIRE(EchoTests::file_exists(lib));
}

TEST_CASE("an iOS lib target is refused", "[targets]")
{
    ScopedProject project("ios_lib");
    write_file(project.root() / "module.eco",
        "#[module: \"onlylib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: lib { name: \"greeter\" }]\n");
    write_file(project.root() / "src/lib.eco",
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult built = project.echoc("build --target-os ios --no-stdlib");
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(built.output.find("iOS") != std::string::npos);
}

TEST_CASE("run on a lib-only module is refused", "[targets]")
{
    ScopedProject project("lib_has_no_run");
    write_file(project.root() / "module.eco",
        "#[module: \"onlylib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: lib { name: \"mandelbrot\" }]\n");
    write_file(project.root() / "src/lib.eco",
        "#[export]\n"
        "public function render() : int32 { return 1; }\n");

    const ProcessResult ran = project.echoc("run");
    INFO(ran.output);
    REQUIRE(ran.exit_code != 0);
    REQUIRE(ran.output.find("mandelbrot") != std::string::npos);
    REQUIRE(ran.output.find("lib target") != std::string::npos);
    REQUIRE(ran.output.find("--target-os wasi") == std::string::npos);

    const ProcessResult named = project.echoc("run --target mandelbrot");
    INFO(named.output);
    REQUIRE(named.exit_code != 0);
    REQUIRE(named.output.find("mandelbrot") != std::string::npos);
    REQUIRE(named.output.find("lib target") != std::string::npos);
    REQUIRE(named.output.find("--target-os wasi") == std::string::npos);
}

TEST_CASE("top level code in a lib file is refused", "[targets]")
{
    ScopedProject project("lib_top_level");
    write_file(project.root() / "module.eco",
        "#[module: \"onlylib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: lib { name: \"mandelbrot\" }]\n");
    write_file(project.root() / "src/lib.eco",
        "#[export]\n"
        "public function render() : int32 { return 1; }\n"
        "echo 1;\n");

    const ProcessResult native = project.echoc("build --no-stdlib");
    INFO(native.output);
    REQUIRE(native.exit_code != 0);
    REQUIRE(native.output.find("TopLevelCodeOutsideEntry") != std::string::npos);

    const ProcessResult wasi = project.echoc("build --target-os wasi --no-stdlib");
    INFO(wasi.output);
    REQUIRE(wasi.exit_code != 0);
    REQUIRE(wasi.output.find("TopLevelCodeOutsideEntry") != std::string::npos);
}

std::string cache_hex(const std::string &line)
{
    std::istringstream fields(line);
    std::string name;
    std::string key;
    fields >> name >> key;
    return key;
}

TEST_CASE("an exe and a lib of one module have different cache keys", "[targets]")
{
    ScopedProject project("exe_lib_keys");
    write_file(project.root() / "module.eco",
        "#[module: \"both\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n"
        "#[target: lib { name: \"plug\" }]\n");
    write_file(project.root() / "src/main.eco", "echo 1;\n");
    write_file(project.root() / "src/plug.eco",
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult exe = project.echoc("build --target app --explain cache --no-stdlib");
    INFO(exe.output);
    REQUIRE(exe.exit_code == 0);

    const ProcessResult lib = project.echoc("build --target plug --explain cache --no-stdlib");
    INFO(lib.output);
    REQUIRE(lib.exit_code == 0);

    const std::string exe_key = cache_hex(EchoTests::line_starting_with(exe.output, "both"));
    const std::string lib_key = cache_hex(EchoTests::line_starting_with(lib.output, "both"));
    REQUIRE_FALSE(exe_key.empty());
    REQUIRE_FALSE(lib_key.empty());
    REQUIRE(exe_key != lib_key);
}

// a library reads the environment from the platform, a command from `main`'s capture.
// that builtin lives in an ordinary function body, so the two kinds cannot share an object
TEST_CASE("a wasi command and reactor do not share cache keys", "[targets][wasi]")
{
    ScopedProject project("wasi_exe_lib_keys");
    write_file(project.root() / "module.eco",
        "#[module: \"both\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n"
        "#[target: lib { name: \"plug\" }]\n");
    write_file(project.root() / "src/main.eco", "echo 1;\n");
    write_file(project.root() / "src/plug.eco",
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult exe = project.echoc(
        "build --target app --explain cache --no-stdlib --target-os wasi"
    );
    INFO(exe.output);
    const ProcessResult lib = project.echoc(
        "build --target plug --explain cache --no-stdlib --target-os wasi"
    );
    INFO(lib.output);

    const std::string exe_key = cache_hex(EchoTests::line_starting_with(exe.output, "both"));
    const std::string lib_key = cache_hex(EchoTests::line_starting_with(lib.output, "both"));
    REQUIRE_FALSE(exe_key.empty());
    REQUIRE_FALSE(lib_key.empty());
    REQUIRE(exe_key != lib_key);
}

TEST_CASE("a native lib exports only its #[export]s", "[targets]")
{
    require_lib_exports("lib_visibility", "build");
}

TEST_CASE("a native lib keeps its export under --optimize whole", "[targets]")
{
    require_lib_exports("lib_whole", "build --optimize whole");
}

TEST_CASE("a native lib with -g still exports", "[targets]")
{
    require_lib_exports("lib_debug", "build -g");
}

TEST_CASE("a dependency #[export] stays visible under --optimize whole", "[targets]")
{
    ScopedProject project("lib_dep_export");
    write_file(project.root() / "dep/module.eco",
        "#[module: \"dep\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "dep/src/api.eco",
        "#[export]\n"
        "public function helper() : int32 { return 7; }\n");
    write_file(project.root() / "lib/module.eco",
        "#[module: \"onlylib\"]\n"
        "#[depends: \"../dep\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: lib { name: \"greeter\" }]\n");
    write_file(project.root() / "lib/src/lib.eco",
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return helper() + $a + $b; }\n");

    const fs::path lib = default_lib(project.root() / "lib" / "ecobuild");

    for (const char *args : { "build", "build --optimize whole" }) {
        const ProcessResult built = project.echoc(args, project.root() / "lib");
        INFO(args);
        INFO(built.output);
        REQUIRE(built.exit_code == 0);
        REQUIRE(EchoTests::file_exists(lib));

        const ProcessResult nm = exported_symbols(lib);
        INFO(nm.output);
        if (nm.exit_code != 0) {
            SKIP("no tool to list dynamic exports");
        }

        REQUIRE(has_export(nm.output, "helper"));
        REQUIRE(has_export(nm.output, "add"));
    }
}

TEST_CASE("a host exe loads a native lib and calls an export", "[targets][dynlib]")
{
    ScopedProject project("dynlib_load");

    write_file(project.root() / "plugin/module.eco",
        "#[module: \"greeter\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: lib { name: \"greeter\" }]\n");
    write_file(project.root() / "plugin/src/lib.eco",
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult plug = project.echoc("build", project.root() / "plugin");
    INFO(plug.output);
    REQUIRE(plug.exit_code == 0);

    const fs::path lib = default_lib(project.root() / "plugin/ecobuild");
    REQUIRE(EchoTests::file_exists(lib));

    write_file(project.root() / "host/module.eco",
        "#[module: \"host\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: exe { name: \"host\", entry: \"src/main.eco\" }]\n");
    write_file(project.root() / "host/src/main.eco",
        "use std::dynlib;\n"
        "\n"
        "string $path = '" + EchoTests::echo_string_path(lib) + "';\n"
        "dynlib::library $plug = guard dynlib::library::open($path) else ($e) {\n"
        "    die($e->message());\n"
        "};\n"
        "\n"
        "string $name = 'add';\n"
        "ptr<uint8> $raw = guard $plug->address($name) else {\n"
        "    die('plugin has no add');\n"
        "};\n"
        "\n"
        "unsafe {\n"
        "    extern function<int32(int32, int32)> $add =\n"
        "        $raw:$ as extern function<int32(int32, int32)>;\n"
        "    echo $add(2, 3);\n"
        "}\n");

    const ProcessResult host = project.echoc("build", project.root() / "host");
    INFO(host.output);
    REQUIRE(host.exit_code == 0);

    const ProcessResult ran = EchoTests::run_binary(project.root() / "host/ecobuild/host");
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output.find("5") != std::string::npos);
}

TEST_CASE("a C program links a native lib and calls an export", "[targets]")
{
    // the dynlib case above is Echo loading Echo. this is the other host: a C main
    // against the C ABI name #[export] planted
    ScopedProject project("c_calls_export");
    write_lib_only(project,
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult built = project.echoc("build --no-stdlib");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const fs::path lib = default_lib(project.root() / "ecobuild");
    REQUIRE(EchoTests::file_exists(lib));

    const std::string clang = Compiler::host_clang();
    if (clang.empty()) {
        SKIP("no host clang");
    }

    const fs::path host_c = project.root() / "host.c";
    write_file(host_c,
        "#include <stdint.h>\n"
        "#include <stdio.h>\n"
        "\n"
        "int32_t add(int32_t a, int32_t b);\n"
        "\n"
        "int main(void)\n"
        "{\n"
        "    printf(\"%d\\n\", add(2, 3));\n"
        "    return 0;\n"
        "}\n");

    const fs::path host = project.root() / "host";
    std::vector<std::string> link = { clang, host_c.string(), "-o", host.string() };
#if defined(_WIN32)
    // MSVC link reads an import library. passing the .dll is LNK1107
    fs::path implib = lib;
    implib.replace_extension(".lib");
    REQUIRE(EchoTests::file_exists(implib));
    link.push_back(implib.string());
#else
    link.push_back(lib.string());
#endif
    Compiler::append_darwin_sdk_args(link);
#if !defined(_WIN32)
    // the dylib's id is @rpath/<file>; without this the image loads and then cannot
    // find itself
    link.push_back("-Wl,-rpath," + lib.parent_path().string());
#endif

    const ProcessResult linked = EchoTests::run_process(link);
    INFO(linked.output);
    REQUIRE(linked.exit_code == 0);

#if defined(_WIN32)
    std::error_code ec;
    fs::copy_file(lib, EchoTests::with_exe(host).parent_path() / lib.filename(), ec);
#endif

    const ProcessResult ran = EchoTests::run_binary(host);
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output.find("5") != std::string::npos);
}

TEST_CASE("a lib with no exports still writes the image", "[targets]")
{
    ScopedProject project("lib_no_exports");
    write_lib_only(project, "function hidden() : int32 { return 1; }\n");

    const ProcessResult built = project.echoc("build --no-stdlib");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    REQUIRE(EchoTests::file_exists(default_lib(project.root() / "ecobuild")));
}

TEST_CASE("-o on a lib applies the shared-library suffix", "[targets]")
{
    ScopedProject project("lib_output_suffix");
    write_lib_only(project,
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult built = project.echoc("build --no-stdlib -o elsewhere");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const std::string ext = Compiler::CodegenTarget{}.library_suffix();
    REQUIRE(EchoTests::file_exists(project.root() / ("elsewhere" + ext)));
    REQUIRE_FALSE(EchoTests::file_exists(default_lib(project.root() / "ecobuild")));
}

TEST_CASE("a module with an exe and a lib builds both when no target is named", "[targets]")
{
    ScopedProject project("exe_and_lib_all");
    write_exe_and_lib(project);

    const ProcessResult built = project.echoc("build --no-stdlib");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    REQUIRE(EchoTests::file_exists(project.root() / "ecobuild/app"));
    REQUIRE(EchoTests::file_exists(default_lib(project.root() / "ecobuild")));
}

TEST_CASE("building the lib of a mixed module leaves the exe unbuilt", "[targets]")
{
    ScopedProject project("exe_and_lib_one");
    write_exe_and_lib(project);

    const ProcessResult built = project.echoc("build --no-stdlib --target greeter");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    REQUIRE(EchoTests::file_exists(default_lib(project.root() / "ecobuild")));
    REQUIRE_FALSE(EchoTests::file_exists(project.root() / "ecobuild/app"));
}

TEST_CASE("the exe entry's top level is not refused when building the lib", "[targets]")
{
    ScopedProject project("lib_allows_exe_entry");
    write_exe_and_lib(project);

    const ProcessResult built = project.echoc("build --no-stdlib --target greeter");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
    REQUIRE(built.output.find("TopLevelCodeOutsideEntry") == std::string::npos);
}

TEST_CASE("a custom export name is the symbol nm and dlsym see", "[targets]")
{
    ScopedProject project("lib_export_alias");
    write_lib_only(project,
        "#[export: \"sum\"]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n");

    const ProcessResult built = project.echoc("build --no-stdlib");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const fs::path lib = default_lib(project.root() / "ecobuild");
    REQUIRE(EchoTests::file_exists(lib));

    const ProcessResult nm = exported_symbols(lib);
    INFO(nm.output);
    if (nm.exit_code != 0) {
        SKIP("no tool to list dynamic exports");
    }

    REQUIRE(has_export(nm.output, "sum"));
    REQUIRE_FALSE(has_export(nm.output, "add"));
}

TEST_CASE("an unexported helper is hidden from the dynamic symbol table", "[targets]")
{
    ScopedProject project("lib_hidden_helper");
    write_lib_only(project,
        "function helper(int32 $n) : int32 { return $n + 1; }\n"
        "\n"
        "#[export]\n"
        "public function bump(int32 $n) : int32 { return helper($n); }\n");

    const ProcessResult built = project.echoc("build --no-stdlib");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const fs::path lib = default_lib(project.root() / "ecobuild");

    const ProcessResult nm = exported_symbols(lib);
    INFO(nm.output);
    if (nm.exit_code != 0) {
        SKIP("no tool to list dynamic exports");
    }

    REQUIRE(has_export(nm.output, "bump"));
    REQUIRE_FALSE(has_export(nm.output, "helper"));
    REQUIRE_FALSE(has_export(nm.output, "__eco_abort"));
}

TEST_CASE("a native lib exports the hash seed so a host can share it", "[targets]")
{
    ScopedProject project("lib_hash_seed_export");
    write_lib_only(project,
        "#[echoc::builtin: hash_seed]\n"
        "function process_seed() : uint64;\n"
        "\n"
        "#[export]\n"
        "public function bump() : uint64 { return process_seed(); }\n");

    const ProcessResult built = project.echoc("build --no-stdlib");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const fs::path lib = default_lib(project.root() / "ecobuild");
    const ProcessResult nm = exported_symbols(lib);
    INFO(nm.output);
    if (nm.exit_code != 0) {
        SKIP("no tool to list dynamic exports");
    }

    REQUIRE(has_export(nm.output, "bump"));
    REQUIRE(has_export(nm.output, "__eco_hash_seed"));
}

TEST_CASE("a native lib hides C globals from #[cc:]", "[targets][cbuild]")
{
#if defined(_WIN32)
    SKIP("-fvisibility=hidden is not a Windows flag");
#endif

    ScopedProject project("lib_cc_hidden");
    write_file(
        project.root() / "module.eco",
        "#[module: \"cclib\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[cc: sources \"c/*.c\"]\n"
        "#[target: lib { name: \"cclib\" }]\n"
    );
    write_file(
        project.root() / "src/lib.eco",
        "#[export]\n"
        "public function bump() : int32 { return 1; }\n"
    );
    write_file(
        project.root() / "c/shim.c",
        "int eco_cc_secret = 1;\n"
        "int eco_cc_fn(void) { return eco_cc_secret; }\n"
    );

    const ProcessResult built = project.echoc("build");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const fs::path lib = default_lib(project.root() / "ecobuild", "cclib");
    REQUIRE(EchoTests::file_exists(lib));

    const ProcessResult nm = exported_symbols(lib);
    INFO(nm.output);
    if (nm.exit_code != 0) {
        SKIP("no tool to list dynamic exports");
    }

    REQUIRE(has_export(nm.output, "bump"));
    REQUIRE_FALSE(has_export(nm.output, "eco_cc_secret"));
    REQUIRE_FALSE(has_export(nm.output, "eco_cc_fn"));
}

TEST_CASE("alloc-cache is refused on wasm", "[targets]")
{
    ScopedProject project("wasm_alloc_cache");
    write_file(project.root() / "app.eco", "echo 1;\n");

    const ProcessResult built = project.echoc("build --alloc-cache --target-os wasi -o app app.eco");
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(built.output.find("Allocation Cache Unavailable") != std::string::npos);
}

TEST_CASE("track-allocations is refused on a lib", "[targets]")
{
    ScopedProject project("lib_track");
    write_file(
        project.root() / "module.eco",
        "#[module: \"greeter\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: lib { name: \"greeter\" }]\n"
    );
    write_file(
        project.root() / "src/lib.eco",
        "#[export]\n"
        "public function add(int32 $a, int32 $b) : int32 { return $a + $b; }\n"
    );

    const ProcessResult built = project.echoc("build --track-allocations");
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(built.output.find("Nothing To Track") != std::string::npos);
}

TEST_CASE("exporting open is not a reserved runtime name", "[targets]")
{
    ScopedProject project("export_open");
    write_file(
        project.root() / "open.eco",
        "#[export]\n"
        "function open() : void {}\n"
    );

    const ProcessResult ir = project.echoc("build --no-stdlib -p ir -o open.o open.eco");
    INFO(ir.output);
    REQUIRE(ir.exit_code == 0);
    REQUIRE(ir.output.find("cannot export as 'open'") == std::string::npos);
}
