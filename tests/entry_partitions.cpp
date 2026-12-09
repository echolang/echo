#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "subprocess.h"

// entry-unit partitions: per-file objects plus `__shared`, keyed on a structural
// IR hash. subprocess tests because a one-file corpus cannot catch a cross-file
// link hole. Windows does not partition

namespace fs = std::filesystem;

#if !defined(_WIN32)
namespace
{

using EchoTests::ProcessResult;
using EchoTests::quoted;
using EchoTests::write_file;

class ScopedProject : public EchoTests::ScopedProject
{
public:
    explicit ScopedProject(const std::string &name) :
        EchoTests::ScopedProject("entry_partitions", name)
    {};
};

std::vector<std::string> partition_object_names(const fs::path &scratch)
{
    std::vector<std::string> names;
    std::error_code ec;

    if (!fs::is_directory(scratch, ec)) {
        return names;
    }

    for (const auto &entry : fs::directory_iterator(scratch, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() > 4 && name.compare(0, 2, "p.") == 0 && entry.path().extension() == ".o") {
            names.push_back(name);
        }
    }

    std::sort(names.begin(), names.end());
    return names;
}

};

TEST_CASE("an entry unit's partition objects reuse across a one-file edit", "[cache][partition]")
{
    // editing left.eco must miss that file's partition and hit the others, including
    // after a new unused function appears in it
    ScopedProject project("entry_partitions");

    write_file(project.root() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "src" / "left.eco",
        "function left() : int32\n"
        "{\n"
        "    return 20;\n"
        "}\n");

    write_file(project.root() / "src" / "right.eco",
        "function right() : int32\n"
        "{\n"
        "    return 22;\n"
        "}\n");

    write_file(project.root() / "src" / "main.eco", "echo left() + right();\n");

    const fs::path cache = project.root() / "cache";
    const std::string args = "build -o out --build-dir " + quoted(cache);

    const ProcessResult first = project.echoc(args);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    const ProcessResult ran = EchoTests::run_binary(project.root() / "out");
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output.find("42") != std::string::npos);

    const std::vector<std::string> before = partition_object_names(cache / "app" / "scratch");
    REQUIRE(before.size() >= 2);

    write_file(project.root() / "src" / "left.eco",
        "function left() : int32\n"
        "{\n"
        "    return 21;\n"
        "}\n"
        "\n"
        "function unused() : int32\n"
        "{\n"
        "    return 0;\n"
        "}\n");

    const ProcessResult second = project.echoc(args);
    INFO(second.output);
    REQUIRE(second.exit_code == 0);

    const ProcessResult ran_again = EchoTests::run_binary(project.root() / "out");
    REQUIRE(ran_again.exit_code == 0);
    REQUIRE(ran_again.output.find("43") != std::string::npos);

    const std::vector<std::string> after = partition_object_names(cache / "app" / "scratch");
    REQUIRE(after.size() >= 2);

    bool reused = false;
    for (const std::string &name : before) {
        if (std::find(after.begin(), after.end(), name) != after.end()) {
            reused = true;
            break;
        }
    }

    REQUIRE(reused);

    bool replaced = false;
    for (const std::string &name : after) {
        if (std::find(before.begin(), before.end(), name) == before.end()) {
            replaced = true;
            break;
        }
    }

    REQUIRE(replaced);
}

TEST_CASE("an entry unit's partition keys are stable across identical rebuilds", "[cache][partition]")
{
    ScopedProject project("entry_partition_stable");

    write_file(project.root() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "src" / "left.eco",
        "function left() : int32\n"
        "{\n"
        "    array<int32> $a;\n"
        "    $a[] = 20;\n"
        "    $a[] = 1;\n"
        "    return $a[0] + $a[1];\n"
        "}\n");

    write_file(project.root() / "src" / "right.eco",
        "function right() : string\n"
        "{\n"
        "    return \"ok\";\n"
        "}\n");

    write_file(project.root() / "src" / "main.eco",
        "echo left();\n"
        "echo right();\n");

    const fs::path cache = project.root() / "cache";
    const std::string args = "build -o out --build-dir " + quoted(cache);

    const ProcessResult first = project.echoc(args);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    const std::vector<std::string> before = partition_object_names(cache / "app" / "scratch");
    REQUIRE(before.size() >= 2);

    const ProcessResult second = project.echoc(args);
    INFO(second.output);
    REQUIRE(second.exit_code == 0);

    REQUIRE(partition_object_names(cache / "app" / "scratch") == before);
}

TEST_CASE("an edit that only changes which constant repeats is not served a stale partition", "[cache][partition]")
{
    ScopedProject project("entry_partition_repeated_constant");

    write_file(project.root() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"*.eco\"]\n");

    write_file(project.root() / "main.eco",
        "echo 7;\n"
        "echo 9;\n"
        "echo 7;\n");

    const fs::path cache = project.root() / "cache";
    const std::string args = "build -o out --build-dir " + quoted(cache);

    const ProcessResult first = project.echoc(args);
    INFO(first.output);
    REQUIRE(first.exit_code == 0);

    const ProcessResult ran = EchoTests::run_binary(project.root() / "out");
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output == "7\n9\n7\n");

    write_file(project.root() / "main.eco",
        "echo 7;\n"
        "echo 9;\n"
        "echo 9;\n");

    const ProcessResult second = project.echoc(args);
    INFO(second.output);
    REQUIRE(second.exit_code == 0);

    const ProcessResult ran_again = EchoTests::run_binary(project.root() / "out");
    REQUIRE(ran_again.exit_code == 0);
    REQUIRE(ran_again.output == "7\n9\n9\n");
}

TEST_CASE("a large this-module copy constructor links across entry partitions", "[cache][partition]")
{
    // a large this-module copy constructor lives in the type's file. isolated GlobalDCE
    // used to drop it when the only calls sat in another file. two files, or it never splits
    ScopedProject project("entry_partition_enum_copy");

    write_file(project.root() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "src" / "error.eco",
        "enum ModelError\n"
        "{\n"
        "    case truncated;\n"
        "    case v(uint32 $v);\n"
        "    case k(rc<string> $kind);\n"
        "    case w(uint32 $v);\n"
        "    case b(rc<string> $field, uint64 $value);\n"
        "}\n");

    write_file(project.root() / "src" / "main.eco",
        "class Decoder\n"
        "{\n"
        "    function a() : result<uint8, ModelError>\n"
        "    {\n"
        "        return .error(.k(rc<string>('scale')));\n"
        "    }\n"
        "\n"
        "    function b() : result<uint32, ModelError>\n"
        "    {\n"
        "        uint8 $v = guard $this->a() else ($e) {\n"
        "            return .error($e);\n"
        "        }\n"
        "        return .ok($v as uint32);\n"
        "    }\n"
        "}\n"
        "\n"
        "$r = Decoder()->b();\n"
        "match ($r->failure()) {\n"
        "    ModelError::k($kind) => { echo $kind->value; },\n"
        "    else => { echo 'other'; },\n"
        "}\n");

    const fs::path cache = project.root() / "cache";
    const ProcessResult built = project.echoc("build -o out --build-dir " + quoted(cache));
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    REQUIRE(partition_object_names(cache / "app" / "scratch").size() >= 2);

    const ProcessResult native = EchoTests::run_binary(project.root() / "out");
    REQUIRE(native.exit_code == 0);
    REQUIRE(native.output.find("scale") != std::string::npos);
}

TEST_CASE("a body every file calls is in one partition object", "[cache][partition]")
{
    // a generic instance and the string runtime each file reaches used to be defined in every
    // file's object - optimized and lowered once per file, and folded to one by the linker
    for (const std::string &mode : { "module", "none" }) {
        ScopedProject project("entry_partition_one_home_" + mode);

        write_file(project.root() / "module.eco",
            "#[module: \"app\"]\n"
            "#[sources: \"src/*.eco\"]\n");

        write_file(project.root() / "src" / "twice.eco",
            "function twice<T>(T $value) : T\n"
            "{\n"
            "    return $value + $value;\n"
            "}\n");

        for (const std::string &name : { "left", "right", "middle" }) {
            write_file(project.root() / "src" / (name + ".eco"),
                "function " + name + "(int32 $n) : string\n"
                "{\n"
                "    int32 $doubled = twice<int32>($n);\n"
                "    return \"" + name + " {$doubled}\";\n"
                "}\n");
        }

        write_file(project.root() / "src" / "main.eco",
            "string $l = left(1);\n"
            "string $r = right(2);\n"
            "string $m = middle(3);\n"
            "echo \"{$l} {$r} {$m}\";\n");

        const fs::path cache = project.root() / "cache";
        const ProcessResult built = project.echoc(
            "build -o out --optimize " + mode + " --build-dir " + quoted(cache));
        INFO(built.output);
        REQUIRE(built.exit_code == 0);

        const ProcessResult ran = EchoTests::run_binary(project.root() / "out");
        REQUIRE(ran.exit_code == 0);
        REQUIRE(ran.output.find("left 2 right 4 middle 6") != std::string::npos);

        const std::vector<std::string> pieces = partition_object_names(cache / "app" / "scratch");
        REQUIRE(pieces.size() >= 4);

        std::map<std::string, int> definitions;

        for (const std::string &piece : pieces) {
            const ProcessResult nm = EchoTests::run_process(
                { "llvm-nm", "--defined-only", (cache / "app" / "scratch" / piece).string() });

            if (nm.exit_code != 0) {
                SKIP("no tool to list an object's symbols");
            }

            std::istringstream lines(nm.output);
            std::string address, kind, symbol;

            // a function another object can name: `T`, or `W` where a weak one says so
            while (lines >> address >> kind >> symbol) {
                if (kind == "T" || kind == "W") {
                    definitions[symbol]++;
                }
            }
        }

        REQUIRE_FALSE(definitions.empty());

        for (const auto &[symbol, count] : definitions) {
            INFO(mode << ": " << symbol);
            REQUIRE(count == 1);
        }
    }
}

TEST_CASE("a dependency's instances share a bucket with their own family", "[cache][partition]")
{
    // an instance's members, and a generic function and the one it calls for the same type: apart,
    // the inliner of an optimized build cannot see across them
    ScopedProject project("entry_partition_families");

    write_file(project.root() / "lib" / "module.eco",
        "#[module: \"familylib\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "lib" / "src" / "gen.eco",
        "public struct Crate<T> {\n"
        "    T $value;\n"
        "\n"
        "    public constructor(T $v) {\n"
        "        $this->value = $v;\n"
        "    }\n"
        "\n"
        "    public function crate_get() : T {\n"
        "        return $this->value;\n"
        "    }\n"
        "\n"
        "    public function crate_twice() : T {\n"
        "        return $this->crate_get();\n"
        "    }\n"
        "}\n"
        "\n"
        "public function stride_inner<T>(T $v) : T\n"
        "{\n"
        "    return $v;\n"
        "}\n"
        "\n"
        "public function stride_outer<T>(T $v) : T\n"
        "{\n"
        "    return stride_inner<T>($v);\n"
        "}\n");

    write_file(project.root() / "app" / "module.eco",
        "#[module: \"familyapp\"]\n"
        "#[depends: \"../lib\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "app" / "src" / "main.eco",
        "struct Item {\n"
        "    int32 $n;\n"
        "\n"
        "    constructor(int32 $n) {\n"
        "        $this->n = $n;\n"
        "    }\n"
        "}\n"
        "\n"
        "Crate<Item> $c = Crate<Item>(Item(4));\n"
        "Item $a = $c->crate_twice();\n"
        "Item $b = stride_outer<Item>(Item(5));\n"
        "echo $a->n + $b->n;\n");

    const fs::path cache = project.root() / "cache";
    const ProcessResult built = project.echoc(
        "build -o out --optimize none --build-dir " + quoted(cache), project.root() / "app");
    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const ProcessResult ran = EchoTests::run_binary(project.root() / "app" / "out");
    REQUIRE(ran.output.find("9") != std::string::npos);

    const fs::path scratch = cache / "familyapp" / "scratch";
    std::map<std::string, std::string> piece_of;

    for (const std::string &piece : partition_object_names(scratch)) {
        const ProcessResult nm = EchoTests::run_process({ "llvm-nm", "--defined-only", (scratch / piece).string() });

        if (nm.exit_code != 0) {
            SKIP("no tool to list an object's symbols");
        }

        std::istringstream lines(nm.output);
        std::string address, kind, symbol;

        while (lines >> address >> kind >> symbol) {
            for (const std::string &name : { "crate_get", "crate_twice", "stride_inner", "stride_outer" }) {
                if (symbol.find(name) != std::string::npos && (kind == "T" || kind == "W")) {
                    piece_of[name] = piece;
                }
            }
        }
    }

    INFO(built.output);
    REQUIRE(piece_of.size() == 4);
    REQUIRE(piece_of["crate_get"] == piece_of["crate_twice"]);
    REQUIRE(piece_of["stride_inner"] == piece_of["stride_outer"]);
}

TEST_CASE("printing IR of a partitioned entry still emits", "[cache][partition]")
{
    // `--print ir` merges without marking the unit optimized. splitting that blob by
    // the entry's files puts everything else in `__shared`, and the bitcode round-trip
    // of it used to fail (`Invalid record`)
    ScopedProject project("print_ir_still_emits");

    write_file(project.root() / "module.eco",
        "#[module: \"app\"]\n"
        "#[sources: \"src/*.eco\"]\n");

    write_file(project.root() / "src" / "left.eco",
        "function left() : int32\n"
        "{\n"
        "    return 20;\n"
        "}\n");

    write_file(project.root() / "src" / "right.eco",
        "function right() : int32\n"
        "{\n"
        "    return 22;\n"
        "}\n");

    write_file(project.root() / "src" / "main.eco", "echo left() + right();\n");

    const fs::path cache = project.root() / "cache";
    const ProcessResult built = project.echoc(
        "build -o out --print ir --build-dir " + quoted(cache));
    INFO(built.output);
    REQUIRE(built.exit_code == 0);
    REQUIRE(built.output.find("define") != std::string::npos);

    const ProcessResult ran = EchoTests::run_binary(project.root() / "out");
    REQUIRE(ran.exit_code == 0);
    REQUIRE(ran.output.find("42") != std::string::npos);
}
#endif
