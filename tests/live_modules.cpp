#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <string>
#include <system_error>

#include "Compiler/ModuleWarnings.h"

#include "subprocess.h"

// what a build analyses: a module whose object it reuses has its object-private bodies left dormant,
// so the front end costs what the live modules cost - and a module's key folds the interfaces of the
// modules before it, so a body only its own object reads invalidates that object alone.
//
// subprocess tests for module_cache.cpp's reasons: a project on disk is the thing under test, and no
// digest is comparable across machines. what is compared is the program a build produces, byte for byte

namespace fs = std::filesystem;

namespace
{

using EchoTests::ProcessResult;
using EchoTests::quoted;
using EchoTests::line_starting_with;
using EchoTests::write_file;

class ScopedProject : public EchoTests::ScopedProject
{
public:
    explicit ScopedProject(const std::string &name) :
        EchoTests::ScopedProject("live_modules", name)
    {};
};

// the hex in `  deps  bf2d4bf22f2e09d0  hit` - the hit/miss word is not the key
std::string cache_key(const std::string &line)
{
    std::istringstream fields(line);
    std::string name;
    std::string key;
    fields >> name >> key;
    return key;
}

std::string file_bytes(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream bytes;
    bytes << in.rdbuf();
    return bytes.str();
}

// the one object in a directory whose name starts with `stem` and ends `.o`
fs::path object_named(const fs::path &directory, const std::string &stem)
{
    std::error_code ec;

    for (const fs::directory_entry &entry : fs::directory_iterator(directory, ec)) {
        const std::string name = entry.path().filename().string();

        if (name.rfind(stem, 0) == 0 && entry.path().extension() == ".o") {
            return entry.path();
        }
    }

    return {};
}

// a library holding every shape whose body another unit reads or copies, beside the ordinary ones
// a reused build leaves dormant: a generic, an `#[inline]`, a parameter default and a closure in
// one, a T& method, a T& operator,
// `init { }` and the memberwise constructor it shapes, a static, an enum's accessor, an interface
// default and a method that moves out of its receiver
void write_coverage_library(const fs::path &root)
{
    write_file(root / "deps" / "module.eco",
        "#[module: \"deps\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(root / "deps" / "src" / "deps.eco",
        "namespace deps;\n"
        "\n"
        "public struct Holder<T>\n"
        "{\n"
        "    T $value;\n"
        "\n"
        "    function get() : T { return $this->value; }\n"
        "}\n"
        "\n"
        "#[inline]\n"
        "public function hot(int32 $n) : int32 { return $n + 1; }\n"
        "\n"
        "public function plain(int32 $n) : int32\n"
        "{\n"
        "    array<int32> $xs = [$n, $n];\n"
        "    return $xs[0] + $xs[1];\n"
        "}\n"
        "\n"
        "public function apply(int32 $n, string $label = 'n') : string\n"
        "{\n"
        "    return \"{$label}:{$n}\";\n"
        "}\n"
        "\n"
        "public function mapped(int32 $n, function<int32(int32)> $f = (int32 $x) => $x * 30) : int32\n"
        "{\n"
        "    return $f($n);\n"
        "}\n"
        "\n"
        "public struct Cell\n"
        "{\n"
        "    public int32 $v;\n"
        "\n"
        "    function slot() : int32& { return $this->v; }\n"
        "}\n"
        "\n"
        "public struct Shelf\n"
        "{\n"
        "    public array<int32> $cells;\n"
        "}\n"
        "\n"
        "operator (Shelf& $s)[usize $i] : int32& { return &$s->cells[$i]; }\n"
        "\n"
        "public struct Area\n"
        "{\n"
        "    public int32 $w;\n"
        "    public int32 $h;\n"
        "    private int32 $area;\n"
        "\n"
        "    init { $this->area = $this->twice($this->w) * $this->h; }\n"
        "\n"
        "    const function twice(int32 $n) : int32 { return $n * 2; }\n"
        "    const function size() : int32 { return $this->area; }\n"
        "}\n"
        "\n"
        "public struct counter\n"
        "{\n"
        "    public static int32 $start = 40;\n"
        "}\n"
        "\n"
        "public enum Color : int32\n"
        "{\n"
        "    case red = 1;\n"
        "    case green = 2;\n"
        "}\n"
        "\n"
        "public interface named\n"
        "{\n"
        "    const function name() : string;\n"
        "\n"
        "    const function greet() : string { return \"hi {$this->name()}\"; }\n"
        "}\n"
        "\n"
        "public struct Bag\n"
        "{\n"
        "    public array<int32> $items;\n"
        "\n"
        "    function take() : array<int32>\n"
        "    {\n"
        "        array<int32> $all = mv $this->items;\n"
        "        return $all;\n"
        "    }\n"
        "}\n");

    write_file(root / "mid" / "module.eco",
        "#[module: \"mid\"]\n"
        "#[depends: \"../deps\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(root / "mid" / "src" / "mid.eco",
        "namespace mid;\n"
        "\n"
        "public function total() : int32\n"
        "{\n"
        "    return deps::plain(3) + deps::hot(1);\n"
        "}\n");

    write_file(root / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../deps\"]\n"
        "#[depends: \"../mid\"]\n"
        "#[sources: \"*.eco\"]\n");

    write_file(root / "app" / "app.eco",
        "struct Local { int32 $x; }\n"
        "struct Dog : deps::named { const function name() : string { return 'rex'; } }\n"
        "\n"
        "echo deps::Holder<Local>(Local(3))->get()->x;\n"
        "echo deps::apply(1);\n"
        "echo deps::mapped(7);\n"
        "deps::Cell $c = deps::Cell(5);\n"
        "echo $c->slot();\n"
        "deps::Shelf $s = deps::Shelf([4, 6]);\n"
        "$s[1] = 9;\n"
        "echo $s[1];\n"
        "echo deps::Area(2, 3)->size();\n"
        "echo deps::counter::$start;\n"
        "echo deps::Color::green->value();\n"
        "echo Dog()->greet();\n"
        "deps::Bag $b = deps::Bag([7, 8]);\n"
        "array<int32> $taken = $b->take();\n"
        "echo $taken->count();\n"
        "echo mid::total();\n");
}

// a library whose interface sits in one file and whose object-private bodies sit in another, so an edit
// to the second shifts no position a dependent's object can hold
void write_split_library(const fs::path &root)
{
    write_file(root / "base" / "module.eco",
        "#[module: \"base\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(root / "base" / "src" / "a_generic.eco",
        "namespace base;\n"
        "\n"
        "public function first(int32 $n) : int32\n"
        "{\n"
        "    return $n;\n"
        "}\n"
        "\n"
        "public function wrap<T>(T $x) : T\n"
        "{\n"
        "    assert(true);\n"
        "    return $x;\n"
        "}\n");

    write_file(root / "base" / "src" / "b_plain.eco",
        "namespace base;\n"
        "\n"
        "public struct Meter\n"
        "{\n"
        "    public int32 $n;\n"
        "\n"
        "    function scaled() : int32\n"
        "    {\n"
        "        return $this->n * 3;\n"
        "    }\n"
        "\n"
        "    function shifted() : int32\n"
        "    {\n"
        "        return $this->n + 1;\n"
        "    }\n"
        "}\n"
        "\n"
        "public function make(int32 $n) : Meter\n"
        "{\n"
        "    return Meter($n);\n"
        "}\n");

    write_file(root / "mid" / "module.eco",
        "#[module: \"mid\"]\n"
        "#[depends: \"../base\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(root / "mid" / "src" / "mid.eco",
        "namespace mid;\n"
        "\n"
        "public function value(int32 $n) : int32\n"
        "{\n"
        "    return base::make($n)->scaled() + base::make($n)->shifted() + base::wrap<int32>(base::first(1));\n"
        "}\n");

    write_file(root / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../base\"]\n"
        "#[depends: \"../mid\"]\n"
        "#[sources: \"*.eco\"]\n");

    write_file(root / "app" / "app.eco", "echo mid::value(2);\n");
}

};

// **the soundness half.** a program built beside dormant modules is the program built beside analysed
// ones, byte for byte - including its debug info, which names every local an instance hoisted
TEST_CASE("a reused module's private bodies go unanalysed, and the program is the same", "[live_modules]")
{
    ScopedProject project("dormant_program");
    write_coverage_library(project.root());

    const fs::path app_dir = project.root() / "app";

    for (const std::string flags : { "", " -g" }) {
        INFO("flags:" << flags);

        const fs::path store = project.root() / ("cache" + std::to_string(flags.size()));
        const std::string args = "run --explain cache --build-dir " + quoted(store) + flags;

        const ProcessResult cold = project.echoc(args, app_dir);
        INFO(cold.output);
        REQUIRE(cold.exit_code == 0);
        REQUIRE(line_starting_with(cold.output, "deps").find("miss") != std::string::npos);

        const std::string cold_object = file_bytes(object_named(store / "app" / "scratch", "app-"));
        REQUIRE_FALSE(cold_object.empty());

        const ProcessResult warm = project.echoc(args, app_dir);
        INFO(warm.output);
        REQUIRE(warm.exit_code == 0);

        for (const char *module : { "stdlib", "deps", "mid" }) {
            REQUIRE(line_starting_with(warm.output, module).find("hit  (its private bodies were not analysed)")
                != std::string::npos);
        }

        // everything after the cache report is the program's own output
        REQUIRE(cold.output.substr(cold.output.find("\n3\n")) == warm.output.substr(warm.output.find("\n3\n")));
        REQUIRE(warm.output.find("n:1") != std::string::npos);
        REQUIRE(warm.output.find("hi rex") != std::string::npos);
        REQUIRE(warm.output.find("n:1\n210\n") != std::string::npos);

        REQUIRE(file_bytes(object_named(store / "app" / "scratch", "app-")) == cold_object);
    }
}

// a dump of the analysed tree asks for every body, and says why rather than printing half of one
TEST_CASE("a dump of the analysed tree analyses a reused module in full", "[live_modules]")
{
    ScopedProject project("dump_analyses");
    write_coverage_library(project.root());

    const fs::path app_dir = project.root() / "app";
    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());

    REQUIRE(project.echoc(args, app_dir).exit_code == 0);

    const ProcessResult dumped = project.echoc(args + " -p instances", app_dir);
    INFO(dumped.output);
    REQUIRE(dumped.exit_code == 0);
    REQUIRE(dumped.output.find("analysed in full: a dump of the analysed tree prints every body")
        != std::string::npos);
    REQUIRE(line_starting_with(dumped.output, "deps").find("hit") != std::string::npos);
    REQUIRE(line_starting_with(dumped.output, "deps").find("not analysed") == std::string::npos);
}

TEST_CASE("a reused module replays the warnings its dormant bodies raised", "[live_modules]")
{
    ScopedProject project("replayed_warnings");

    write_file(project.root() / "wlib" / "module.eco",
        "#[module: \"wlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "wlib" / "src" / "lib.eco",
        "namespace wlib;\n"
        "\n"
        "#[deprecated: \"fresh\"]\n"
        "function old() : int32\n"
        "{\n"
        "    return 7;\n"
        "}\n"
        "\n"
        "public function use_old() : int32\n"
        "{\n"
        "    return old() + 1;\n"
        "}\n"
        "\n"
        "public function wrap_old<T>(T $x) : T\n"
        "{\n"
        "    old();\n"
        "    return $x;\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../wlib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo wlib::use_old();\necho wlib::wrap_old(1);\n");

    const fs::path app_dir = project.root() / "app";
    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());

    // the private body's warning and the instance's: two, both live
    const ProcessResult cold = project.echoc(args, app_dir);
    INFO(cold.output);
    REQUIRE(cold.exit_code == 0);
    REQUIRE(cold.output.find("2 warnings.") != std::string::npos);

    // the same two, one of them replayed: the instance is analysed live in a build that asks for it
    const ProcessResult warm = project.echoc(args, app_dir);
    INFO(warm.output);
    REQUIRE(warm.exit_code == 0);
    REQUIRE(line_starting_with(warm.output, "wlib").find("hit") != std::string::npos);
    REQUIRE(warm.output.find("2 warnings.") != std::string::npos);
    REQUIRE(warm.output.find("lib.eco:11:12") != std::string::npos);
    REQUIRE(warm.output.find("11 |     return old() + 1;") != std::string::npos);

    // a program that no longer asks for the instance gets only what the record holds
    write_file(project.root() / "app" / "app.eco", "echo wlib::use_old();\n");

    const ProcessResult narrower = project.echoc(args, app_dir);
    INFO(narrower.output);
    REQUIRE(narrower.exit_code == 0);
    REQUIRE(line_starting_with(narrower.output, "wlib").find("hit") != std::string::npos);
    REQUIRE(narrower.output.find("1 warning.") != std::string::npos);
    REQUIRE(narrower.output.find("lib.eco:16") == std::string::npos);

    // an object without its record is not reused, and says why
    std::error_code ec;
    for (const fs::directory_entry &entry : fs::directory_iterator(project.build_dir() / "wlib", ec)) {
        if (entry.path().extension() == ".warnings") {
            fs::remove(entry.path(), ec);
        }
    }

    const ProcessResult unrecorded = project.echoc(args, app_dir);
    INFO(unrecorded.output);
    REQUIRE(unrecorded.exit_code == 0);
    REQUIRE(line_starting_with(unrecorded.output, "wlib").find("not the record of the warnings it raised")
        != std::string::npos);
    REQUIRE(unrecorded.output.find("1 warning.") != std::string::npos);
}

// the instance a private body asks for is minted by analysing that body, and the table its
// `attr::of` reads is the entry unit's: a module that sees such a generic keeps its bodies live
TEST_CASE("a private body reaching attr::of through a generic stays analysed", "[live_modules]")
{
    ScopedProject project("attr_through_generic");

    write_file(project.root() / "router" / "module.eco",
        "#[module: \"router\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "router" / "src" / "router.eco",
        "namespace router;\n"
        "\n"
        "public struct Route\n"
        "{\n"
        "    public function<int32()> $call;\n"
        "}\n"
        "\n"
        "public function collect<T>() : usize\n"
        "{\n"
        "    return attr::of<T>('http::get')->count();\n"
        "}\n");
    write_file(project.root() / "handlers" / "module.eco",
        "#[module: \"handlers\"]\n"
        "#[depends: \"../router\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "handlers" / "src" / "handlers.eco",
        "namespace handlers;\n"
        "\n"
        "#[http::get]\n"
        "public function one() : int32\n"
        "{\n"
        "    return 1;\n"
        "}\n"
        "\n"
        "function register() : usize\n"
        "{\n"
        "    return router::collect<router::Route>();\n"
        "}\n"
        "\n"
        "public function count() : usize\n"
        "{\n"
        "    return register();\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../handlers\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo handlers::count();\n");

    const fs::path app_dir = project.root() / "app";
    const fs::path binary = project.root() / "out";
    const std::string args = "build --explain cache -o " + quoted(binary)
        + " --build-dir " + quoted(project.build_dir());

    const ProcessResult cold = project.echoc(args, app_dir);
    INFO(cold.output);
    REQUIRE(cold.exit_code == 0);
    REQUIRE(EchoTests::run_binary(binary).output == "1\n");

    // a different program, so the stamp does not skip it, over the same reused handlers
    write_file(project.root() / "app" / "app.eco", "echo handlers::count() + 1;\n");

    const ProcessResult warm = project.echoc(args, app_dir);
    INFO(warm.output);
    REQUIRE(warm.exit_code == 0);
    REQUIRE(line_starting_with(warm.output, "handlers").find("hit") != std::string::npos);
    REQUIRE(EchoTests::run_binary(binary).output == "2\n");
}

// a warning a pass still raises in a dormant body is that pass's, live, and the record's copy is
// dropped. one in a parameter default is the record's: a dormant function's defaults go unchecked
TEST_CASE("a reused module's warnings print once, parameter defaults included", "[live_modules]")
{
    ScopedProject project("warnings_once");

    write_file(project.root() / "wlib" / "module.eco",
        "#[module: \"wlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "wlib" / "src" / "lib.eco",
        "namespace wlib;\n"
        "\n"
        "#[deprecated: \"fresh\"]\n"
        "public function old() : int32\n"
        "{\n"
        "    return 7;\n"
        "}\n"
        "\n"
        "function narrow() : float32\n"
        "{\n"
        "    float32 $f = 0.1;\n"
        "    return $f;\n"
        "}\n"
        "\n"
        "function defaulted(int32 $n = old()) : int32\n"
        "{\n"
        "    return $n + 1;\n"
        "}\n"
        "\n"
        "public function run() : int32\n"
        "{\n"
        "    return defaulted(2) + (narrow() as int32);\n"
        "}\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../wlib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo wlib::run();\n");

    const fs::path app_dir = project.root() / "app";
    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());

    for (const char *build : { "cold", "warm" }) {
        INFO(build);

        const ProcessResult result = project.echoc(args, app_dir);
        INFO(result.output);
        REQUIRE(result.exit_code == 0);
        REQUIRE(result.output.find("2 warnings.") != std::string::npos);
        REQUIRE(result.output.find("LossOfPrecision") == result.output.rfind("LossOfPrecision"));
        REQUIRE(result.output.find("DeprecatedUse  lib.eco:15:31") != std::string::npos);
    }

    REQUIRE(line_starting_with(project.echoc(args, app_dir).output, "wlib").find("hit")
        != std::string::npos);
}

// a sealed record that does not read is a miss that says so, never a hit that drops its warnings
TEST_CASE("a warnings record that does not read is a miss", "[live_modules]")
{
    ScopedProject project("unreadable_record");

    write_file(project.root() / "wlib" / "module.eco",
        "#[module: \"wlib\"]\n"
        "#[sources: \"src/*.eco\"]\n");
    write_file(project.root() / "wlib" / "src" / "lib.eco",
        "namespace wlib;\n"
        "\n"
        "#[deprecated: \"fresh\"]\n"
        "function old() : int32 { return 7; }\n"
        "\n"
        "public function use_old() : int32 { return old() + 1; }\n");
    write_file(project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n"
        "#[depends: \"../wlib\"]\n"
        "#[sources: \"*.eco\"]\n");
    write_file(project.root() / "app" / "app.eco", "echo wlib::use_old();\n");

    const fs::path app_dir = project.root() / "app";
    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());

    REQUIRE(project.echoc(args, app_dir).exit_code == 0);

    std::error_code ec;
    bool planted = false;
    for (const fs::directory_entry &entry : fs::directory_iterator(project.build_dir() / "wlib", ec)) {
        if (entry.path().extension() == ".warnings") {
            planted = Compiler::write_module_warnings(entry.path(), "echo-warnings 1\nnot a record");
        }
    }
    REQUIRE(planted);

    const ProcessResult unreadable = project.echoc(args, app_dir);
    INFO(unreadable.output);
    REQUIRE(unreadable.exit_code == 0);
    REQUIRE(line_starting_with(unreadable.output, "wlib").find("miss") != std::string::npos);
    REQUIRE(line_starting_with(unreadable.output, "wlib").find("does not read") != std::string::npos);
    REQUIRE(unreadable.output.find("1 warning.") != std::string::npos);

    // and the miss wrote a good one
    const ProcessResult again = project.echoc(args, app_dir);
    INFO(again.output);
    REQUIRE(line_starting_with(again.output, "wlib").find("hit") != std::string::npos);
    REQUIRE(again.output.find("1 warning.") != std::string::npos);
}

// **Part B's soundness half.** a body only base's object reads is edited - lines added, so everything
// after it in that file moves - and the module after it is reused: its object must be the one a cold
// build of the edited tree writes, debug info included
TEST_CASE("editing a private body leaves a dependent's object as a cold build writes it", "[live_modules]")
{
    ScopedProject project("private_body_edit");
    write_split_library(project.root());

    const fs::path app_dir = project.root() / "app";

    for (const std::string flags : { "", " -g" }) {
        INFO("flags:" << flags);

        write_split_library(project.root());

        const fs::path warm_store = project.root() / ("warm" + std::to_string(flags.size()));
        const fs::path cold_store = project.root() / ("cold" + std::to_string(flags.size()));
        const std::string warm_args = "run --explain cache --build-dir " + quoted(warm_store) + flags;

        const ProcessResult first = project.echoc(warm_args, app_dir);
        INFO(first.output);
        REQUIRE(first.exit_code == 0);
        REQUIRE(first.output.find("10") != std::string::npos);

        write_file(project.root() / "base" / "src" / "b_plain.eco",
            "namespace base;\n"
            "\n"
            "public struct Meter\n"
            "{\n"
            "    public int32 $n;\n"
            "\n"
            "    function scaled() : int32\n"
            "    {\n"
            "        int32 $by = 4;\n"
            "\n"
            "        return $this->n * $by;\n"
            "    }\n"
            "\n"
            "    function shifted() : int32\n"
            "    {\n"
            "        return $this->n + 1;\n"
            "    }\n"
            "}\n"
            "\n"
            "public function make(int32 $n) : Meter\n"
            "{\n"
            "    return Meter($n);\n"
            "}\n");

        const ProcessResult edited = project.echoc(warm_args, app_dir);
        INFO(edited.output);
        REQUIRE(edited.exit_code == 0);
        REQUIRE(edited.output.find("12") != std::string::npos);
        REQUIRE(line_starting_with(edited.output, "base").find("miss") != std::string::npos);
        REQUIRE(line_starting_with(edited.output, "mid").find("hit") != std::string::npos);

        const ProcessResult cold = project.echoc(
            "run --explain cache --build-dir " + quoted(cold_store) + flags,
            app_dir
        );
        INFO(cold.output);
        REQUIRE(cold.exit_code == 0);
        REQUIRE(cache_key(line_starting_with(cold.output, "mid")) == cache_key(line_starting_with(edited.output, "mid")));

        const fs::path reused = object_named(warm_store / "mid", "mid-");
        const fs::path fresh = object_named(cold_store / "mid", "mid-");
        REQUIRE_FALSE(reused.empty());
        REQUIRE(file_bytes(reused) == file_bytes(fresh));
    }
}

// what does reach a dependent's object: a template's body, and the position of one
TEST_CASE("an edit a dependent's object can see misses every module after it", "[live_modules]")
{
    ScopedProject project("interface_edit");
    write_split_library(project.root());

    const fs::path app_dir = project.root() / "app";
    const std::string args = "run --explain cache --build-dir " + quoted(project.build_dir());

    REQUIRE(project.echoc(args, app_dir).exit_code == 0);

    SECTION("a template's body")
    {
        write_file(project.root() / "base" / "src" / "a_generic.eco",
            "namespace base;\n"
            "\n"
            "public function first(int32 $n) : int32\n"
            "{\n"
            "    return $n;\n"
            "}\n"
            "\n"
            "public function wrap<T>(T $x) : T\n"
            "{\n"
            "    assert(true);\n"
            "    T $y = $x;\n"
            "    return $y;\n"
            "}\n");
    }

    SECTION("a line above a template, which moves its abort locations")
    {
        write_file(project.root() / "base" / "src" / "a_generic.eco",
            "namespace base;\n"
            "\n"
            "public function first(int32 $n) : int32\n"
            "{\n"
            "    int32 $m = $n;\n"
            "    return $m;\n"
            "}\n"
            "\n"
            "public function wrap<T>(T $x) : T\n"
            "{\n"
            "    assert(true);\n"
            "    return $x;\n"
            "}\n");
    }

    const ProcessResult after = project.echoc(args, app_dir);
    INFO(after.output);
    REQUIRE(after.exit_code == 0);
    REQUIRE(line_starting_with(after.output, "mid").find("the interface of its dependency 'base' changed")
        != std::string::npos);
}

// the keys decide which bodies the passes skip, so they are computed first
TEST_CASE("cache keys come before the semantic passes", "[live_modules]")
{
    ScopedProject project("phase_order");
    write_split_library(project.root());

    const ProcessResult timed = project.echoc(
        "run --explain time --build-dir " + quoted(project.build_dir()),
        project.root() / "app"
    );
    INFO(timed.output);
    REQUIRE(timed.exit_code == 0);

    const size_t keys = timed.output.find("  cache keys");
    const size_t passes = timed.output.find("  semantic passes");
    REQUIRE(keys != std::string::npos);
    REQUIRE(passes != std::string::npos);
    REQUIRE(keys < passes);
}
