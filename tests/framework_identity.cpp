#include <catch2/catch_test_macros.hpp>

#include <Compiler/CodegenTarget.h>
#include <Compiler/CompilerOptions.h>
#include <Compiler/ModuleCache.h>

#include <filesystem>
#include <string>

#include "subprocess.h"

// a framework target and the programs linking it: one identity per process across the image boundary,
// a program surviving a later framework, and the load-time check refusing what cannot be survived.
//
// subprocess tests: a framework is a thing a *manifest* declares, and the corpus always builds loose sources

namespace fs = std::filesystem;

namespace
{

using EchoTests::contains;
using EchoTests::ProcessResult;
using EchoTests::write_file;

const char *k_framework_manifest =
    "#[module: \"widgets\"]\n"
    "#[version: \"0.1.0\"]\n"
    "#[sources: \"src/*.eco\"]\n"
    "#[target: framework { name: \"widgets\", abi: 1 }]\n";

// a class, a static, an interface and a closure parameter: each a different kind of identity or of
// release that has to agree across the image boundary
const char *k_framework_source =
    "namespace widgets;\n"
    "\n"
    "public interface shape\n"
    "{\n"
    "    function area() : int32;\n"
    "}\n"
    "\n"
    "public enum paint : int32\n"
    "{\n"
    "    case red = 1;\n"
    "    case blue = 2;\n"
    "}\n"
    "\n"
    "public class Square : shape\n"
    "{\n"
    "    private int32 $side;\n"
    "\n"
    "    private static int32 $made = 0;\n"
    "\n"
    "    constructor(int32 $side)\n"
    "    {\n"
    "        $this->side = $side;\n"
    "        Square::$made = Square::$made + 1;\n"
    "    }\n"
    "\n"
    "    public function side() : int32 { return $this->side; }\n"
    "\n"
    "    public function area() : int32 { return $this->side * $this->side; }\n"
    "\n"
    "    public static function count() : int32 { return Square::$made; }\n"
    "}\n"
    "\n"
    "public function make_square(int32 $side) : Square { return Square($side); }\n"
    "\n"
    "public function square_id() : type_id { return type_id<Square>(); }\n"
    "\n"
    "public function is_square(shape $s) : bool { return $s instanceof Square; }\n"
    "\n"
    "public function made() : int32 { return Square::count(); }\n"
    "\n"
    "public function favourite() : paint { return .blue; }\n"
    "\n"
    "public function call_twice(function<int32(int32)> $f, int32 $x) : int32 { return $f($f($x)); }\n"
    "\n"
    "public function stop(string $why) : void { die($why); }\n";

const char *k_app_manifest =
    "#[module: \"app\"]\n"
    "#[version: \"0.1.0\"]\n"
    "#[sources: \"src/*.eco\"]\n"
    "#[depends: \"../widgets\"]\n"
    "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n";

const char *k_app_source =
    "function report(const crash::info& $info) : void\n"
    "{\n"
    "    echo \"hook: {$info->message}\\n\";\n"
    "}\n"
    "\n"
    "widgets::Square $made_there = widgets::make_square(3);\n"
    "widgets::Square $made_here = widgets::Square(4);\n"
    "bool $same = widgets::square_id() == type_id<widgets::Square>();\n"
    "bool $is = widgets::is_square($made_here);\n"
    "int32 $count = widgets::made();\n"
    "int32 $local = widgets::Square::count();\n"
    "int32 $add = 5;\n"
    "int32 $twice = widgets::call_twice((int32 $x) => $x + $add, 1);\n"
    "echo \"same {$same} is {$is} count {$count} local {$local} twice {$twice}\\n\";\n"
    "crash::set_hook(&report);\n"
    "widgets::stop('from the framework');\n";

const std::string k_expected_line = "same true is true count 2 local 2 twice 11";

// one counter for the process: a closure the program allocates and the framework releases, and an
// object the framework allocates and the program releases, both come back to where they started
const char *k_counting_app_source =
    "usize $before = mem::live_allocations();\n"
    "int32 $add = 5;\n"
    "int32 $twice = widgets::call_twice((int32 $x) => $x + $add, 1);\n"
    "widgets::Square $s = widgets::make_square(3);\n"
    "$s = widgets::Square(1);\n"
    "usize $live = mem::live_allocations() - $before;\n"
    "echo \"twice {$twice} live {$live}\\n\";\n";

class FrameworkProject : public EchoTests::ScopedProject
{
public:
    explicit FrameworkProject(const std::string &name) :
        EchoTests::ScopedProject("framework_identity", name)
    {
        write_file(widgets() / "module.eco", k_framework_manifest);
        write_file(widgets() / "src/widgets.eco", k_framework_source);
        write_file(app() / "module.eco", k_app_manifest);
        write_file(app() / "src/main.eco", k_app_source);
    }

    fs::path widgets() const { return root() / "widgets"; }
    fs::path app() const { return root() / "app"; }

    fs::path image() const
    {
        return widgets() / "ecobuild" / Compiler::CodegenTarget().framework_file_name("widgets", 1);
    }

    ProcessResult run_app() const
    {
        return EchoTests::run_binary(app() / "ecobuild/app");
    }
};

void refuse_surface(const std::string &name, const std::string &source, const std::string &says)
{
#if defined(_WIN32)
    (void)name;
    (void)source;
    (void)says;
    SKIP("a framework is ELF or Mach-O");
#else
    EchoTests::ScopedProject project("framework_identity", name);
    write_file(project.root() / "module.eco", k_framework_manifest);
    write_file(project.root() / "src/widgets.eco", "namespace widgets;\n\n" + source);
    const ProcessResult built = project.echoc("build");
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, says));
#endif
}

void declare_framework(EchoTests::ScopedProject &project, const std::string &target)
{
    write_file(project.root() / "src/w.eco", "public function f() : int32 { return 1; }\n");
    write_file(
        project.root() / "module.eco",
        "#[module: \"w\"]\n#[sources: \"src/*.eco\"]\n#[target: " + target + "]\n"
    );
}

};

TEST_CASE("a program linking a framework shares its types, statics, closures and crash hook", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("identity");

    const ProcessResult built = project.echoc("build", project.app());
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
    REQUIRE(EchoTests::file_exists(project.image()));

    const ProcessResult ran = project.run_app();
    INFO(ran.output);
    REQUIRE(contains(ran.output, k_expected_line));
    REQUIRE(contains(ran.output, "hook: from the framework"));
#endif
}

TEST_CASE("a framework's own build directory is where its program finds the image", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("build_dir");
    write_file(project.widgets() / "module.eco", std::string(k_framework_manifest) + "#[build_dir: \"../out/widgets\"]\n");

    const ProcessResult built = project.echoc("build", project.app());
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
    REQUIRE(EchoTests::file_exists(
        project.root() / "out/widgets" / Compiler::CodegenTarget().framework_file_name("widgets", 1)
    ));
    REQUIRE_FALSE(EchoTests::file_exists(project.image()));

    const ProcessResult ran = project.run_app();
    INFO(ran.output);
    REQUIRE(contains(ran.output, k_expected_line));
#endif
}

TEST_CASE("a chain of frameworks builds each image once and carries an edit at the bottom up", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    EchoTests::ScopedProject project("framework_identity", "chain");
    std::string below;

    for (const std::string name : { "core", "ui", "kit" }) {
        const std::string depends = below.empty() ? "" : "#[depends: \"../" + below + "\"]\n";
        const std::string value = below.empty() ? "1" : below + "::value() + 1";

        write_file(project.root() / name / "module.eco",
            "#[module: \"" + name + "\"]\n#[version: \"0.1.0\"]\n#[sources: \"src/*.eco\"]\n" + depends
            + "#[target: framework { name: \"" + name + "\", abi: 1 }]\n");
        write_file(project.root() / name / "src/main.eco", "namespace " + name + ";\n\npublic function value() : int32 { return " + value + "; }\n");
        below = name;
    }

    const fs::path app = project.root() / "app";
    write_file(app / "module.eco",
        "#[module: \"app\"]\n#[version: \"0.1.0\"]\n#[sources: \"src/*.eco\"]\n#[depends: \"../kit\"]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");
    write_file(app / "src/main.eco", "echo kit::value();\n");

    const ProcessResult built = project.echoc("build", app);
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
    REQUIRE(contains(EchoTests::run_binary(app / "ecobuild/app").output, "3"));

    write_file(project.root() / "core/src/main.eco", "namespace core;\n\npublic function value() : int32 { return 10; }\n");

    const ProcessResult rebuilt = project.echoc("build", app);
    INFO(rebuilt.output);
    REQUIRE(rebuilt.exit_code == 0);
    REQUIRE(contains(EchoTests::run_binary(app / "ecobuild/app").output, "12"));
#endif
}

TEST_CASE("a framework image refuses what it cannot share with the program loading it", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("refusals");

    const ProcessResult cached_program = project.echoc("build --alloc-cache", project.app());
    INFO(cached_program.output);
    REQUIRE(cached_program.exit_code != 0);
    REQUIRE(contains(cached_program.output, "links the framework 'widgets', and '--alloc-cache'"));

    const ProcessResult cached_framework = project.echoc("build --alloc-cache", project.widgets());
    INFO(cached_framework.output);
    REQUIRE(cached_framework.exit_code != 0);
    REQUIRE(contains(cached_framework.output, "'widgets' is a framework, and '--alloc-cache'"));

    const ProcessResult profiled = project.echoc("build --profile", project.app());
    INFO(profiled.output);
    REQUIRE(profiled.exit_code != 0);
    REQUIRE(contains(profiled.output, "profiling a program that links a framework image is not supported"));
#endif
}

TEST_CASE("a program and the framework it links count allocations into one counter", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("counting");
    write_file(project.app() / "src/main.eco", k_counting_app_source);

    const ProcessResult built = project.echoc("build --track-allocations", project.app());
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const ProcessResult ran = project.run_app();
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(contains(ran.output, "twice 11 live 1"));
#endif
}

TEST_CASE("a framework's functions are the image's, not the program's", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("provided");
    REQUIRE(project.echoc("build", project.app()).exit_code == 0);

    const ProcessResult undefined =
        EchoTests::run_process({ "llvm-nm", "--undefined-only", (project.app() / "ecobuild/app").string() });

    if (undefined.exit_code != 0) {
        SKIP("no llvm-nm to list the program's imports");
    }

    INFO(undefined.output);
    REQUIRE(contains(undefined.output, "widgets_make_square"));
    REQUIRE(contains(undefined.output, "__eco_framework_widgets_echo_abi_1"));
#endif
}

TEST_CASE("a framework that dropped a function its program calls refuses the program at load", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("dropped");
    REQUIRE(project.echoc("build", project.app()).exit_code == 0);

    std::string shrunk = k_framework_source;
    const std::string made = "public function made() : int32 { return Square::count(); }\n";
    shrunk.erase(shrunk.find(made), made.size());
    write_file(project.widgets() / "src/widgets.eco", shrunk);
    REQUIRE(project.echoc("build", project.widgets()).exit_code == 0);

    const ProcessResult ran = project.run_app();
    INFO(ran.output);
    REQUIRE(ran.exit_code != 0);
    REQUIRE(contains(ran.output, "widgets_madeZ"));
    REQUIRE_FALSE(contains(ran.output, "same true"));
#endif
}

// what a later framework may do without its programs being rebuilt: a private owning field, a method,
// a case of an unfrozen enum
TEST_CASE("a program keeps running on a framework with new fields, methods and cases", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("evolution");
    write_file(project.app() / "src/main.eco",
        "function name_of(widgets::paint $p) : string\n"
        "{\n"
        "    return match ($p) {\n"
        "        .red => 'red',\n"
        "        .blue => 'blue',\n"
        "        else => 'new',\n"
        "    };\n"
        "}\n"
        "\n"
        "usize $before = mem::live_allocations();\n"
        "for (int32 $i = 0; $i < 100; $i++) {\n"
        "    widgets::Square $t = widgets::Square(20 + $i);\n"
        "    widgets::shape $s = $t;\n"
        "    int32 $a = $s->area();\n"
        "}\n"
        "usize $grew = mem::live_allocations() - $before;\n"
        "widgets::Square $kept = widgets::make_square(3);\n"
        "int32 $side = $kept->side();\n"
        "string $fav = name_of(widgets::favourite());\n"
        "echo \"side {$side} fav {$fav} grew {$grew}\\n\";\n");

    REQUIRE(project.echoc("build --track-allocations", project.app()).exit_code == 0);

    const ProcessResult before = project.run_app();
    INFO(before.output);
    REQUIRE(contains(before.output, "side 3 fav blue grew 0"));

    std::string later = k_framework_source;
    const auto replace = [&later](const std::string &from, const std::string &to) {
        later.replace(later.find(from), from.size(), to);
    };

    replace("    case blue = 2;\n", "    case blue = 2;\n    case green = 3;\n");
    replace("    private int32 $side;\n", "    private string $label;\n\n    private int32 $side;\n");
    replace("        $this->side = $side;\n", "        $this->label = \"a square of side {$side}\";\n        $this->side = $side;\n");
    const std::string favourite = "public function favourite() : paint { return .green; }";
    replace("public function favourite() : paint { return .blue; }", favourite + "\n\npublic function label(Square $s) : int32 { return 1; }");
    write_file(project.widgets() / "src/widgets.eco", later);
    REQUIRE(project.echoc("build --track-allocations", project.widgets()).exit_code == 0);

    const ProcessResult after = project.run_app();
    INFO(after.output);
    REQUIRE(after.exit_code == 0);
    REQUIRE(contains(after.output, "side 3 fav new grew 0"));
#endif
}

TEST_CASE("a framework rebuilt with only a body changed serves the program built before", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("body_only");
    REQUIRE(project.echoc("build", project.app()).exit_code == 0);

    std::string changed = k_framework_source;
    const std::string body = "{ return Square::$made; }";
    changed.replace(changed.find(body), body.size(), "{ return Square::$made + 100; }");
    write_file(project.widgets() / "src/widgets.eco", changed);
    REQUIRE(project.echoc("build", project.widgets()).exit_code == 0);

    const ProcessResult ran = project.run_app();
    INFO(ran.output);
    REQUIRE(contains(ran.output, "count 102 local 102"));
#endif
}

TEST_CASE("echoc run compiles a framework module in", "[framework]")
{
    FrameworkProject project("run");

    const ProcessResult ran = project.echoc("run", project.app());
    INFO(ran.output);
    REQUIRE(contains(ran.output, "same true is true count 2 local 2 twice 11"));
    REQUIRE_FALSE(EchoTests::file_exists(project.image()));
}

TEST_CASE("a framework class with a public field is refused", "[framework]")
{
    refuse_surface("surface_field", "public class A { public int32 $x; constructor() { $this->x = 1; } }\n", "public field");
}

TEST_CASE("a framework class with no constructor is refused", "[framework]")
{
    refuse_surface("surface_ctor", "public class A { private int32 $x = 0; }\n", "writes no constructor");
}

TEST_CASE("a framework class with a public static property is refused", "[framework]")
{
    refuse_surface("surface_static", "public class A { public static int32 $n = 0; constructor() {} }\n", "public static property");
}

TEST_CASE("a framework public struct is refused unless frozen", "[framework]")
{
    refuse_surface("surface_struct", "public struct P { public int32 $x; }\n", "Mark it '#[frozen]'");
}

TEST_CASE("a framework enum over no declared integer is refused", "[framework]")
{
    refuse_surface("surface_enum", "public enum E { case a; case b; }\n", "declared integer");
}

TEST_CASE("a frozen struct and a frozen class are promises, and pass", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    EchoTests::ScopedProject project("framework_identity", "surface_frozen");
    write_file(project.root() / "module.eco", k_framework_manifest);
    write_file(
        project.root() / "src/widgets.eco",
        "namespace widgets;\n\n"
        "#[frozen]\npublic struct P { public int32 $x; }\n\n"
        "#[frozen]\npublic class C { public int32 $y = 0; }\n"
    );
    const ProcessResult built = project.echoc("build");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
#endif
}

TEST_CASE("a match over a framework's enum owes an else", "[framework]")
{
    FrameworkProject project("match_else");
    write_file(project.app() / "src/main.eco",
        "widgets::paint $p = widgets::favourite();\n"
        "string $n = match ($p) { .red => 'red', .blue => 'blue' };\n"
        "echo $n;\n");

    const ProcessResult built = project.echoc("run", project.app());
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "needs an 'else' arm"));
}

TEST_CASE("a framework target without an abi is refused", "[framework]")
{
    EchoTests::ScopedProject project("framework_identity", "manifest_no_abi");
    declare_framework(project, "framework { name: \"w\" }");
    const ProcessResult built = project.echoc("build");
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "abi"));
}

TEST_CASE("a framework abi below 1 is refused", "[framework]")
{
    EchoTests::ScopedProject project("framework_identity", "manifest_abi_zero");
    declare_framework(project, "framework { name: \"w\", abi: 0 }");
    const ProcessResult built = project.echoc("build");
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "1 or more"));
}

TEST_CASE("a framework relative install_dir is refused", "[framework]")
{
    EchoTests::ScopedProject project("framework_identity", "manifest_rel_dir");
    declare_framework(project, "framework { name: \"w\", abi: 1, install_dir: \"lib\" }");
    const ProcessResult built = project.echoc("build");
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "absolute path"));
}

TEST_CASE("the manifest dump spells a framework's abi and install_dir", "[framework]")
{
    EchoTests::ScopedProject project("framework_identity", "manifest_dump");
    declare_framework(project, "framework { name: \"w\", abi: 2, install_dir: \"/opt/echos/frameworks\" }");
    const ProcessResult dumped = project.echoc("build -p manifest");
    INFO(dumped.output);
    REQUIRE(dumped.exit_code == 0);
    REQUIRE(contains(dumped.output, "\"kind\": \"framework\", \"abi\": 2, \"install_dir\": \"/opt/echos/frameworks\""));
}

TEST_CASE("run has nothing to run for a framework target", "[framework]")
{
    EchoTests::ScopedProject project("framework_identity", "manifest_run");
    declare_framework(project, "framework { name: \"w\", abi: 1 }");
    const ProcessResult ran = project.echoc("run --target w");
    REQUIRE(ran.exit_code != 0);
    REQUIRE(contains(ran.output, "is a framework target"));
}

TEST_CASE("a framework image is versioned by its abi and named for its platform", "[framework]")
{
    REQUIRE(Compiler::CodegenTarget::for_triple("aarch64-unknown-linux-gnu").framework_file_name("ecoui", 1)
        == "libecoui.so.1");
    REQUIRE(Compiler::CodegenTarget::for_triple("arm64-apple-macosx14.0").framework_file_name("ecoui", 3)
        == "libecoui.3.dylib");

    REQUIRE(Compiler::CodegenTarget::wasi().for_program(Compiler::ExecModel::t_framework).framework_refusal());
    REQUIRE(Compiler::CodegenTarget::for_triple("x86_64-pc-windows-msvc").framework_refusal());
    REQUIRE_FALSE(Compiler::CodegenTarget::for_triple("aarch64-unknown-linux-gnu").framework_refusal());
}

TEST_CASE("a program linking a framework image shares identity, and its modules key apart", "[framework]")
{
    const Compiler::CodegenTarget host;
    REQUIRE_FALSE(host.shares_identity());
    REQUIRE(host.for_program(Compiler::ExecModel::t_framework).shares_identity());

    const Compiler::CodegenTarget linking =
        host.linking_images({ { "widgets", { "widgets", "shapes" }, "/x/libwidgets.so.1", "/x" } });
    REQUIRE(linking.shares_identity());
    REQUIRE(linking.provided_by_image("widgets"));
    REQUIRE(linking.provided_by_image("shapes"));
    REQUIRE_FALSE(linking.provided_by_image("app"));

    const Compiler::CodegenTarget own =
        host.for_program(Compiler::ExecModel::t_framework).with_framework_members({ "widgets", "shapes" });
    REQUIRE(own.is_framework_member("shapes"));
    REQUIRE_FALSE(own.is_framework_member("std"));

    REQUIRE(std::string(Compiler::exec_model_environment(host.for_program(Compiler::ExecModel::t_framework)))
        == "framework");
}

TEST_CASE("a framework compiled into a program answers available with its own version", "[framework]")
{
    FrameworkProject project("available_compiled_in");
    write_file(project.app() / "src/main.eco",
        "bool $old = std::framework::available('widgets', '0.1');\n"
        "bool $new = std::framework::available('widgets', '0.2');\n"
        "echo \"old {$old} new {$new}\\n\";\n");

    const ProcessResult ran = project.echoc("run", project.app());
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(contains(ran.output, "old true new false"));
}

TEST_CASE("a framework image is linked only into the programs that reach it", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("only_where_reached");
    write_file(project.app() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"shared/*.eco\"]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }] {\n"
        "    #[sources: \"src/*.eco\"]\n"
        "    #[depends: \"../widgets\"]\n"
        "}\n"
        "#[target: exe { name: \"tool\", entry: \"tool/main.eco\" }] {\n"
        "    #[sources: \"tool/*.eco\"]\n"
        "}\n");
    write_file(project.app() / "shared/shared.eco", "function shared() : int32 { return 1; }\n");
    write_file(project.app() / "tool/main.eco", "int32 $n = shared();\necho \"tool ran {$n}\\n\";\n");

    // a program that never reaches the framework neither builds its image nor pays its refusals
    const ProcessResult tool = project.echoc("build --target tool --alloc-cache", project.app());
    INFO(tool.output);
    REQUIRE(tool.exit_code == 0);
    REQUIRE_FALSE(EchoTests::file_exists(project.image()));

    const ProcessResult ran = EchoTests::run_binary(project.app() / "ecobuild/tool");
    INFO(ran.output);
    REQUIRE(contains(ran.output, "tool ran 1"));
#endif
}

TEST_CASE("a framework image is built under the conditions its program was parsed with", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    FrameworkProject project("forwarded_defines");
    write_file(project.widgets() / "src/gpu.eco",
        "namespace widgets;\n"
        "\n"
        "#[if: gpu]\n"
        "public function render() : int32 { return 7; }\n"
        "#[end]\n");
    write_file(project.app() / "src/main.eco",
        "#[if: gpu]\n"
        "int32 $drawn = widgets::render();\n"
        "echo \"drawn {$drawn}\\n\";\n"
        "#[end]\n");

    const ProcessResult built = project.echoc("build --define gpu", project.app());
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
    REQUIRE(EchoTests::file_exists(project.image()));

    const ProcessResult ran = project.run_app();
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(contains(ran.output, "drawn 7"));
#endif
}
