#include <catch2/catch_test_macros.hpp>

#include <Compiler/CBuild.h>
#include <Compiler/CodegenTarget.h>
#include <Compiler/CompilerOptions.h>
#include <Compiler/ElfLinker.h>
#include <Compiler/Fnv.h>
#include <Compiler/HostTool.h>
#include <Compiler/TargetFacts.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "subprocess.h"

// a linux build for another machine: the row, the words it hands clang, and the lld inside echoc that
// writes the ELF. the end-to-end build needs a real Linux root (`ECO_LINUX_SYSROOT`)

namespace
{
    constexpr uint16_t k_elf_machine_aarch64 = 183;
    constexpr uint16_t k_elf_machine_x86_64 = 62;
    constexpr uint32_t k_elf_program_interp = 3;

    bool contains(const std::vector<std::string> &words, const std::string &word)
    {
        return std::find(words.begin(), words.end(), word) != words.end();
    }

    // an arch this machine is not, so the row is a cross on every host
    std::string other_arch()
    {
        return Compiler::TargetFacts::host().architecture == "arm64" ? "x86_64" : "arm64";
    }

    struct ElfFacts
    {
        bool is_elf64 = false;
        uint16_t type = 0;
        uint16_t machine = 0;
        bool has_interpreter = false;
    };

    // the four facts the tests below ask of a written image, read off its header and program headers
    ElfFacts read_elf(const std::filesystem::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

        ElfFacts facts;

        if (bytes.size() < 64 || bytes[0] != 0x7f || bytes[1] != 'E' || bytes[2] != 'L' || bytes[3] != 'F') {
            return facts;
        }

        const auto u16 = [&](size_t at) {
            return static_cast<uint16_t>(bytes[at] | (bytes[at + 1] << 8));
        };

        const auto u32 = [&](size_t at) {
            return static_cast<uint32_t>(u16(at) | (static_cast<uint32_t>(u16(at + 2)) << 16));
        };

        const auto u64 = [&](size_t at) {
            return static_cast<uint64_t>(u32(at)) | (static_cast<uint64_t>(u32(at + 4)) << 32);
        };

        facts.is_elf64 = bytes[4] == 2;
        facts.type = u16(16);
        facts.machine = u16(18);

        const uint64_t phoff = u64(32);
        const uint16_t phentsize = u16(54);
        const uint16_t phnum = u16(56);

        for (uint16_t i = 0; i < phnum; ++i) {
            const size_t at = static_cast<size_t>(phoff) + static_cast<size_t>(i) * phentsize;

            if (at + 4 <= bytes.size() && u32(at) == k_elf_program_interp) {
                facts.has_interpreter = true;
            }
        }

        return facts;
    }
};

TEST_CASE("a linux-gnu row names its triple, its sysroot and the lld inside echoc", "[target][linux-cross]")
{
    const Compiler::CodegenTarget arm = Compiler::CodegenTarget::linux_gnu("arm64", "/roots/debian-arm64");

    REQUIRE(arm.triple() == "aarch64-unknown-linux-gnu");
    REQUIRE(arm.os() == Compiler::TargetOs::t_linux);
    REQUIRE(arm.is_cross());
    REQUIRE_FALSE(arm.uses_musl());
    REQUIRE(arm.sysroot() == "/roots/debian-arm64");
    REQUIRE(arm.links_with_echoc_lld());
    REQUIRE(arm.linux_seed_syscalls().has_value());
    REQUIRE(arm.linux_seed_syscalls()->getrandom == 278);

    const Compiler::CodegenTarget intel = Compiler::CodegenTarget::linux_gnu("x86_64", "/roots/debian-amd64");

    REQUIRE(intel.triple() == "x86_64-unknown-linux-gnu");
    REQUIRE(intel.linux_seed_syscalls()->getrandom == 318);

    // the other rows link with what they always did
    REQUIRE_FALSE(Compiler::CodegenTarget().links_with_echoc_lld());
    REQUIRE_FALSE(Compiler::CodegenTarget::wasi().links_with_echoc_lld());
    REQUIRE_FALSE(Compiler::CodegenTarget::linux_musl("x86_64").links_with_echoc_lld());
}

TEST_CASE("a linux build for another arch needs --sysroot", "[target][linux-cross]")
{
    Compiler::TargetFacts facts;
    Compiler::CodegenTarget target;
    std::string error;

    REQUIRE(Compiler::TargetFacts::resolve("linux", other_arch(), {}, facts, error));
    REQUIRE_FALSE(Compiler::resolve_codegen_target(facts, false, target, error));
    REQUIRE(error.find("--sysroot") != std::string::npos);
    REQUIRE(error.find(other_arch()) != std::string::npos);
}

TEST_CASE("a linux build for another arch with a sysroot is the linux-gnu row", "[target][linux-cross]")
{
    EchoTests::ScopedProject project("linux_cross", "row");
    Compiler::TargetFacts facts;
    Compiler::CodegenTarget target;
    std::string error;

    REQUIRE(Compiler::TargetFacts::resolve("linux", other_arch(), {}, facts, error));
    const bool resolved = Compiler::resolve_codegen_target(facts, false, target, error, {}, project.root());

    if (!Compiler::has_elf_linker()) {
        REQUIRE_FALSE(resolved);
        REQUIRE(error.find("ECO_LLD") != std::string::npos);
        return;
    }

    INFO(error);
    REQUIRE(resolved);
    REQUIRE(target.links_with_echoc_lld());
    REQUIRE(target.sysroot() == std::filesystem::absolute(project.root()));
    REQUIRE(target.triple() == (other_arch() == "arm64" ? "aarch64-unknown-linux-gnu" : "x86_64-unknown-linux-gnu"));
}

TEST_CASE("--sysroot is refused when the directory is not there", "[target][linux-cross]")
{
    EchoTests::ScopedProject project("linux_cross", "refusals_missing");
    Compiler::TargetFacts facts;
    Compiler::CodegenTarget target;
    std::string error;

    REQUIRE(Compiler::TargetFacts::resolve("linux", other_arch(), {}, facts, error));
    REQUIRE_FALSE(Compiler::resolve_codegen_target(
        facts,
        false,
        target,
        error,
        {},
        project.root() / "missing"
    ));
    REQUIRE(error.find("is not a directory") != std::string::npos);
}

TEST_CASE("--sysroot is refused on a build for another OS", "[target][linux-cross]")
{
    EchoTests::ScopedProject project("linux_cross", "refusals_windows");
    Compiler::TargetFacts facts;
    Compiler::CodegenTarget target;
    std::string error;

    REQUIRE(Compiler::TargetFacts::resolve("windows", "", {}, facts, error));
    REQUIRE_FALSE(Compiler::resolve_codegen_target(facts, false, target, error, {}, project.root()));
    REQUIRE(error.find("--target-os linux") != std::string::npos);
}

TEST_CASE("--sysroot is refused on a musl build, which brings its own", "[target][linux-cross]")
{
    EchoTests::ScopedProject project("linux_cross", "refusals_musl");
    Compiler::TargetFacts facts;
    Compiler::CodegenTarget target;
    std::string error;

    REQUIRE(Compiler::TargetFacts::resolve("linux", "", {}, facts, error));
    REQUIRE_FALSE(Compiler::resolve_codegen_target(facts, false, target, error, "musl", project.root()));
    REQUIRE(error.find("musl") != std::string::npos);
}

TEST_CASE("the linux-gnu row hands clang its triple, its sysroot and echoc as ld.lld", "[target][linux-cross]")
{
    const Compiler::CodegenTarget row = Compiler::CodegenTarget::linux_gnu("arm64", "/roots/debian-arm64");
    std::string error;

    std::vector<std::string> compile;
    REQUIRE(Compiler::append_codegen_target_args(compile, row, error));
    REQUIRE(contains(compile, "-target"));
    REQUIRE(contains(compile, "aarch64-unknown-linux-gnu"));
    REQUIRE(contains(compile, "--sysroot=/roots/debian-arm64"));
    // a C compile never sees the linker
    REQUIRE_FALSE(contains(compile, "-fuse-ld=lld"));

    std::vector<std::string> link;
    REQUIRE(Compiler::append_codegen_link_args(link, row, false, error));
    REQUIRE(contains(link, "--sysroot=/roots/debian-arm64"));
    REQUIRE(contains(link, "-fuse-ld=lld"));
    REQUIRE(contains(link, "--ld-path=" + Compiler::process_executable().string()));

    const auto environment = Compiler::link_environment(row);
    REQUIRE(environment.size() == 1);
    REQUIRE(environment[0].first == Compiler::k_elf_linker_env);

    // a host link names neither. Windows' own link is lld-link, so `-fuse-ld=lld` alone says nothing
    std::vector<std::string> host_link;
    REQUIRE(Compiler::append_codegen_link_args(host_link, Compiler::CodegenTarget(), false, error));
    REQUIRE_FALSE(contains(host_link, "--ld-path=" + Compiler::process_executable().string()));
    REQUIRE(Compiler::link_environment(Compiler::CodegenTarget()).empty());
}

TEST_CASE("a linux program linking a framework exports every identity it defines", "[target][linux-cross]")
{
    const Compiler::CodegenTarget row = Compiler::CodegenTarget::linux_gnu("arm64", "/roots/debian-arm64");
    std::string error;

    // the hash seed alone, for a plugin to dlsym
    std::vector<std::string> plain;
    REQUIRE(Compiler::append_codegen_link_args(plain, row, false, error));
    REQUIRE(contains(plain, "-Wl,--export-dynamic-symbol=__eco_hash_seed"));
    REQUIRE_FALSE(contains(plain, "-Wl,--export-dynamic"));

    // the crash hook and the allocation counter too, or the image keeps its own copies
    const Compiler::CodegenTarget linking =
        row.linking_images({ { "widgets", { "widgets" }, "/x/libwidgets.so.1", "/x" } });
    std::vector<std::string> shared;
    REQUIRE(Compiler::append_codegen_link_args(shared, linking, false, error));
    REQUIRE(contains(shared, "-Wl,--export-dynamic"));
    REQUIRE_FALSE(contains(shared, "-Wl,--export-dynamic-symbol=__eco_hash_seed"));
}

TEST_CASE("the C object key follows what is in the sysroot, not only where it is", "[target][linux-cross]")
{
    EchoTests::ScopedProject project("linux_cross", "cache_key");
    EchoTests::write_file(project.root() / "usr/include/features.h", "#define __GLIBC__ 2\n");

    Compiler::CompilerOptions options;
    options.codegen = Compiler::CodegenTarget::linux_gnu("arm64", project.root());
    const uint64_t before = Compiler::fold_toolchain_sysroots(options, Compiler::k_fnv_offset_basis);

    EchoTests::write_file(project.root() / "usr/include/features.h", "#define __GLIBC__ 3\n");
    const uint64_t refreshed = Compiler::fold_toolchain_sysroots(options, Compiler::k_fnv_offset_basis);
    REQUIRE(before != refreshed);

    Compiler::CompilerOptions host;
    REQUIRE(Compiler::fold_toolchain_sysroots(host, Compiler::k_fnv_offset_basis) != refreshed);
}

TEST_CASE("echoc under ECO_INTERNAL_LINK_ELF is ld.lld", "[target][linux-cross]")
{
    if (!Compiler::has_elf_linker()) {
        SKIP("this echoc was built without lld");
    }

    const EchoTests::ProcessResult version = EchoTests::run_process(
        { EchoTests::echoc_binary(), "--version" },
        EchoTests::k_default_timeout_ms,
        {},
        { { Compiler::k_elf_linker_env, "1" } }
    );

    INFO(version.output);
    REQUIRE(version.exit_code == 0);
    REQUIRE(version.output.find("LLD") != std::string::npos);
}

TEST_CASE("echoc as ld.lld links a freestanding aarch64 object", "[target][linux-cross]")
{
    if (!Compiler::has_elf_linker()) {
        SKIP("this echoc was built without lld");
    }

    EchoTests::ScopedProject project("linux_cross", "freestanding");
    const std::string start = "void _start(void) { __asm__ volatile(\"mov x0, #42\\n mov x8, #93\\n svc #0\"); }\n";
    EchoTests::write_file(project.root() / "start.c", start);

    const EchoTests::ProcessResult compiled = EchoTests::run_process(
        {
            Compiler::cc_driver(Compiler::CodegenTarget()), "-target", "aarch64-unknown-linux-gnu",
            "-ffreestanding", "-fno-stack-protector", "-c", (project.root() / "start.c").string(),
            "-o", (project.root() / "start.o").string()
        }
    );

    if (compiled.exit_code != 0) {
        SKIP("no clang that emits aarch64 ELF: " + compiled.output);
    }

    const EchoTests::ProcessResult linked = EchoTests::run_process(
        { EchoTests::echoc_binary(), "-static", "-e", "_start", (project.root() / "start.o").string(), "-o", (project.root() / "start").string() },
        EchoTests::k_default_timeout_ms,
        {},
        { { Compiler::k_elf_linker_env, "1" } }
    );

    INFO(linked.output);
    REQUIRE(linked.exit_code == 0);

    const ElfFacts elf = read_elf(project.root() / "start");
    REQUIRE(elf.is_elf64);
    REQUIRE(elf.machine == k_elf_machine_aarch64);
    REQUIRE_FALSE(elf.has_interpreter);
}

TEST_CASE("echoc build for linux against a real sysroot writes a dynamically linked ELF", "[target][linux-cross]")
{
    const char *root = std::getenv("ECO_LINUX_SYSROOT");

    if (root == nullptr || *root == '\0') {
        SKIP("ECO_LINUX_SYSROOT names no Linux root");
    }

    if (!Compiler::has_elf_linker()) {
        SKIP("this echoc was built without lld");
    }

    const char *arch_env = std::getenv("ECO_LINUX_SYSROOT_ARCH");
    const std::string arch = arch_env != nullptr && *arch_env != '\0' ? arch_env : "arm64";

    EchoTests::ScopedProject project("linux_cross", "sysroot_build");
    EchoTests::write_file(project.root() / "a.eco",
        "map<string, int32> $m = ['a' => 1];\n"
        "int32 $a = $m['a'];\n"
        "echo \"one {$a}\\n\";\n");

    const EchoTests::ProcessResult built = project.echoc(
        "build --target-os linux --target-arch " + arch + " --sysroot " + EchoTests::quoted(root) + " -o a a.eco"
    );

    INFO(built.output);
    REQUIRE(built.exit_code == 0);

    const ElfFacts elf = read_elf(project.root() / "a");
    REQUIRE(elf.is_elf64);
    REQUIRE(elf.machine == (arch == "arm64" ? k_elf_machine_aarch64 : k_elf_machine_x86_64));
    REQUIRE(elf.has_interpreter);
}
