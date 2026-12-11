#include "Compiler/CodegenTarget.h"

#include "Compiler/ElfLinker.h"
#include "Compiler/RuntimeSymbols.h"
#include "Compiler/TargetFacts.h"

#include "eco.h"

#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <fmt/core.h>

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <optional>
#include <span>
#include <utility>

namespace Compiler
{

static constexpr const char *k_ios_min_version = "15.0";
static constexpr const char *k_ios_device_arch = "arm64";
static constexpr const char *k_wasi_arch = "wasm32";
static constexpr const char *k_wasi_os = "wasi";

namespace
{
    // the os column, from a triple. asked when a row is built.
    // WASI uses isOSWASI, the same predicate TargetFacts::operating_system_of uses;
    // wasm ISA is a separate column (_wasm_arch)
    TargetOs os_of(const llvm::Triple &triple)
    {
        if (triple.isOSWASI()) {
            return TargetOs::t_wasi;
        }

        if (triple.isiOS()) {
            return TargetOs::t_ios;
        }

        if (triple.isOSDarwin()) {
            return TargetOs::t_darwin;
        }

        if (triple.isOSWindows()) {
            return TargetOs::t_windows;
        }

        if (triple.isOSLinux()) {
            return TargetOs::t_linux;
        }

        return TargetOs::t_other;
    }

    const char *const k_entry_main[] = { ECO_ENTRY_SYMBOL_NAME };
    const char *const k_entry_wasi[] = { ECO_ENTRY_SYMBOL_NAME, "__main_argc_argv" };
}

CodegenTarget::CodegenTarget()
    : CodegenTarget(std::string(), std::string())
{
}

CodegenTarget::CodegenTarget(std::string triple, std::string apple_sdk)
    : _triple(std::move(triple))
    , _apple_sdk(std::move(apple_sdk))
{
    const llvm::Triple parsed(effective_triple());
    _os = os_of(parsed);
    _wasm_arch = parsed.isWasm();
    _pointer_bytes = parsed.isArch32Bit() ? 4 : 8;
    // empty triple is the host row, including a musl host. t_musl is the
    // `--target-libc musl` static sysroot, named by linux_musl() or a musl triple
    _libc = TargetLibc::t_host;
    if (!_triple.empty() && parsed.isOSLinux() && parsed.getEnvironment() == llvm::Triple::Musl) {
        _libc = TargetLibc::t_musl;
    }

    if (_os == TargetOs::t_linux) {
        if (parsed.getArch() == llvm::Triple::x86_64) {
            _linux_seed = LinuxSeedSyscalls{ 318, 257, 0, 3 };
        }
        else if (parsed.isAArch64()) {
            _linux_seed = LinuxSeedSyscalls{ 278, 56, 63, 57 };
        }
    }
}

CodegenTarget CodegenTarget::wasi()
{
    return for_triple(k_wasi_triple);
}

CodegenTarget CodegenTarget::for_triple(std::string triple)
{
    return CodegenTarget(std::move(triple), std::string());
}

CodegenTarget CodegenTarget::ios_simulator(const std::string &arch)
{
    return CodegenTarget(arch + "-apple-ios" + k_ios_min_version + "-simulator", "iphonesimulator");
}

CodegenTarget CodegenTarget::ios_device()
{
    return CodegenTarget(std::string(k_ios_device_arch) + "-apple-ios" + k_ios_min_version, "iphoneos");
}

CodegenTarget CodegenTarget::linux_musl(const std::string &arch)
{
    const std::string echo_arch = arch.empty() ? TargetFacts::host().architecture : arch;
    if (echo_arch == "arm64") {
        return for_triple("aarch64-unknown-linux-musl");
    }

    assert(echo_arch == "x86_64" && "linux_musl is x86_64 or arm64");
    return for_triple("x86_64-unknown-linux-musl");
}

CodegenTarget CodegenTarget::linux_gnu(const std::string &arch, std::filesystem::path sysroot)
{
    assert((arch == "x86_64" || arch == "arm64") && "linux_gnu is x86_64 or arm64");
    assert(!sysroot.empty() && "a linux-gnu cross row links against a sysroot");

    CodegenTarget row = for_triple(arch == "arm64" ? "aarch64-unknown-linux-gnu" : "x86_64-unknown-linux-gnu");
    row._sysroot = std::move(sysroot);
    row._echoc_lld = true;
    return row;
}

CodegenTarget CodegenTarget::for_program(ExecModel model) const
{
    CodegenTarget row = *this;
    row._exec_model = model;
    return row;
}

std::string CodegenTarget::effective_triple() const
{
    return _triple.empty() ? llvm::sys::getDefaultTargetTriple() : _triple;
}

std::optional<const char *> CodegenTarget::entry_symbol() const
{
    if (is_library()) {
        return std::nullopt;
    }

    return is_wasi() ? k_entry_wasi[1] : ECO_ENTRY_SYMBOL_NAME;
}

ReservedExportNames CodegenTarget::reserved_export_names() const
{
    ReservedExportNames out;

    // wasi command: `__main_argc_argv`. everything else: `main`
    out.entry = is_wasi() && !is_library()
        ? std::span<const char *const>(k_entry_wasi)
        : std::span<const char *const>(k_entry_main);

    out.runtime = reserved_c_export_names();
    out.runtime_prefix = k_compiler_runtime_prefix;

    if (is_wasi()) {
        out.wasm_crt = wasm_crt_names();
    }

    return out;
}

unsigned CodegenTarget::entry_arg_count() const
{
    return is_wasi() ? 2u : 3u;
}

EnvironSource CodegenTarget::environ_source() const
{
    switch (_os) {
        case TargetOs::t_wasi: return EnvironSource::t_wasilibc_get_environ;
        case TargetOs::t_darwin: return EnvironSource::t_ns_get_environ;
        case TargetOs::t_ios: return EnvironSource::t_ns_get_environ;
        case TargetOs::t_windows: return EnvironSource::t_none;
        case TargetOs::t_linux: return EnvironSource::t_libc_environ;
        case TargetOs::t_other: return EnvironSource::t_libc_environ;
    }

    assert(false && "unhandled TargetOs in environ_source");
    return EnvironSource::t_libc_environ;
}

StdioUnbuffering CodegenTarget::stdio_unbuffering() const
{
    switch (_os) {
        case TargetOs::t_windows: return StdioUnbuffering::t_ucrt_stdout_stderr;
        case TargetOs::t_wasi: return StdioUnbuffering::t_wasi_libc_stdout;
        case TargetOs::t_darwin: return StdioUnbuffering::t_none;
        case TargetOs::t_ios: return StdioUnbuffering::t_none;
        case TargetOs::t_linux: return StdioUnbuffering::t_none;
        case TargetOs::t_other: return StdioUnbuffering::t_none;
    }

    assert(false && "unhandled TargetOs in stdio_unbuffering");
    return StdioUnbuffering::t_none;
}

SigpipePolicy CodegenTarget::sigpipe_policy() const
{
    if (is_library()) {
        return SigpipePolicy::t_default;
    }

    switch (_os) {
        case TargetOs::t_darwin: return SigpipePolicy::t_ignore;
        case TargetOs::t_ios: return SigpipePolicy::t_ignore;
        case TargetOs::t_linux: return SigpipePolicy::t_ignore;
        case TargetOs::t_windows: return SigpipePolicy::t_default;
        case TargetOs::t_wasi: return SigpipePolicy::t_default;
        case TargetOs::t_other: return SigpipePolicy::t_default;
    }

    assert(false && "unhandled TargetOs in sigpipe_policy");
    return SigpipePolicy::t_default;
}

ErrnoSource CodegenTarget::errno_source() const
{
    switch (_os) {
        case TargetOs::t_darwin: return ErrnoSource::t_darwin_error;
        case TargetOs::t_ios: return ErrnoSource::t_darwin_error;
        case TargetOs::t_linux: return ErrnoSource::t_errno_location;
        case TargetOs::t_windows: return ErrnoSource::t_ucrt_errno;
        case TargetOs::t_wasi: return ErrnoSource::t_errno_location;
        case TargetOs::t_other: return ErrnoSource::t_errno_location;
    }

    assert(false && "unhandled TargetOs in errno_source");
    return ErrnoSource::t_errno_location;
}

EntropySource CodegenTarget::entropy_source() const
{
    switch (_os) {
        case TargetOs::t_darwin: return EntropySource::t_arc4random;
        case TargetOs::t_ios: return EntropySource::t_arc4random;
        case TargetOs::t_windows: return EntropySource::t_rand_s;
        case TargetOs::t_linux:
            return _linux_seed ? EntropySource::t_getrandom_or_urandom : EntropySource::t_getentropy;
        case TargetOs::t_wasi: return EntropySource::t_getentropy;
        case TargetOs::t_other: return EntropySource::t_getentropy;
    }

    assert(false && "unhandled TargetOs in entropy_source");
    return EntropySource::t_getentropy;
}

HostSymbolLookup CodegenTarget::host_symbol_lookup() const
{
    switch (_os) {
        case TargetOs::t_windows: return HostSymbolLookup::t_get_proc_address;
        case TargetOs::t_darwin: return HostSymbolLookup::t_dlsym;
        case TargetOs::t_ios: return HostSymbolLookup::t_dlsym;
        case TargetOs::t_linux: return HostSymbolLookup::t_dlsym;
        case TargetOs::t_wasi: return HostSymbolLookup::t_dlsym;
        case TargetOs::t_other: return HostSymbolLookup::t_dlsym;
    }

    assert(false && "unhandled TargetOs in host_symbol_lookup");
    return HostSymbolLookup::t_dlsym;
}

int64_t CodegenTarget::rtld_default() const
{
    switch (_os) {
        case TargetOs::t_darwin: return -2;
        case TargetOs::t_ios: return -2;
        case TargetOs::t_linux: return 0;
        case TargetOs::t_wasi: return 0;
        case TargetOs::t_windows: return 0;
        case TargetOs::t_other: return 0;
    }

    assert(false && "unhandled TargetOs in rtld_default");
    return 0;
}

bool CodegenTarget::uses_pic() const
{
    return !is_wasm();
}

bool CodegenTarget::snapshots_bitcode() const
{
    // wasm ISA stays in this LLVMContext. a Windows-hosted round-trip failure is
    // Emit.cpp's: a fact about this process, not this row
    return !is_wasm();
}

const char *CodegenTarget::library_suffix() const
{
    // the ISA, not the OS column. wasm32-unknown-unknown is t_other and would
    // otherwise be named like an ELF shared object
    if (is_wasm()) {
        return ".wasm";
    }

    switch (_os) {
        case TargetOs::t_wasi: return ".wasm";
        case TargetOs::t_darwin: return ".dylib";
        case TargetOs::t_ios: return ".dylib";
        case TargetOs::t_windows: return ".dll";
        case TargetOs::t_linux: return ".so";
        case TargetOs::t_other: return ".so";
    }

    assert(false && "unhandled TargetOs in library_suffix");
    return ".so";
}

const char *CodegenTarget::output_extension() const
{
    if (is_wasm()) {
        return ".wasm";
    }

    if (is_library()) {
        return library_suffix();
    }

    // a Windows *command*, not "this process is Windows". a Linux-hosted
    // `for_triple("x86_64-pc-windows-msvc")` still names an .exe, and a
    // Windows-hosted Linux row does not
    if (is_windows()) {
        return ".exe";
    }

    return "";
}

std::string CodegenTarget::library_file_name(const std::string &stem) const
{
    const char *ext = library_suffix();

    // Windows and wasm have no `lib` prefix. Darwin and ELF do, so another
    // module can `-l` the image by the stem the target named
    if (is_wasm() || is_windows()) {
        return stem + ext;
    }

    return std::string("lib") + stem + ext;
}

std::string CodegenTarget::framework_file_name(const std::string &stem, int64_t abi) const
{
    if (is_darwin()) {
        return fmt::format("lib{}.{}.dylib", stem, abi);
    }

    return fmt::format("lib{}.so.{}", stem, abi);
}

std::string framework_marker_symbol(const std::string &module)
{
    return fmt::format("__eco_framework_{}_echo_abi_{}", module, k_echo_abi_version);
}

CodegenTarget CodegenTarget::linking_images(std::vector<LinkedImage> images) const
{
    CodegenTarget row = *this;
    row._images = std::move(images);
    std::sort(row._images.begin(), row._images.end(), [](const LinkedImage &a, const LinkedImage &b) {
        return a.module < b.module;
    });
    return row;
}

bool CodegenTarget::provided_by_image(const std::string &module) const
{
    return std::any_of(_images.begin(), _images.end(), [&module](const LinkedImage &image) {
        return std::find(image.members.begin(), image.members.end(), module) != image.members.end();
    });
}

CodegenTarget CodegenTarget::with_compiled_frameworks(std::vector<std::pair<std::string, uint64_t>> frameworks) const
{
    CodegenTarget row = *this;
    row._compiled_frameworks = std::move(frameworks);
    return row;
}

std::optional<uint64_t> CodegenTarget::compiled_framework_version(const std::string &module) const
{
    for (const auto &[name, version] : _compiled_frameworks) {
        if (name == module) {
            return version;
        }
    }

    return std::nullopt;
}

CodegenTarget CodegenTarget::with_framework_members(std::vector<std::string> members) const
{
    CodegenTarget row = *this;
    row._framework_members = std::move(members);
    return row;
}

bool CodegenTarget::is_framework_member(const std::string &module) const
{
    return std::find(_framework_members.begin(), _framework_members.end(), module) != _framework_members.end();
}

std::string framework_version_symbol(const std::string &module)
{
    return fmt::format("__eco_framework_{}_version", module);
}

std::optional<const char *> CodegenTarget::framework_refusal() const
{
    // one identity is the loader binding every image's copy of a weak definition to one: ELF's
    // symbol interposition and dyld's weak-definition coalescing. a DLL and a wasm module have neither
    if (is_wasm()) {
        return "a framework shares one identity with the program that loads it, and a wasm module "
            "shares nothing with another";
    }

    if (is_windows()) {
        return "a framework shares one identity with the program that loads it, which a Windows DLL "
            "cannot: its weak definitions are its own";
    }

    if (uses_musl()) {
        return "a musl image is a static command, and a framework is a shared library";
    }

    return std::nullopt;
}

std::optional<const char *> library_refusal(const TargetFacts &facts)
{
    // a phone does not dlopen an app-side dylib, host row included
    if (facts.operating_system == "ios") {
        return "a native 'lib' target is a loadable library, and iOS does not load "
            "one from an app";
    }

    return std::nullopt;
}

std::filesystem::path CodegenTarget::output_path(std::filesystem::path path) const
{
    if (!path.extension().empty()) {
        return path;
    }

    const char *ext = output_extension();
    if (ext[0] != '\0') {
        path += ext;
    }

    return path;
}

// a linux build that is not this machine's: another OS, another arch, or a root named by hand
static bool resolve_linux_gnu(
    const std::string &arch,
    const TargetFacts &host,
    const std::filesystem::path &sysroot,
    CodegenTarget &out_target,
    std::string &out_error
)
{
    if (arch != "x86_64" && arch != "arm64") {
        out_error = fmt::format("a linux cross build is x86_64 or arm64; '{}' is not", arch);
        return false;
    }

    if (sysroot.empty()) {
        out_error = fmt::format(
            "building for linux {} on this {} {} machine needs --sysroot <dir>, a Linux root holding "
            "usr/include, usr/lib and the C runtime objects",
            arch, host.operating_system, host.architecture
        );
        return false;
    }

    std::error_code ec;

    if (!std::filesystem::is_directory(sysroot, ec)) {
        out_error = fmt::format("--sysroot '{}' is not a directory", sysroot.string());
        return false;
    }

    if (!has_elf_linker()) {
        out_error = "a linux cross build links through the lld inside echoc, and this echoc was built "
            "without it (-DECO_LLD=ON, tools/build_static_lld.sh)";
        return false;
    }

    const std::filesystem::path absolute = std::filesystem::absolute(sysroot, ec);

    if (ec) {
        out_error = fmt::format("--sysroot '{}' has no absolute path: {}", sysroot.string(), ec.message());
        return false;
    }

    out_target = CodegenTarget::linux_gnu(arch, absolute);
    return true;
}

bool resolve_codegen_target(
    const TargetFacts &facts,
    bool ios_device,
    CodegenTarget &out_target,
    std::string &out_error,
    const std::string &target_libc,
    const std::filesystem::path &sysroot
)
{
    out_target = CodegenTarget();

    const bool host_is_darwin = TargetFacts::host().operating_system == "darwin";
    const bool want_musl = (target_libc == "musl");

    if (!target_libc.empty() && target_libc != "host" && !want_musl) {
        out_error = fmt::format("unknown --target-libc '{}', expected one of: host, musl", target_libc);
        return false;
    }

    if (!sysroot.empty() && want_musl) {
        out_error = "--sysroot names a glibc root; --target-libc musl links against its own";
        return false;
    }

    if (want_musl) {
        if (facts.operating_system != "linux") {
            out_error = "--target-libc musl needs linux";
            return false;
        }

        if (TargetFacts::host().operating_system != "linux") {
            out_error = "--target-libc musl links a static linux command, which needs a Linux host";
            return false;
        }

        if (facts.architecture == "wasm32") {
            out_error = "--target-libc musl is a native linux command; wasm32 is not";
            return false;
        }

        if (!facts.architecture.empty()
            && facts.architecture != TargetFacts::host().architecture) {
            out_error = fmt::format(
                "--target-libc musl is this machine's arch; --target-arch '{}' is a cross",
                facts.architecture);
            return false;
        }

        const std::string musl_arch =
            facts.architecture.empty() ? TargetFacts::host().architecture : facts.architecture;
        if (musl_arch != "x86_64" && musl_arch != "arm64") {
            out_error = fmt::format(
                "--target-libc musl supports x86_64 and arm64; '{}' is not", musl_arch);
            return false;
        }

        out_target = CodegenTarget::linux_musl(musl_arch);
        return true;
    }

    if (facts.operating_system == "linux") {
        const TargetFacts &host = TargetFacts::host();
        const std::string arch = facts.architecture.empty() ? host.architecture : facts.architecture;
        const bool cross = host.operating_system != "linux" || arch != host.architecture;

        if (cross || !sysroot.empty()) {
            return resolve_linux_gnu(arch, host, sysroot, out_target, out_error);
        }
    }

    if (!sysroot.empty()) {
        out_error = fmt::format(
            "--sysroot names a Linux root, and this build is for '{}'; it needs --target-os linux",
            facts.operating_system
        );
        return false;
    }

    if (ios_device) {
        if (facts.operating_system != "ios") {
            out_error = "--ios-device needs --target-os ios";
            return false;
        }

        if (!host_is_darwin) {
            out_error = "--ios-device cross-compiles for a physical iPhone, which needs a Darwin host";
            return false;
        }

        // device is arm64; an explicit `--target-arch x86_64` would emit a phone
        // that does not exist. TargetFacts::resolve already filled arm64 when
        // the flag was omitted, so a condition sees the phone's arch too
        if (!facts.architecture.empty() && facts.architecture != k_ios_device_arch) {
            out_error = fmt::format(
                "--ios-device is arm64; --target-arch '{}' is not a phone", facts.architecture);
            return false;
        }
    }

    if (facts.operating_system == k_wasi_os) {
        out_target = CodegenTarget::wasi();
        return true;
    }

    if (facts.operating_system != "ios" || !host_is_darwin) {
        return true;
    }

    if (ios_device) {
        out_target = CodegenTarget::ios_device();
        return true;
    }

    out_target = CodegenTarget::ios_simulator(facts.architecture.empty() ? "arm64" : facts.architecture);
    return true;
}

};
