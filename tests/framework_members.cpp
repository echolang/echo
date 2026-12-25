#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

#include "framework_project.h"
#include "subprocess.h"

// a framework of several modules: one image, `internal` across its members, an interface written
// member by member. what a shipped body may name, a type a later version added, and the values a
// program bakes in that `abi diff` has to say.
//
// subprocess tests. framework_evolution.cpp is the single-module half

namespace fs = std::filesystem;

namespace
{

using EchoTests::contains;
using EchoTests::ProcessResult;
using EchoTests::read_text;
using EchoTests::write_file;

const char *k_paint =
    "namespace paint;\n"
    "\n"
    "function base() : int32 { return 100; }\n";

const char *k_layout =
    "namespace layout;\n"
    "\n"
    "internal function gap() : int32 { return 4; }\n"
    "\n"
    "public class Row\n"
    "{\n"
    "    private int32 $w;\n"
    "\n"
    "    constructor(int32 $w)\n"
    "    {\n"
    "        $this->w = $w + paint::base();\n"
    "    }\n"
    "\n"
    "    public function width() : int32 { return $this->w; }\n"
    "}\n";

const char *k_ui =
    "namespace ui;\n"
    "\n"
    "public const LIMIT = 10;\n"
    "\n"
    "public function make(int32 $n) : layout::Row { return layout::Row($n + layout::gap()); }\n"
    "\n"
    "public function pad(int32 $n = 2) : int32 { return $n + LIMIT; }\n";

// `ui`, a framework over `layout`, itself over `paint`, and an app built against its interface
class Members : public EchoTests::FrameworkProject
{
public:
    explicit Members(const std::string &name) :
        EchoTests::FrameworkProject("framework_members", name, "ui")
    {
        write_file(root() / "paint/module.eco", "#[module: \"paint\"]\n#[sources: \"src/*.eco\"]\n");
        write_file(root() / "paint/src/paint.eco", k_paint);
        const std::string layout_manifest =
            "#[module: \"layout\"]\n#[sources: \"src/*.eco\"]\n#[depends: \"../paint\"]\n";
        write_file(root() / "layout/module.eco", layout_manifest);
        write_file(root() / "layout/src/layout.eco", k_layout);
        write_ui("1.0", k_ui);
    }

    void write_ui(const std::string &version, const std::string &source)
    {
        write_file(framework() / "module.eco",
            "#[module: \"ui\"]\n"
            "#[version: \"" + version + "\"]\n"
            "#[sources: \"src/*.eco\"]\n"
            "#[depends: \"../layout\"]\n"
            "#[target: framework { name: \"ui\", abi: 1 }]\n");
        write_file(framework() / "src/ui.eco", source);
    }

    // builds the framework and keeps what it wrote under `kept`
    void release(const fs::path &kept)
    {
        const ProcessResult built = build_framework();
        INFO(built.output);
        REQUIRE(built.exit_code == 0);
        keep_interface(kept);
    }
};

};

TEST_CASE("a framework of several modules is one image, and its interface is a module per member", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("image");
    members.release(members.sdk() / "ui.ecoi");

    const fs::path shipped = members.sdk() / "ui.ecoi";
    REQUIRE(contains(read_text(shipped / "module.eco"), "#[depends: \"layout\"]"));
    REQUIRE(contains(read_text(shipped / "module.eco"), "#[interface: \"" + members.image_name() + "\"]"));
    REQUIRE(contains(read_text(shipped / "layout/module.eco"), "#[depends: \"../paint\"]"));
    REQUIRE(contains(read_text(shipped / "layout/module.eco"), "#[interface: member]"));
    REQUIRE(contains(read_text(shipped / "paint/module.eco"), "#[interface: member]"));

    // a member's bodies are the image's too
    REQUIRE(contains(read_text(shipped / "layout/src/layout.eco"), "public function width() : int32 ;"));

    members.write_app("1.0", "layout::Row $r = ui::make(1);\nint32 $w = $r->width();\necho \"width {$w}\\n\";\n");
    const ProcessResult built = members.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const ProcessResult ran = members.run_app();
    INFO(ran.output);
    REQUIRE(contains(ran.output, "width 105"));
#endif
}

TEST_CASE("internal reaches every module of a framework and no program linking it", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("internal");
    members.release(members.sdk() / "ui.ecoi");

    members.write_app("1.0", "int32 $g = layout::gap();\necho $g;\n");
    const ProcessResult built = members.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "'layout::gap()' is internal to the framework 'ui'"));
#endif
}

TEST_CASE("a module is compiled into one framework", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("two");
    write_file(members.root() / "other/module.eco",
        "#[module: \"other\"]\n#[sources: \"src/*.eco\"]\n#[depends: \"../paint\"]\n"
        "#[target: framework { name: \"other\", abi: 1 }]\n");
    write_file(members.root() / "other/src/other.eco", "namespace other;\n");
    write_file(members.root() / "both/module.eco",
        "#[module: \"both\"]\n#[sources: \"src/*.eco\"]\n#[depends: \"../ui\"]\n#[depends: \"../other\"]\n"
        "#[target: exe { name: \"both\", entry: \"src/main.eco\" }]\n");
    write_file(members.root() / "both/src/main.eco", "echo 'x';\n");

    const ProcessResult built = members.echoc("build", members.root() / "both");
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "'paint' is compiled into both the framework"));
#endif
}

TEST_CASE("a framework's surface and the bodies it ships promise only layouts it keeps", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("layouts");
    members.write_ui("1.0", std::string(k_ui) +
        "\n"
        "struct Cell\n"
        "{\n"
        "    public int32 $a;\n"
        "}\n"
        "\n"
        "public function cell() : Cell { return Cell(1); }\n"
        "\n"
        "#[inline]\n"
        "public function shipped() : int32 { return layout::gap(); }\n"
        "\n"
        "#[frozen]\n"
        "public struct Holder\n"
        "{\n"
        "    public Cell $c;\n"
        "}\n");

    const ProcessResult built = members.build_framework();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "'cell' is part of the framework's surface and passes 'ui::Cell' by value"));
    REQUIRE(contains(built.output, "its field '$c' holds 'ui::Cell', whose layout is not promised"));
    REQUIRE(contains(built.output, "it calls 'gap', which is not public"));
#endif
}

TEST_CASE("a generic a program instantiates is checked where it is compiled in", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("generic");
    members.write_ui("1.0", std::string(k_ui) + "\npublic function peek<T>(T $x) : int32 { return layout::gap(); }\n");
    members.release(members.sdk() / "ui.ecoi");

    members.write_app("1.0", "int32 $p = ui::peek(3);\necho $p;\n");
    const ProcessResult built = members.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "'peek' of the framework 'ui' is compiled into each program that calls it"));
    REQUIRE(contains(built.output, "it calls 'gap', which is not public"));
#endif
}

TEST_CASE("a function a framework names by address is held to what a call of it is", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("address");
    members.write_ui("1.0", std::string(k_ui) +
        "\n"
        "#[inline]\n"
        "public function shipped() : extern function<int32()> { return &layout::gap; }\n");

    const ProcessResult shipped = members.build_framework();
    INFO(shipped.output);
    REQUIRE(shipped.exit_code != 0);
    REQUIRE(contains(shipped.output, "it calls 'gap', which is not public"));

    members.write_ui("1.1", std::string(k_ui) +
        "\n"
        "#[available: \"1.1\"]\n"
        "public function later() : int32 { return 7; }\n");
    members.release(members.sdk() / "ui.ecoi");

    members.write_app("1.0", "extern function<int32()> $f = &ui::later;\nint32 $n = $f();\necho $n;\n");
    const ProcessResult unguarded = members.build_app();
    INFO(unguarded.output);
    REQUIRE(unguarded.exit_code != 0);
    REQUIRE(contains(unguarded.output, "'later' is in 'ui' since 1.1"));
#endif
}

TEST_CASE("a type a later framework added is available with its members", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("available");
    members.release(members.root() / "v10");

    write_file(members.root() / "layout/src/layout.eco", std::string(k_layout) +
        "\n"
        "#[available: \"1.1\"]\n"
        "public class Fancy\n"
        "{\n"
        "    private int32 $v;\n"
        "\n"
        "    constructor() { $this->v = 7; }\n"
        "\n"
        "    public function value() : int32 { return $this->v; }\n"
        "}\n");
    members.write_ui("1.1", k_ui);
    members.release(members.sdk() / "ui.ecoi");

    members.write_app("1.0", "layout::Fancy $f = layout::Fancy();\necho $f->value();\n");
    const ProcessResult unguarded = members.build_app();
    INFO(unguarded.output);
    REQUIRE(unguarded.exit_code != 0);
    REQUIRE(contains(unguarded.output, "'Fancy' is in 'ui' since 1.1"));
    REQUIRE(contains(unguarded.output, "'value' is in 'ui' since 1.1"));

    members.write_app("1.0",
        "if (std::framework::available('ui', '1.1')) {\n"
        "    layout::Fancy $f = layout::Fancy();\n"
        "    int32 $v = $f->value();\n"
        "    echo \"fancy {$v}\\n\";\n"
        "}\n"
        "else {\n"
        "    echo \"plain\\n\";\n"
        "}\n");
    const ProcessResult built = members.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const ProcessResult on_new = members.run_app();
    INFO(on_new.output);
    REQUIRE(contains(on_new.output, "fancy 7"));

    // the older image has no Fancy: the program still loads
    members.ship_image_of(members.root() / "v10");

    const ProcessResult on_old = members.run_app();
    INFO(on_old.output);
    REQUIRE(on_old.exit_code == 0);
    REQUIRE(contains(on_old.output, "plain"));
#endif
}

TEST_CASE("abi diff says which values a program built before keeps", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("values");
    members.release(members.root() / "v1");

    std::string later = k_ui;
    later.replace(later.find("LIMIT = 10"), 10, "LIMIT = 20");
    later.replace(later.find("$n = 2"), 6, "$n = 3");
    members.write_ui("1.1", later);
    const std::string layout = std::string(k_layout) + "\npublic function extra() : int32 { return 1; }\n";
    write_file(members.root() / "layout/src/layout.eco", layout);
    members.release(members.root() / "v2");

    const std::string asked =
        "abi diff " + EchoTests::quoted(members.root() / "v1") + " " + EchoTests::quoted(members.root() / "v2");
    const ProcessResult diff = members.echoc(asked);
    INFO(diff.output);
    REQUIRE(diff.exit_code == 0);
    REQUIRE(contains(diff.output, "change  ui::LIMIT is 20 now, and was 10: a program built before keeps 10"));
    const std::string kept_default =
        "change  the default of 'n' in ui::pad(int32) is 3 now, and was 2: a program built before keeps passing 2";
    REQUIRE(contains(diff.output, kept_default));
    REQUIRE(contains(diff.output, "change  layout::extra() was added"));
#endif
}

namespace
{

// a member only the framework names, `glyph`, whose enum the framework offers under its own name
const char *k_glyph =
    "namespace glyph;\n"
    "\n"
    "public enum Icon : int32\n"
    "{\n"
    "    case play = 1;\n"
    "    case stop = 2;\n"
    "}\n"
    "\n"
    "public function code(Icon $i) : int32 { return $i->value() * 10; }\n";

// a member sharing the framework's namespace: a program names its type as the framework's
const char *k_shared =
    "namespace ui;\n"
    "\n"
    "public class Label\n"
    "{\n"
    "    public constructor() {}\n"
    "\n"
    "    public function text() : string { return 'label'; }\n"
    "}\n";

void write_private(Members &members, const std::string &glyph, const std::string &ui_tail)
{
    write_file(members.root() / "glyph/module.eco", "#[module: \"glyph\"]\n#[sources: \"src/*.eco\"]\n");
    write_file(members.root() / "glyph/src/glyph.eco", glyph);
    write_file(members.root() / "shared/module.eco", "#[module: \"shared\"]\n#[sources: \"src/*.eco\"]\n");
    write_file(members.root() / "shared/src/shared.eco", k_shared);
    write_file(members.framework() / "module.eco",
        "#[module: \"ui\"]\n"
        "#[version: \"1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[depends: [\"../layout\", \"../glyph\", \"../shared\"]]\n"
        "#[target: framework { name: \"ui\", abi: 1, private: [\"glyph\"] }]\n");
    write_file(members.framework() / "src/ui.eco", std::string(k_ui) +
        "\n"
        "public type Symbol = glyph::Icon;\n"
        "\n"
        "public function draw(Symbol $s) : int32 { return glyph::code($s); }\n" + ui_tail);
}

};

TEST_CASE("a private member is the framework's own, and a program reaches it through what the framework offers", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("private");
    write_private(members, k_glyph, "");
    members.release(members.sdk() / "ui.ecoi");

    REQUIRE(contains(read_text(members.sdk() / "ui.ecoi/module.eco"), "private: [\"glyph\"]"));

    // through the alias: its cases, and a function taking it
    members.write_app("1.0",
        "use ui::{Symbol, Label};\n"
        "Symbol $s = .stop;\n"
        "int32 $drawn = ui::draw($s);\n"
        "int32 $played = ui::draw(Symbol::play);\n"
        "$label = Label()->text();\n"
        "echo \"drawn {$drawn} {$played} {$label}\\n\";\n");
    const ProcessResult built = members.build_app();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const ProcessResult ran = members.run_app();
    INFO(ran.output);
    REQUIRE(contains(ran.output, "drawn 20 10 label"));

    // by its own name
    members.write_app("1.0", "glyph::Icon $i = .play;\necho ui::draw($i);\n");
    const ProcessResult named = members.build_app();
    INFO(named.output);
    REQUIRE(named.exit_code != 0);
    REQUIRE(contains(named.output, "a module private to the framework 'ui'"));

    members.write_app("1.0", "echo glyph::code(ui::Symbol::play);\n");
    const ProcessResult called = members.build_app();
    INFO(called.output);
    REQUIRE(called.exit_code != 0);
    REQUIRE(contains(called.output, "a module private to the framework 'ui'"));
#endif
}

TEST_CASE("a framework lists only its own members as private", "[framework]")
{
    Members members("private_unknown");
    write_private(members, k_glyph, "");
    write_file(members.framework() / "module.eco",
        "#[module: \"ui\"]\n"
        "#[version: \"1.0\"]\n"
        "#[sources: \"src/*.eco\"]\n"
        "#[depends: [\"../layout\", \"../glyph\", \"../shared\"]]\n"
        "#[target: framework { name: \"ui\", abi: 1, private: [\"nowhere\"] }]\n");

    const ProcessResult built = members.build_framework();
    INFO(built.output);
    REQUIRE(built.exit_code != 0);
    REQUIRE(contains(built.output, "'nowhere' is not one of its member modules"));
}

TEST_CASE("abi diff holds a private member to what the framework offers of it", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("private_diff");
    write_private(members, std::string(k_glyph) + "\npublic function spare() : int32 { return 1; }\n", "");
    members.release(members.root() / "v1");

    // the member drops a function nothing offers, and a case the alias does
    write_private(members,
        "namespace glyph;\n"
        "\n"
        "public enum Icon : int32\n"
        "{\n"
        "    case play = 1;\n"
        "}\n"
        "\n"
        "public function code(Icon $i) : int32 { return $i->value() * 10; }\n", "");
    members.release(members.root() / "v2");

    const ProcessResult diff = members.echoc(
        "abi diff " + EchoTests::quoted(members.root() / "v1") + " " + EchoTests::quoted(members.root() / "v2")
    );
    INFO(diff.output);
    REQUIRE(diff.exit_code == 1);
    REQUIRE(contains(diff.output, "glyph::Icon::stop was removed"));
    REQUIRE_FALSE(contains(diff.output, "spare"));
#endif
}

TEST_CASE("a framework reaching another and one of its members links the member through that framework", "[framework]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    Members members("member_of_reached");
    const fs::path deck = members.root() / "deck";
    write_file(deck / "module.eco",
        "#[module: \"deck\"]\n#[version: \"1.0\"]\n#[sources: \"src/*.eco\"]\n"
        "#[depends: \"../layout\"]\n#[depends: \"../ui\"]\n"
        "#[target: framework { name: \"deck\", abi: 1 }]\n");
    write_file(
        deck / "src/deck.eco",
        "namespace deck;\n\npublic function wide() : int32\n{\n    layout::Row $r = ui::make(1);\n    return $r->width();\n}\n"
    );

    const ProcessResult built = members.echoc("build", deck);
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const std::string manifest = read_text(deck / "ecobuild/deck.ecoi/module.eco");
    INFO(manifest);
    REQUIRE(contains(manifest, "#[requires: \"ui\" { version: \"1.0\", source: sdk }]"));
    REQUIRE(manifest.find("#[requires: \"ui\"") == manifest.rfind("#[requires: \"ui\""));
    REQUIRE_FALSE(contains(manifest, "layout"));
#endif
}
