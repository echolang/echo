#include <catch2/catch_test_macros.hpp>

#include <string>

#include "framework_project.h"
#include "subprocess.h"

// laws of a program that links a framework: what the image holds is unknown code, whatever its interface or its
// source says today. subprocess tests, a framework being a thing a manifest declares

namespace
{

using EchoTests::contains;
using EchoTests::ProcessResult;
using EchoTests::write_file;

// a framework `wid` and an app whose laws are checked against its interface, or its source
class Laws : public EchoTests::FrameworkProject
{
public:
    Laws(const std::string &name, const std::string &source) :
        EchoTests::FrameworkProject("framework_laws", name, "wid")
    {
        write_framework("0.3", source);
        const ProcessResult built = build_framework();
        INFO(built.output);
        REQUIRE(built.exit_code == 0);
        keep_interface(sdk() / "wid.ecoi");
    }

    void write_framework(const std::string &version, const std::string &source) const
    {
        write_file(framework() / "module.eco",
            "#[module: \"wid\"]\n"
            "#[version: \"" + version + "\"]\n"
            "#[sources: \"src/*.eco\"]\n"
            "#[target: framework { name: \"wid\", abi: 1 }]\n");
        write_file(framework() / "src/wid.eco", "namespace wid;\n" + source);
    }

    ProcessResult prove(const std::string &source) const
    {
        write_app("0.3", source);
        return echoc("prove", app(), { { "ECHO_SDK", sdk().string() } });
    }

    ProcessResult prove_from_source(const std::string &source) const
    {
        write_app("0.3", source);
        write_file(app() / "module.eco",
            "#[module: \"app\"]\n"
            "#[sources: \"src/*.eco\"]\n"
            "#[depends: \"../wid\"]\n"
            "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n");
        return echoc("prove", app());
    }
};

};

TEST_CASE("a body a framework's interface leaves out is not read as an empty one", "[framework][laws]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    const Laws laws(
        "cut",
        "#[frozen]\n"
        "public struct Pt\n"
        "{\n"
        "    public int32 $x = 3;\n"
        "    public int32 $y;\n"
        "\n"
        "    constructor(int32 $a)\n"
        "    {\n"
        "        $this->x = $a + 1;\n"
        "        $this->y = $a;\n"
        "    }\n"
        "}\n"
        "\n"
        "#[frozen]\n"
        "public struct Size { public int32 $w; public int32 $h; }\n"
        "\n"
        "#[inline]\n"
        "public function twice(int32 $a) : int32 { return $a + $a; }\n"
        "\n"
        "public const LIMIT = 10;\n"
        "public function clamp(int32 $n) : int32 { return $n; }\n"
    );

    // the constructor's `{}` writes nothing, and a field it leaves out is no error of the program's either
    const std::string made =
        "function pt(int32 $a) : int32 { $p = wid::Pt($a); return $p->x; }\n"
        "law pt::three(int32 $a) => pt($a) == 3;\n"
        "echo pt(4);\n";

    const ProcessResult cut = laws.prove(made);
    INFO(cut.output);
    REQUIRE(cut.exit_code != 0);
    REQUIRE_FALSE(contains(cut.output, "ConstructionLeavesFieldUnassigned"));
    REQUIRE_FALSE(contains(cut.output, "proven  main.eco::pt::three"));
    REQUIRE(contains(cut.output, "whose body is in the image of the framework 'wid'"));

    // its source beside the image is only what this version of it says
    const std::string clamped = "law same(int32 $a) => wid::clamp($a) == $a;\necho wid::clamp(1);\n";
    const ProcessResult from_source = laws.prove_from_source(clamped);
    INFO(from_source.output);
    REQUIRE(from_source.exit_code != 0);
    REQUIRE(contains(from_source.output, "whose body is in the image of the framework 'wid'"));

    // what the program compiles in is its own
    const std::string own =
        "law twice(int32 $a) => wid::twice($a) == $a + $a;\n"
        "law limit(int32 $a) where $a == 1 => wid::LIMIT == $a * 10;\n"
        "law area(wid::Size $s) => wid::Size($s->w, $s->h)->h == $s->h;\n"
        "echo wid::twice(2);\n";
    const ProcessResult kept = laws.prove(own);
    INFO(kept.output);
    REQUIRE(kept.exit_code == 0);
    REQUIRE(contains(kept.output, "3 laws proven"));
#endif
}

TEST_CASE("an init of a framework's struct is code of the image", "[framework][laws]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    const Laws laws(
        "init",
        "#[frozen]\n"
        "public struct De { public int32 $x; public int32 $y; init { $this->y = $this->x; } }\n"
        "#[frozen]\n"
        "public struct Wr { public int32 $x; public int32 $y; constructor(int32 $a) { $this->x = $a; } init { $this->y = $this->x; } }\n"
    );

    // a later image runs another one, whatever this one's interface says of it
    const ProcessResult read = laws.prove(
        "function de(int32 $a) : int32 { $p = wid::De($a); return $p->y; }\n"
        "law de::same(int32 $a) => de($a) == $a;\n"
        "$w = wid::Wr(4);\n"
        "echo de(4) + $w->y;\n"
    );
    INFO(read.output);
    REQUIRE(read.exit_code != 0);
    REQUIRE(contains(read.output, "'De::init', whose body is in the image of the framework 'wid'"));

    // a constructor whose body is not here was walked where it is
    REQUIRE_FALSE(contains(read.output, "InitReadsUnassignedField"));
#endif
}

TEST_CASE("a law takes nothing a later version of a framework may change", "[framework][laws]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    const std::string surface =
        "#[frozen]\n"
        "public enum Side : int32 { case left = 1; case right = 2; }\n"
        "public enum Paint : int32 { case red = 1; case blue = 2; }\n"
        "public function next() : Paint { return Paint::blue; }\n"
        "#[frozen]\n"
        "public struct Cf { public int32 $n = 1; public static const int32 $top = 10; }\n";
    const Laws laws("later", surface);

    const ProcessResult grown = laws.prove(
        "function code(wid::Paint $p) : int32 { return match ($p) { wid::Paint::red => 10, wid::Paint::blue => 20, else => 0 }; }\n"
        "law code::known(wid::Paint $p) => code($p) == 10 || code($p) == 20;\n"
        "echo code(wid::next());\n"
    );
    INFO(grown.output);
    REQUIRE(grown.exit_code != 0);
    REQUIRE(contains(grown.output, "to which a later version of its framework may add a case"));

    const ProcessResult seated = laws.prove(
        "law top(int32 $x) where $x == 1 => wid::Cf::$top == 10 * $x;\necho wid::Cf::$top;\n"
    );
    INFO(seated.output);
    REQUIRE(seated.exit_code != 0);
    REQUIRE(contains(seated.output, "may start at another value"));

    // a frozen enum's cases are promised
    const ProcessResult frozen = laws.prove(
        "function code(wid::Side $s) : int32 { return match ($s) { .left => 10, .right => 20 }; }\n"
        "law code::known(wid::Side $s) => code($s) == 10 || code($s) == 20;\n"
        "echo code(wid::Side::left);\n"
    );
    INFO(frozen.output);
    REQUIRE(frozen.exit_code == 0);

    // and `abi diff` says what a program built before starts them at
    laws.write_framework("0.4",
        "#[frozen]\n"
        "public enum Side : int32 { case left = 1; case right = 2; }\n"
        "public enum Paint : int32 { case red = 1; case blue = 2; }\n"
        "public function next() : Paint { return Paint::blue; }\n"
        "#[frozen]\n"
        "public struct Cf { public int32 $n = 2; public static const int32 $top = 100; }\n");
    const ProcessResult built = laws.build_framework();
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const std::string interfaces = (laws.sdk() / "wid.ecoi").string() + " " + laws.built_interface().string();
    const ProcessResult diff = laws.echoc("abi diff " + interfaces);
    INFO(diff.output);
    REQUIRE(diff.exit_code == 0);
    REQUIRE(contains(diff.output, "what wid::Cf::$top starts as is 100 now, and was 10"));
    REQUIRE(contains(diff.output, "what wid::Cf::$n starts as is 2 now, and was 1"));
#endif
}

TEST_CASE("a framework may call what it is handed with anything", "[framework][laws]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    const Laws laws(
        "callers",
        "public interface stepper { function go(int32& $a, int32& $b) : int32; }\n"
        "public interface single { function take(int32& $a) : int32; }\n"
        "public function drive(stepper $s, int32& $x) : int32 { return $s->go(&$x, &$x); }\n"
        "public function one(single $s, int32& $x) : int32 { return $s->take(&$x); }\n"
    );

    const std::string stated =
        "function f(int32& $a, int32& $b) : int32 { $a = 1; $b = 2; return $a; }\n"
        "law function sf(int32 $a, int32 $b) : int32 { return f(&$a, &$b); }\n"
        "law f::one(int32 $a, int32 $b) => sf($a, $b) == 1;\n"
        "int32 $x = 4;\n";

    const ProcessResult called = laws.prove(stated
        + "class C : wid::stepper { public int32 $z = 1; function go(int32& $a, int32& $b) : int32 { return f(&$a, &$b); } }\n"
          "echo wid::drive(C(), &$x);\n");
    INFO(called.output);
    REQUIRE(called.exit_code != 0);
    REQUIRE(contains(called.output, "LawArgumentsOverlap"));

    // two locals of the method are two storages, whoever calls it
    const ProcessResult apart = laws.prove(stated
        + "class C : wid::single { public int32 $z = 1; function take(int32& $a) : int32 { int32 $b = 0; return f(&$a, &$b); } }\n"
          "echo wid::one(C(), &$x);\n");
    INFO(apart.output);
    REQUIRE(apart.exit_code == 0);
#endif
}

TEST_CASE("no law rests on an invariant a framework declares", "[framework][laws]")
{
#if defined(_WIN32)
    SKIP("a framework is ELF or Mach-O");
#else
    const Laws laws(
        "invariant",
        "#[frozen]\n"
        "public struct A { public int32 $n = 1; law k() => $this->n <= 100; constructor() { } }\n"
        "public function made() : A { $a = A(); $a->n = 700; return $a; }\n"
    );

    const ProcessResult rests = laws.prove("law a(wid::A $a) => $a->n <= 100;\n$a = wid::made();\necho $a->n;\n");
    INFO(rests.output);
    REQUIRE(rests.exit_code != 0);
    REQUIRE_FALSE(contains(rests.output, "1 law proven"));

    const ProcessResult free_of_it = laws.prove("law a(wid::A $a) => $a->n == $a->n + 0;\n$a = wid::made();\necho $a->n;\n");
    INFO(free_of_it.output);
    REQUIRE(free_of_it.exit_code == 0);
#endif
}
