#ifndef CODEGENTARGET_H
#define CODEGENTARGET_H

#pragma once

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Compiler
{
    struct TargetFacts;

    // the WASI row's LLVM triple. one spelling, so WasiSdk's resource-dir lookup
    // and resolve_codegen_target cannot drift
    inline constexpr const char *k_wasi_triple = "wasm32-unknown-wasip1";

    // LLVM triple and sysroot this invocation emits. not TargetFacts: that is `#[if:]`
    enum class ExecModel
    {
        t_command,
        t_library,
        // a library that shares one identity with the program loading it. ELF and Mach-O
        t_framework,
    };

    // which libc a linux command is linked against. host is this machine and the default
    enum class TargetLibc
    {
        t_host,
        t_musl,
    };

    // the OS a row emits for. read off the triple when the row is built
    enum class TargetOs
    {
        t_darwin,
        t_ios,
        t_linux,
        t_windows,
        t_wasi,
        t_other,
    };

    // where a program reads its environment when no entry captured it
    enum class EnvironSource
    {
        t_libc_environ,
        t_ns_get_environ,
        t_wasilibc_get_environ,
        t_none,
    };

    enum class StdioUnbuffering
    {
        t_none,
        t_ucrt_stdout_stderr,
        t_wasi_libc_stdout,
    };

    // what a write into a pipe whose reader is gone does to a program
    enum class SigpipePolicy
    {
        // the platform's own default: SIGPIPE kills the process, or there is no SIGPIPE at all
        t_default,
        // the command's prologue ignores SIGPIPE: a write fails with EPIPE, and a failed write to
        // stdout or stderr then exits 141. a child gets the default back
        t_ignore,
    };

    // where each libc parks errno's address
    enum class ErrnoSource
    {
        // `__error`
        t_darwin_error,
        // `__errno_location`: glibc, musl and wasi-libc
        t_errno_location,
        // `_errno`
        t_ucrt_errno,
    };

    // where the per-process hash seed comes from. none of these can block or fail once a process is running
    enum class EntropySource
    {
        // `arc4random_buf`, which has no failure path at all
        t_arc4random,
        // `getentropy`. wasi-libc over `random_get`, and every row that is not darwin/linux/windows
        t_getentropy,
        // `syscall(getrandom)` then `/dev/urandom`. linux only; numbers live on the row
        t_getrandom_or_urandom,
        // UCRT `rand_s`, four bytes a call
        t_rand_s,
    };

    // linux `syscall` numbers for the hash-seed draw. absent off linux
    struct LinuxSeedSyscalls
    {
        uint64_t getrandom;
        uint64_t openat;
        uint64_t read;
        uint64_t close;
    };

    // how a native lib looks up a symbol in the host image. `dlopen(NULL)` from a ctor can deadlock
    enum class HostSymbolLookup
    {
        t_dlsym,
        t_get_proc_address,
    };

    // a framework image this program links: the file, the rpath, and whose functions it defines
    struct LinkedImage
    {
        // the framework's root module: its marker and version carry this name
        std::string module;
        // every module compiled into it, the root included (Parser::ModuleManifest::framework)
        std::vector<std::string> members;
        std::filesystem::path image;
        std::string rpath;
    };

    // the Echo ABI a framework image and the programs linking it are built to
    inline constexpr unsigned k_echo_abi_version = 1;

    // **the load-time check**: a framework exports this symbol and every program linking it references
    // it, so a program built for another Echo ABI fails at load, naming the symbol. what else a
    // framework may change is AST::check_framework_surface
    std::string framework_marker_symbol(const std::string &module);

    // packed version the image exports (AST::parse_framework_version). `available()` reads it, imported
    // weakly so an image without one reads 0
    std::string framework_version_symbol(const std::string &module);

    struct ReservedExportNames
    {
        std::span<const char *const> entry;
        std::span<const char *const> runtime;
        std::string_view runtime_prefix;
        std::span<const char *const> wasm_crt;
    };

    // LLVM triple and sysroot this invocation emits
    class CodegenTarget
    {
    public:
        CodegenTarget();
        static CodegenTarget wasi();
        static CodegenTarget for_triple(std::string triple);
        static CodegenTarget ios_simulator(const std::string &arch);
        static CodegenTarget ios_device();
        static CodegenTarget linux_musl(const std::string &arch);
        static CodegenTarget linux_gnu(const std::string &arch, std::filesystem::path sysroot);
        CodegenTarget for_program(ExecModel model) const;

        // the LLVM triple objects are emitted for. empty means the host
        const std::string &triple() const {
            return _triple;
        }

        // `xcrun --sdk` name. empty means the Mac SDK (`darwin_sdk_root`) or none.
        // `iphonesimulator` / `iphoneos` are the two iOS rows
        const std::string &apple_sdk() const {
            return _apple_sdk;
        }

        ExecModel exec_model() const {
            return _exec_model;
        }

        TargetOs os() const {
            return _os;
        }

        bool is_cross() const {
            return !_triple.empty();
        }

        // empty falls back to the host
        std::string effective_triple() const;

        unsigned pointer_size() const {
            return _pointer_bytes;
        }

        // wasm ISA (wasm32 / wasm64), read off the triple. PIC, bitcode snapshots,
        // `.wasm` suffix, and LLVM `wasm-export-name` follow this. WASI ABI facts
        // go through `is_wasi()` / `os()`
        bool is_wasm() const {
            return _wasm_arch;
        }

        bool is_wasi() const {
            return _os == TargetOs::t_wasi;
        }

        TargetLibc libc() const {
            return _libc;
        }

        bool uses_musl() const {
            return _libc == TargetLibc::t_musl;
        }

        // the Linux root a linux-gnu cross row compiles C and links against. empty on every other row
        const std::filesystem::path &sysroot() const {
            return _sysroot;
        }

        // the link and the relocatable join go through the lld inside echoc (Compiler::ElfLinker)
        bool links_with_echoc_lld() const {
            return _echoc_lld;
        }

        bool is_windows() const {
            return _os == TargetOs::t_windows;
        }

        bool is_darwin() const {
            return _os == TargetOs::t_darwin || _os == TargetOs::t_ios;
        }

        std::string_view line_ending() const {
            return is_windows() ? "\r\n" : "\n";
        }

        // `main`, or `__main_argc_argv` on wasi. a library has none
        std::optional<const char *> entry_symbol() const;

        ReservedExportNames reserved_export_names() const;

        bool is_library() const {
            return _exec_model != ExecModel::t_command;
        }

        bool is_framework() const {
            return _exec_model == ExecModel::t_framework;
        }

        // **one identity per process**: a framework, or a program that links one, binds types, statics
        // and runtime state to the copy the process already has (Codegen/ProcessIdentity.h)
        bool shares_identity() const {
            return is_framework() || !_images.empty();
        }

        // this row for a program that links these images: each module's own functions are the image's,
        // so this program declares them and the image defines them
        CodegenTarget linking_images(std::vector<LinkedImage> images) const;

        // the images this program links, by module name
        const std::vector<LinkedImage> &linked_images() const {
            return _images;
        }

        bool provided_by_image(const std::string &module) const;

        // a framework row's own modules: every unit whose definitions the image exports. derived from
        // sources the cache keys already read
        CodegenTarget with_framework_members(std::vector<std::string> members) const;

        bool is_framework_member(const std::string &module) const;

        // frameworks this program compiles in, each at its packed version: `available()` answers here
        // (no image to ask), and a framework row exports its own. derived from sources the keys already read
        CodegenTarget with_compiled_frameworks(std::vector<std::pair<std::string, uint64_t>> frameworks) const;

        std::optional<uint64_t> compiled_framework_version(const std::string &module) const;

        // why a framework cannot be built for this row. empty when it can
        std::optional<const char *> framework_refusal() const;

        // a loadable native image. wasm has no dlclose, so a wasm library is not one
        bool is_native_library() const {
            return is_library() && has_unload();
        }

        // native extern-interface tables. wasm has none; TypeChecker asks this
        // rather than a `bool wasm` threaded through AST
        bool exports_abi_tables() const {
            return !is_wasm();
        }

        // 3 on native (argc, argv, envp), 2 on wasi (argc, argv)
        unsigned entry_arg_count() const;

        bool entry_receives_envp() const {
            return entry_arg_count() == 3;
        }

        EnvironSource environ_source() const;
        StdioUnbuffering stdio_unbuffering() const;

        // per program: a library is loaded into somebody else's process, and that process's signal
        // disposition is the host's to choose
        SigpipePolicy sigpipe_policy() const;
        ErrnoSource errno_source() const;
        EntropySource entropy_source() const;
        std::optional<LinuxSeedSyscalls> linux_seed_syscalls() const { return _linux_seed; }
        HostSymbolLookup host_symbol_lookup() const;

        // `RTLD_DEFAULT` as an integer `dlsym` takes. unused on `t_get_proc_address`
        int64_t rtld_default() const;

        // false for every wasm ISA, not only wasi. a switch on OS would say yes for a
        // wasm triple LLVM still classifies as linux
        bool has_unload() const {
            return !is_wasm();
        }

        bool uses_pic() const;

        bool c_objects_use_fpic() const {
            return uses_pic() && !is_windows();
        }

        // a native lib's C objects export only `visibility("default")`, matching hide_non_exported_symbols.
        // a framework's stay visible: a consumer's generic instances call its C, as they call its Echo
        bool c_objects_hide_symbols() const {
            return is_native_library() && !is_windows() && !is_framework();
        }

        bool snapshots_bitcode() const;

        const char *output_extension() const;
        const char *library_suffix() const;
        std::string library_file_name(const std::string &stem) const;

        // a framework image, versioned by abi: `lib<stem>.so.<abi>`, `lib<stem>.<abi>.dylib`. also
        // the soname, which is the basename of what the link writes
        std::string framework_file_name(const std::string &stem, int64_t abi) const;
        std::filesystem::path output_path(std::filesystem::path path) const;

        bool has_os_threads() const {
            return !is_wasm();
        }

    private:
        CodegenTarget(std::string triple, std::string apple_sdk);

        std::string _triple;
        std::string _apple_sdk;
        std::filesystem::path _sysroot;
        ExecModel _exec_model = ExecModel::t_command;
        std::vector<LinkedImage> _images;
        std::vector<std::string> _framework_members;
        std::vector<std::pair<std::string, uint64_t>> _compiled_frameworks;
        TargetOs _os = TargetOs::t_other;
        TargetLibc _libc = TargetLibc::t_host;
        std::optional<LinuxSeedSyscalls> _linux_seed;
        bool _wasm_arch = false;
        bool _echoc_lld = false;
        unsigned _pointer_bytes = 8;
    };

    // why this program cannot be a loadable library. empty when it can
    std::optional<const char *> library_refusal(const TargetFacts &facts);

    // cache-key spelling of exec_model. every kind is its own key
    inline const char *exec_model_environment(const CodegenTarget &row)
    {
        switch (row.exec_model()) {
            case ExecModel::t_command: return "cmd";
            case ExecModel::t_library: return row.is_wasi() ? "reactor" : "lib";
            case ExecModel::t_framework: return "framework";
        }

        assert(false && "unhandled ExecModel in exec_model_environment");
        return "cmd";
    }

    // what this invocation emits, from already-settled facts plus `--ios-device`.
    // arch implications (wasi is wasm32, ios-device is arm64) live on TargetFacts::resolve.
    // `build` and analysis paths (lsp, emit-only OS) fill a row; `run` / `test` keep the
    // host row so `--target-os ios` stays a facts-only look at another platform's branch
    // `target_libc` is the `--target-libc` word, empty meaning host. `sysroot` is `--sysroot`: a linux
    // build for another OS or arch than this machine's needs one
    bool resolve_codegen_target(
        const TargetFacts &facts,
        bool ios_device,
        CodegenTarget &out_target,
        std::string &out_error,
        const std::string &target_libc = {},
        const std::filesystem::path &sysroot = {}
    );
};

#endif
