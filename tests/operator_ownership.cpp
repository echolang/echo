#include <catch2/catch_test_macros.hpp>

#include <string>

#include "subprocess.h"

// a type's own operators are its module's: another module may not declare a closer one, which the type's own
// methods would choose too. the refusals over standard library types are corpus cases; these need a second
// module. one owner: `AST::operator_taken_over_by`

namespace
{

using EchoTests::contains;
using EchoTests::ProcessResult;
using EchoTests::write_file;

class ScopedProject : public EchoTests::ScopedProject
{
public:
    explicit ScopedProject(const std::string &name) :
        EchoTests::ScopedProject("operator_ownership", name)
    {};
};

const char *k_shelf =
    "namespace lib;\n"
    "\n"
    "public struct Shelf<T>\n"
    "{\n"
    "    public array<T> $items;\n"
    "\n"
    "    public function first() : T& { return &$this[0 as usize]; }\n"
    "}\n"
    "\n"
    "operator<T> (Shelf<T>& $s)[usize $i] : T& { return $s->items->at($i); }\n";

// an `app` over a library `lib` that declares `Shelf<T>` and `extra`
ProcessResult run_app(const ScopedProject &project, const std::string &extra, const std::string &app)
{
    write_file(project.root() / "lib" / "module.eco", "#[module: \"lib\"]\n#[sources: \"*.eco\"]\n");
    write_file(project.root() / "lib" / "shelf.eco", k_shelf + extra);
    write_file(
        project.root() / "app" / "module.eco",
        "#[module: \"app\"]\n#[sources: \"*.eco\"]\n#[depends: \"../lib\"]\n"
    );
    write_file(project.root() / "app" / "main.eco", app);

    return project.echoc("run", project.root() / "app");
}

}

TEST_CASE("an operator a dependency's type already has is refused", "[operators][modules]")
{
    ScopedProject project("taken_over");

    const ProcessResult ran = run_app(
        project,
        "",
        "struct Foo { public int32 $v; }\n"
        "operator (lib::Shelf<Foo>& $s)[int32 $i] : Foo& { return $s->items->at(1); }\n"
        "lib::Shelf<Foo> $s = lib::Shelf<Foo>([Foo(1), Foo(2)]);\n"
        "echo $s->first()->v;\n"
    );

    INFO(ran.output);
    REQUIRE(ran.exit_code != 0);
    REQUIRE(contains(ran.output, "OperatorTakenOver"));
    REQUIRE(contains(ran.output, "which 'lib' declares for its own type"));
}

TEST_CASE("a type's own module may specialize its operators", "[operators][modules]")
{
    ScopedProject project("specialized");

    const ProcessResult ran = run_app(
        project,
        "operator (Shelf<bool>& $s)[usize $i] : bool& { return $s->items->at(1); }\n",
        "lib::Shelf<bool> $s = lib::Shelf<bool>([false, true]);\n"
        "echo $s[0 as usize];\n"
    );

    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output == "1\n");
}

TEST_CASE("an operator over a dependency's type for another key is the application's", "[operators][modules]")
{
    ScopedProject project("another_key");

    const ProcessResult ran = run_app(
        project,
        "",
        "lib::Shelf<int32> $s = lib::Shelf<int32>([4, 5]);\n"
        "operator (lib::Shelf<int32>& $s)[const string& $k] : int32& { return $s->items->at(1); }\n"
        "echo $s['last'];\n"
        "echo $s->first();\n"
    );

    INFO(ran.output);
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output == "5\n4\n");
}
