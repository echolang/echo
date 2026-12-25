#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

#include "framework_project.h"
#include "subprocess.h"

// a framework shipped as an interface and an image: a program built against the interface alone, run
// on a later image it was never linked against, `abi diff` holding a later interface to the earlier
// one, and newer API only behind `std::framework::available`.
//
// subprocess tests. framework_identity.cpp is the identity half

namespace fs = std::filesystem;

namespace
{

using EchoTests::contains;
using EchoTests::ProcessResult;
using EchoTests::read_text;
using EchoTests::write_file;

std::string framework_manifest(const std::string &version)
{
    return "#[module: \"widgets\"]\n"
        "#[version: \"" + version + "\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[target: framework { name: \"widgets\", abi: 1 }]\n";
}

const char *k_version_one =
    "namespace widgets;\n"
    "\n"
    "public enum paint : int32\n"
    "{\n"
    "    case red = 1;\n"
    "    case blue = 2;\n"
    "}\n"
    "\n"
    "public class Square\n"
    "{\n"
    "    private int32 $side;\n"
    "\n"
    "    constructor(int32 $side)\n"
    "    {\n"
    "        $this->side = $side;\n"
    "    }\n"
    "\n"
    "    public function area() : int32 { return $this->side * $this->side; }\n"
    "}\n"
    "\n"
    "public function favourite() : paint { return .blue; }\n";

// what a later framework may add: an owning private field, a case, a function newer programs may call
const char *k_version_two =
    "namespace widgets;\n"
    "\n"
    "public enum paint : int32\n"
    "{\n"
    "    case red = 1;\n"
    "    case blue = 2;\n"
    "    case green = 3;\n"
    "}\n"
    "\n"
    "public class Square\n"
    "{\n"
    "    private string $label;\n"
    "\n"
    "    private int32 $side;\n"
    "\n"
    "    constructor(int32 $side)\n"
    "    {\n"
    "        $this->label = \"a square of side {$side}\";\n"
    "        $this->side = $side;\n"
    "    }\n"
    "\n"
    "    public function area() : int32 { return $this->side * $this->side; }\n"
    "}\n"
    "\n"
    "public function favourite() : paint { return .green; }\n"
    "\n"
    "#[available: \"0.2\"]\n"
    "public function shine() : int32 { return 42; }\n";

const char *k_app_source =
    "function name_of(widgets::paint $p) : string\n"
    "{\n"
    "    return match ($p) { .red => 'red', .blue => 'blue', else => 'new' };\n"
    "}\n"
    "\n"
    "widgets::Square $s = widgets::Square(3);\n"
    "int32 $area = $s->area();\n"
    "string $fav = name_of(widgets::favourite());\n"
    "echo \"area {$area} fav {$fav}\\n\";\n"
    "if (std::framework::available('widgets', '0.2')) {\n"
    "    int32 $shine = widgets::shine();\n"
    "    echo \"shine {$shine}\\n\";\n"
    "}\n"
    "else {\n"
    "    echo \"no shine\\n\";\n"
    "}\n";

// a framework built twice, its interfaces kept, and an SDK holding the newest
class Shipped : public EchoTests::FrameworkProject
{
public:
    explicit Shipped(const std::string &name) :
        EchoTests::FrameworkProject("framework_evolution", name, "widgets")
    {}

    // builds the framework at `version` and keeps what it wrote under `kept`
    void release(const std::string &version, const std::string &source, const fs::path &kept)
    {
        write_file(framework() / "module.eco", framework_manifest(version));
        write_file(framework() / "src/widgets.eco", source);

        const ProcessResult built = build_framework();
        INFO(built.output);
        REQUIRE(built.exit_code == 0);
        REQUIRE(EchoTests::file_exists(built_interface() / "module.eco"));
        REQUIRE(EchoTests::file_exists(built_interface() / image_name()));
        keep_interface(kept);
    }

    void write_app(const std::string &minimum) const
    {
        FrameworkProject::write_app(minimum, k_app_source);
    }
};

};

TEST_CASE("a framework's build writes an interface with only the bodies a program compiles in", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("interface");
    shipped.release("0.1.0", k_version_one, shipped.root() / "kept");

    const std::string manifest = read_text(shipped.root() / "kept/module.eco");
    REQUIRE(contains(manifest, "#[target: framework { name: \"widgets\", abi: 1 }]"));
    REQUIRE(contains(manifest, "#[interface: \"" + shipped.image_name() + "\"]"));

    // a body left out keeps its lines, so the constructor's six still end on the eighteenth
    const std::string source = read_text(shipped.root() / "kept/src/widgets.eco");
    REQUIRE(contains(source, "public function area() : int32 ;"));
    REQUIRE(contains(source, "public function favourite() : paint ;"));
    REQUIRE_FALSE(contains(source, "return"));

    size_t lines = 0;
    for (char c : source) {
        lines += c == '\n' ? 1 : 0;
    }

    size_t written = 0;
    for (char c : std::string(k_version_one)) {
        written += c == '\n' ? 1 : 0;
    }

    REQUIRE(lines == written);
#endif
}

TEST_CASE("a program built against an interface runs on the later image it was never linked against", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("sdk");
    shipped.release("0.1.0", k_version_one, shipped.root() / "v1");
    shipped.release("0.2.0", k_version_two, shipped.sdk() / "widgets.ecoi");

    shipped.write_app("0.1");
    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const ProcessResult on_two = shipped.run_app();
    INFO(on_two.output);
    REQUIRE(contains(on_two.output, "area 9 fav new"));
    REQUIRE(contains(on_two.output, "shine 42"));

    // the OS ships the older image: the program loads, and the guard keeps it off the newer function
    shipped.ship_image_of(shipped.root() / "v1");

    const ProcessResult on_one = shipped.run_app();
    INFO(on_one.output);
    REQUIRE(on_one.exit_code == 0);
    REQUIRE(contains(on_one.output, "area 9 fav blue"));
    REQUIRE(contains(on_one.output, "no shine"));
#endif
}

TEST_CASE("a call to a framework function newer than the oldest framework supported needs a guard", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("guard");
    shipped.release("0.2.0", k_version_two, shipped.sdk() / "widgets.ecoi");
    shipped.write_app("0.1");
    write_file(shipped.app() / "src/main.eco", "int32 $s = widgets::shine();\necho $s;\n");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "since 0.2"));
    REQUIRE(contains(built.output, "std::framework::available('widgets', '0.2')"));

    // a program for 0.2 and newer calls it as it calls anything else
    shipped.write_app("0.2");
    write_file(shipped.app() / "src/main.eco", "int32 $s = widgets::shine();\necho $s;\n");
    const ProcessResult newer = shipped.build_app();
    INFO(newer.output);
    REQUIRE(newer.exit_code == 0);
#endif
}

TEST_CASE("a shipped body calls newer framework API only behind a guard or as new itself", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    // each program compiles `glow` in, and may run on 0.1, which has no `shine` to call
    Shipped shipped("shipped_guard");
    write_file(shipped.framework() / "module.eco", framework_manifest("0.2.0"));
    write_file(shipped.framework() / "src/widgets.eco", std::string(k_version_two)
        + "\n#[inline]\npublic function glow() : int32 { return shine(); }\n");

    const ProcessResult refused = shipped.build_framework();
    INFO(refused.output);
    REQUIRE(refused.exit_code != 0);
    REQUIRE(contains(refused.output, "'glow' is compiled into each program that calls it"));
    REQUIRE(contains(refused.output, "std::framework::available('widgets', '0.2')"));

    write_file(shipped.framework() / "src/widgets.eco", std::string(k_version_two)
        + "\n#[available: \"0.2\"]\n#[inline]\npublic function glow() : int32 { return shine(); }\n"
        + "\n#[inline]\npublic function gleam() : int32\n{\n"
        + "    if (std::framework::available('widgets', '0.2')) {\n        return shine();\n    }\n\n    return 0;\n}\n");

    const ProcessResult built = shipped.build_framework();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
#endif
}

TEST_CASE("an inline function of an interface owes the body each program compiles in", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("interface_inline_body");
    shipped.release("0.2.0", k_version_two, shipped.sdk() / "widgets.ecoi");

    // a cut body is the image's; an `#[inline]` one would be nobody's
    const fs::path interface_source = shipped.sdk() / "widgets.ecoi/src/widgets.eco";
    write_file(interface_source, read_text(interface_source) + "\n#[inline]\npublic function glow() : int32;\n");
    shipped.EchoTests::FrameworkProject::write_app("0.2", "echo widgets::favourite() == widgets::paint::green;\n");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "glow"));
    REQUIRE(contains(built.output, "was declared but never given a body"));
    REQUIRE_FALSE(contains(built.output, "'favourite"));
#endif
}

TEST_CASE("available asks about a framework and a version both written out", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("available_args");
    shipped.release("0.2.0", k_version_two, shipped.sdk() / "widgets.ecoi");
    shipped.write_app("0.1");
    write_file(shipped.app() / "src/main.eco",
        "string $fw = 'widgets';\n"
        "if (std::framework::available($fw, '0.2')) { echo 1; }\n"
        "if (std::framework::available('widgets', '0.x')) { echo 2; }\n"
        "if (std::framework::available('gadgets', '1')) { echo 3; }\n");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "the framework 'available' asks about must be a string literal"));
    REQUIRE(contains(built.output, "'0.x' is not a framework version"));
    REQUIRE(contains(built.output, "'gadgets' is no framework this program compiles in or links"));
    REQUIRE_FALSE(contains(built.output, "Internal"));
#endif
}

TEST_CASE("abi diff lets a later interface add, and refuses what a program could not survive", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("diff");
    shipped.release("0.1.0", k_version_one, shipped.root() / "v1");
    shipped.release("0.2.0", k_version_two, shipped.root() / "v2");

    const ProcessResult added = shipped.echoc(
        "abi diff " + EchoTests::quoted(shipped.root() / "v1") + " " + EchoTests::quoted(shipped.root() / "v2")
    );
    INFO(added.output);
    REQUIRE(added.exit_code == 0);
    REQUIRE(contains(added.output, "change  widgets::paint::green was added"));
    REQUIRE(contains(added.output, "change  widgets::shine() was added"));
    REQUIRE_FALSE(contains(added.output, "break"));

    // back from v2 to v1 drops what v2 added
    const ProcessResult dropped = shipped.echoc(
        "abi diff " + EchoTests::quoted(shipped.root() / "v2") + " " + EchoTests::quoted(shipped.root() / "v1")
    );
    INFO(dropped.output);
    REQUIRE(dropped.exit_code == 1);
    REQUIRE(contains(dropped.output, "break   widgets::shine() was removed"));
    REQUIRE(contains(dropped.output, "break   widgets::paint::green was removed"));
#endif
}

namespace
{

// one breaking edit per row the diff once missed: a receiver's const, a label, an inline array's
// length, a frozen case's payload, an extern interface's slot order
std::string symbol_source(bool later)
{
    return std::string("namespace widgets;\n"
        "\n"
        "#[frozen]\n"
        "public struct Grid\n"
        "{\n")
        + (later ? "    public int32[8] $cells;\n" : "    public int32[4] $cells;\n")
        + "}\n"
        "\n"
        "#[frozen]\n"
        "public enum mark\n"
        "{\n"
        + (later ? "    case dot(int64 $r);\n" : "    case dot(int32 $r);\n")
        + "}\n"
        "\n"
        "public class Square\n"
        "{\n"
        "    private int32 $side;\n"
        "\n"
        "    constructor(int32 $side) { $this->side = $side; }\n"
        "\n"
        + (later ? "    public const function area() : int32 { return $this->side * $this->side; }\n"
                 : "    public function area() : int32 { return $this->side * $this->side; }\n")
        + (later ? "    public function scaled(times: int32 $n) : int32 { return $this->side * $n; }\n"
                 : "    public function scaled(by: int32 $n) : int32 { return $this->side * $n; }\n")
        + "}\n"
        "\n"
        "public extern interface plugin\n"
        "{\n"
        + (later ? "    function second(int32 $x) : int32;\n    function first(int32 $x) : int32;\n"
                 : "    function first(int32 $x) : int32;\n    function second(int32 $x) : int32;\n")
        + "}\n";
}

};

TEST_CASE("abi diff sees a change to a symbol that leaves its parameter types alone", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("symbols");
    shipped.release("0.1.0", symbol_source(false), shipped.root() / "v1");
    shipped.release("0.2.0", symbol_source(true), shipped.root() / "v2");

    const ProcessResult diffed = shipped.echoc(
        "abi diff " + EchoTests::quoted(shipped.root() / "v1") + " " + EchoTests::quoted(shipped.root() / "v2")
    );
    INFO(diffed.output);
    REQUIRE(diffed.exit_code == 1);
    REQUIRE(contains(diffed.output, "break   widgets::Square::area() was removed"));
    REQUIRE(contains(diffed.output, "break   widgets::Square::scaled(by: int32) was removed"));
    REQUIRE(contains(diffed.output, "the fields of widgets::Grid moved"));
    REQUIRE(contains(diffed.output, "widgets::mark::dot holds another payload"));
    REQUIRE(contains(diffed.output, "the requirements of widgets::plugin changed"));
#endif
}

namespace
{

// what a program compiled in beside the fields: one line for each version, and what the diff says of it
struct Baked
{
    const char *was;
    const char *now;
    const char *said;
};

const Baked k_baked[] = {
    { "#[frozen] public enum slot { case none; case one(int64 $x); }",
      "#[frozen] public enum slot { case none; indirect case one(int64 $x); }",
      "break   widgets::slot::one is 'indirect' now" },
    { "#[frozen] public struct Total { public int32 $a; public static int32 $n = 1; }",
      "#[frozen] public struct Total { public int32 $a; public static int64 $n = 1; }",
      "break   widgets::Total::$n has another type" },
    { "#[frozen] public struct Ends { public int32 $a; }",
      "#[frozen] public struct Ends { public int32 $a; destructor() { $this->a = 0; } }",
      "break   widgets::Ends has a destructor now" },
    { "#[frozen] public struct Copied { public int32 $a; constructor(int32 $a) { $this->a = $a; } constructor(const Copied& $o) { $this->a = 0; } }",
      "#[frozen] public struct Copied { public int32 $a; constructor(int32 $a) { $this->a = $a; } }",
      "break   widgets::Copied has no copy constructor any more" },
    { "#[frozen] public struct Once { public int32 $a; }",
      "#[frozen] #[unique] public struct Once { public int32 $a; }",
      "break   widgets::Once is declared otherwise: 'unique' differs" },
    { "public class Shared { constructor() {} }",
      "#[atomic] public class Shared { constructor() {} }",
      "break   widgets::Shared is declared otherwise: 'atomic' differs" },
    { "#[frozen] public struct Made { public int32 $a; }",
      "#[frozen] public struct Made { public int32 $a; init { if ($this->a == 3) { die('three'); } } }",
      "break   widgets::Made has an 'init' now" },
    { "public interface Named { function name() : int32; } #[frozen] public struct Tag : Named { public int32 $a; public function name() : int32 { return 1; } }",
      "public interface Named { function name() : int32; } #[frozen] public struct Tag { public int32 $a; public function name() : int32 { return 1; } }",
      "break   widgets::Tag is no 'widgets::Named' any more" },
    { "#[frozen] public struct Two { public string $a; public string $b; public function part() : string& { return $this->a; } }",
      "#[frozen] public struct Two { public string $a; public string $b; public function part() : string& { return $this->b; } }",
      "break   widgets::Two::part() answers another place of its receiver" },
    { "#[frozen] public struct Out { public string $a; public string $b; public function take(mv $this) : string { return mv $this->a; } }",
      "#[frozen] public struct Out { public string $a; public string $b; public function take(mv $this) : string { return mv $this->b; } }",
      "break   widgets::Out::take() takes something else out of its receiver" },
    { "#[frozen] struct Inner { public int32 $a; } #[frozen] public struct Outer { private Inner $i = Inner(1); }",
      "#[frozen] struct Inner { public int64 $a; } #[frozen] public struct Outer { private Inner $i = Inner(1); }",
      "break   the fields of widgets::Inner moved" },
    { "public enum hue : int32 { case red = 1; map wire : int32 { .red = 10; } }",
      "public enum hue : int32 { case red = 1; map wire : int32 { .red = 11; } }",
      "change  widgets::hue::wire of 'red' is 11 now, and was 10" },
    { "#[inline] public function twice(int32 $x) : int32 { return $x * 2; }",
      "#[inline] public function twice(int32 $x) : int32 { return $x + $x; }",
      "change  the body of widgets::twice(int32) changed" },
    { "#[frozen] public struct Grown<T> { public T $v; public int32 $n; init { $this->n = 4; } }",
      "#[frozen] public struct Grown<T> { public T $v; public int32 $n; init { $this->n = 5; } }",
      "change  the 'init' of widgets::Grown changed" },
    { "public interface Sided { const function a() : int32; const function b() : int32 { return $this->a() * 2; } }",
      "public interface Sided { const function a() : int32; const function b() : int32 { return $this->a() * 3; } }",
      "change  the body of widgets::Sided::b() const changed" },
};

};

TEST_CASE("abi diff compares everything a program compiled in", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    std::string was = "namespace widgets;\n";
    std::string now = was;

    for (const Baked &one : k_baked) {
        was += std::string(one.was) + "\n";
        now += std::string(one.now) + "\n";
    }

    Shipped shipped("baked");
    shipped.release("0.1.0", was, shipped.root() / "v1");
    shipped.release("0.2.0", now, shipped.root() / "v2");

    const ProcessResult diffed = shipped.echoc(
        "abi diff " + EchoTests::quoted(shipped.root() / "v1") + " " + EchoTests::quoted(shipped.root() / "v2")
    );
    INFO(diffed.output);
    REQUIRE(diffed.exit_code == 1);

    for (const Baked &one : k_baked) {
        INFO(one.said);
        CHECK(contains(diffed.output, one.said));
    }

    const ProcessResult same = shipped.echoc(
        "abi diff " + EchoTests::quoted(shipped.root() / "v1") + " " + EchoTests::quoted(shipped.root() / "v1")
    );
    INFO(same.output);
    REQUIRE(same.exit_code == 0);
    REQUIRE(contains(same.output, "no change a program can see"));
#endif
}

namespace
{

// a container whose add answers the view it was given, the UIKit shape: generic over a resilient class
std::string group_source(bool later)
{
    return std::string("namespace widgets;\n"
        "\n"
        "public interface View\n"
        "{\n"
        "    function name() : string;\n"
        "}\n"
        "\n"
        "public class Text : View\n"
        "{\n")
        + (later ? "    private float64 $weight = 2.5;\n" : "")
        + "    private string $words;\n"
        "\n"
        "    constructor(string $words) { $this->words = $words; }\n"
        "\n"
        "    public function name() : string { return $this->words; }\n"
        "\n"
        "    public function shout() : string { return \"{$this->words}!\"; }\n"
        "}\n"
        "\n"
        "public class Group\n"
        "{\n"
        + (later ? "    private string $label = 'group';\n" : "")
        + "    private array<View> $children = [];\n"
        "\n"
        "    constructor() {}\n"
        "\n"
        "    public function append(View $child) : void { $this->children[] = $child; }\n"
        "\n"
        "    public function add<V : View>(V $child) : V\n"
        "    {\n"
        "        $this->append($child);\n"
        "        return $child;\n"
        "    }\n"
        "\n"
        "    public function count() : int32 { return $this->children->count() as int32; }\n"
        "}\n";
}

};

TEST_CASE("a generic method of a framework class ships its body and survives a later layout", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("generic_method");
    shipped.release("0.1.0", group_source(false), shipped.sdk() / "widgets.ecoi");

    write_file(shipped.app() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[requires: \"widgets\" { version: \"0.1\", source: sdk }]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");
    write_file(shipped.app() / "src/main.eco",
        "$g = widgets::Group();\n"
        "$t = $g->add(widgets::Text('hi'));\n"
        "string $shout = $t->shout();\n"
        "int32 $count = $g->count();\n"
        "echo \"{$shout} {$count}\\n\";\n");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    // the later image moves both classes' fields; the program's copy of add calls only append
    shipped.release("0.2.0", group_source(true), shipped.root() / "v2");
    shipped.ship_image_of(shipped.root() / "v2");

    const ProcessResult ran = shipped.run_app();
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(contains(ran.output, "hi! 1"));
#endif
}

TEST_CASE("a generic method of a framework class that reads a field is refused where it is compiled in", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    // the framework's own build checks a generic's written types; calls and field reads settle per
    // instance, so the program that compiles it in is the one refused
    Shipped shipped("generic_method_field");
    std::string source = group_source(false);
    const std::string calls = "        $this->append($child);\n";
    source.replace(source.find(calls), calls.size(), "        $this->children[] = $child;\n");
    shipped.release("0.1.0", source, shipped.sdk() / "widgets.ecoi");

    write_file(shipped.app() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[requires: \"widgets\" { version: \"0.1\", source: sdk }]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");
    write_file(shipped.app() / "src/main.eco",
        "$g = widgets::Group();\n"
        "$t = $g->add(widgets::Text('hi'));\n"
        "echo $t->shout();\n");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "reads the field 'children' of 'Group'"));
#endif
}

TEST_CASE("the system interface of a framework is for programs built from its source", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    // an unfrozen struct and a function taking it: refused on the surface, allowed as #[spi]
    const char *source =
        "namespace widgets;\n"
        "\n"
        "#[spi]\n"
        "public struct Wire\n"
        "{\n"
        "    public int32 $n = 0;\n"
        "}\n"
        "\n"
        "#[spi]\n"
        "public function send(Wire $w) : int32 { return $w->n * 2; }\n"
        "\n"
        "#[spi]\n"
        "public enum Op\n"
        "{\n"
        "    case open;\n"
        "    case close;\n"
        "}\n"
        "\n"
        "public function area() : int32 { return 9; }\n";

    Shipped shipped("spi");
    shipped.release("0.1.0", source, shipped.sdk() / "widgets.ecoi");

    // an spi enum grows only with the source its programs are built from, so their matches stay exhaustive
    const char *calls =
        "int32 $sent = widgets::send(widgets::Wire(21));\n"
        "echo \"sent {$sent}\\n\";\n"
        "widgets::Op $op = .close;\n"
        "int32 $code = match ($op) {\n"
        "    .open => 1,\n"
        "    .close => 2,\n"
        "};\n"
        "echo \"op {$code}\\n\";\n";

    // the operating system's own program, built from the framework's source
    write_file(shipped.root() / "system/module.eco",
        "#[module: \"system\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[depends: [\"../widgets\"]]\n"
        "#[target: exe { name: \"system\", entry: \"src/main.eco\" }]\n");
    write_file(shipped.root() / "system/src/main.eco", calls);

    const ProcessResult system = shipped.echoc("build", shipped.root() / "system");
    INFO(system.output);
    REQUIRE(system.exit_code == 0);
    const ProcessResult ran = EchoTests::run_binary(shipped.root() / "system/ecobuild/system");
    INFO(ran.output);
    REQUIRE(contains(ran.output, "sent 42"));
    REQUIRE(contains(ran.output, "op 2"));

    // a program built from the SDK
    write_file(shipped.app() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[requires: \"widgets\" { version: \"0.1\", source: sdk }]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");
    write_file(shipped.app() / "src/main.eco", calls);

    const ProcessResult refused = shipped.build_app();
    INFO(refused.output);
    REQUIRE(refused.exit_code != 0);
    REQUIRE(contains(refused.output, "'send' is the system interface of 'widgets'"));
    REQUIRE(contains(refused.output, "'widgets::Op' is the system interface of 'widgets'"));
    REQUIRE(contains(refused.output, "writes 'spi: true'"));

    // a program that asks for it, knowing it promises nothing
    write_file(shipped.app() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[requires: \"widgets\" { version: \"0.1\", source: sdk, spi: true }]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");

    const ProcessResult asked = shipped.build_app();
    INFO(asked.output);
    REQUIRE(asked.exit_code == 0);
    const ProcessResult asked_ran = shipped.run_app();
    INFO(asked_ran.output);
    REQUIRE(contains(asked_ran.output, "sent 42"));
    REQUIRE(contains(asked_ran.output, "op 2"));

    // and abi diff promises nothing about it: a later version drops all of it
    shipped.release("0.1.0", source, shipped.root() / "v1");
    shipped.release("0.2.0", "namespace widgets;\n\npublic function area() : int32 { return 9; }\n", shipped.root() / "v2");
    const ProcessResult diff = shipped.echoc(
        "abi diff " + EchoTests::quoted(shipped.root() / "v1") + " " + EchoTests::quoted(shipped.root() / "v2")
    );
    INFO(diff.output);
    REQUIRE(diff.exit_code == 0);
    REQUIRE_FALSE(contains(diff.output, "send"));
    REQUIRE_FALSE(contains(diff.output, "Wire"));
#endif
}

TEST_CASE("spi is asked of an sdk requirement only", "[framework]")
{
    Shipped shipped("spi_source");
    write_file(shipped.app() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[requires: \"widgets\" { version: \"0.1\", source: git \"https://example.invalid/w\", spi: true }]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");
    write_file(shipped.app() / "src/main.eco", "echo 'x';\n");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "only an 'sdk' requirement reaches a framework"));
}

TEST_CASE("an sdk requirement names a framework version, not a range", "[framework]")
{
    Shipped shipped("sdk_range");
    shipped.write_app("^0.1");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "'^0.1' is not a framework version"));
}

TEST_CASE("a program built from the interface reads a framework's operators and leaves its system interface alone", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    // a frozen struct with an operator (the interface writes it bodyless); and an spi struct that owns
    // a string, which a program's own `array<T>` drops with `$deinit` without ever naming it. the
    // standard library's `T` names nothing, even when a public class holds the array
    const char *source =
        "namespace widgets;\n"
        "\n"
        "#[frozen]\n"
        "public struct Size\n"
        "{\n"
        "    public int32 $w = 0;\n"
        "    public int32 $h = 0;\n"
        "}\n"
        "\n"
        "operator (const Size& $a) == (const Size& $b) : bool\n"
        "{\n"
        "    return $a->w == $b->w && $a->h == $b->h;\n"
        "}\n"
        "\n"
        "#[spi]\n"
        "public struct Wire\n"
        "{\n"
        "    public string $label = '';\n"
        "}\n"
        "\n"
        "#[spi]\n"
        "public function batch() : array<Wire> { return [Wire('a')]; }\n"
        "\n"
        "public function square(int32 $side) : Size { return Size($side, $side); }\n"
        "\n"
        "public class Pane\n"
        "{\n"
        "    private array<Wire> $wires = [];\n"
        "    public constructor() { $this->wires->push(Wire('b')); }\n"
        "    public const function count() : int32 { return $this->wires->count() as int32; }\n"
        "}\n";

    Shipped shipped("interface_operators");
    shipped.release("0.1.0", source, shipped.sdk() / "widgets.ecoi");
    REQUIRE(contains(read_text(shipped.sdk() / "widgets.ecoi" / "src/widgets.eco"), "operator"));

    write_file(shipped.app() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[requires: \"widgets\" { version: \"0.1\", source: sdk }]\n"
        "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");
    write_file(shipped.app() / "src/main.eco",
        "bool $same = widgets::square(3) == widgets::Size(3, 3);\n"
        "$pane = widgets::Pane();\n"
        "int32 $n = $pane->count();\n"
        "echo \"same {$same} {$n}\\n\";\n");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
    const ProcessResult ran = shipped.run_app();
    INFO(ran.output);
    REQUIRE(contains(ran.output, "same true 1"));
#endif
}

TEST_CASE("a closure written inside an available guard is inside it", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("guarded_closure");
    shipped.release("0.2.0", k_version_two, shipped.sdk() / "widgets.ecoi");
    shipped.write_app("0.1");
    write_file(shipped.app() / "src/main.eco",
        "if (std::framework::available('widgets', '0.2')) {\n"
        "    function<int32()> $f = () => widgets::shine();\n"
        "    int32 $s = $f();\n"
        "    echo \"shine {$s}\\n\";\n"
        "}\n");

    const ProcessResult built = shipped.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const ProcessResult ran = shipped.run_app();
    INFO(ran.output);
    REQUIRE(contains(ran.output, "shine 42"));
#endif
}

TEST_CASE("a framework built against another's interface guards its newer API too", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("framework_guard");
    shipped.release("0.2.0", k_version_two, shipped.sdk() / "widgets.ecoi");

    const fs::path gadgets = shipped.root() / "gadgets";
    write_file(gadgets / "module.eco",
        "#[module: \"gadgets\"]\n"
        "#[version: \"1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[requires: \"widgets\" { version: \"0.1\", source: sdk }]\n"
        "#[target: framework { name: \"gadgets\", abi: 1 }]\n");
    write_file(
        gadgets / "src/gadgets.eco",
        "namespace gadgets;\n\npublic function glow() : int32 { return widgets::shine(); }\n"
    );

    const ProcessResult built = shipped.echoc("build", gadgets, { { "ECHO_SDK", shipped.sdk().string() } });
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "std::framework::available('widgets', '0.2')"));
#endif
}

TEST_CASE("run and test link an interface's image, and the jit refuses it", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    // the interface's sources have no bodies, so an answer at all is the image's
    Shipped shipped("run_interface");
    shipped.release("0.2.0", k_version_two, shipped.sdk() / "widgets.ecoi");
    shipped.write_app("0.1");
    write_file(shipped.app() / "src/check.eco",
        "test a_square_is_answered_by_the_image\n"
        "{\n"
        "    assert(widgets::Square(3)->area() == 9);\n"
        "}\n");

    const std::vector<std::pair<std::string, std::string>> sdk = { { "ECHO_SDK", shipped.sdk().string() } };

    const ProcessResult ran = shipped.echoc("run", shipped.app(), sdk);
    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(contains(ran.output, "area 9 fav new"));
    REQUIRE(contains(ran.output, "shine 42"));

    const ProcessResult tested = shipped.echoc("test", shipped.app(), sdk);
    INFO(tested.output);
    REQUIRE(tested.exit_code == 0);
    REQUIRE(contains(tested.output, "a_square_is_answered_by_the_image"));

    // the jit binds nothing to an image
    const ProcessResult jitted = shipped.echoc("run --explain prune", shipped.app(), sdk);
    INFO(jitted.output);
    REQUIRE(jitted.exit_code != 0);
    REQUIRE(contains(jitted.output, "the framework 'widgets' is an interface"));
#endif
}

TEST_CASE("a framework is not up to date while its interface is missing the image", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("interface_image");
    shipped.release("0.1.0", k_version_one, shipped.root() / "kept");

    std::error_code ec;
    fs::remove(shipped.built_interface() / shipped.image_name(), ec);
    REQUIRE_FALSE(ec);

    const ProcessResult again = shipped.echoc("build", shipped.framework());
    INFO(again.output);
    REQUIRE(again.exit_code == 0);
    REQUIRE(EchoTests::file_exists(shipped.built_interface() / shipped.image_name()));
#endif
}

TEST_CASE("an interface ships only the sources inside its module's directory", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Shipped shipped("outside_source");
    write_file(shipped.framework() / "module.eco",
        "#[module: \"widgets\"]\n"
        "#[version: \"0.1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[sources: \"../shared/*.eco\"]\n"
        "#[target: framework { name: \"widgets\", abi: 1 }]\n");
    write_file(shipped.framework() / "src/widgets.eco", k_version_one);
    write_file(shipped.root() / "shared/util.eco", "namespace widgets;\n\npublic function util() : int32 { return 1; }\n");

    const ProcessResult built = shipped.echoc("build", shipped.framework());
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "so the interface of 'widgets' cannot ship it"));
    REQUIRE_FALSE(EchoTests::file_exists(shipped.framework() / "ecobuild/shared/util.eco"));
#endif
}
