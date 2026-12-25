#ifndef HOSTTOOL_H
#define HOSTTOOL_H

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Compiler
{
    class CodegenTarget;

    // **the sole way echoc runs another program**, and the whole of what one costs a caller.
    //
    // **as an argv, with no shell in between.** An SDK path, an output name or a vendored source directory
    // may contain a space, and a quoting layer over std::system has no answer at all for one containing a
    // quote - which is what this replaced. A new tool's arguments go in as words, never as a command line.
    //
    // true when the program was found and exited zero. Its own stdout and stderr are inherited, so a
    // clang diagnostic reaches the terminal as clang wrote it rather than through a renderer that would
    // have to pretend it understood it. `extra_env` is added to the child's copy of this environment
    bool run_tool(
        const std::vector<std::string> &argv,
        const std::vector<std::pair<std::string, std::string>> &extra_env = {}
    );

    // the same spawn as run_tool, returning the child's exit code. 127 if the program was not found
    // or would not start. `echoc run` on a host that cannot JIT uses this so the program's status is
    // the process's status
    int run_wait(
        const std::vector<std::string> &argv,
        const std::vector<std::pair<std::string, std::string>> &extra_env = {}
    );

    // execute `program` with `argv` as the child's argv. argv[0] is the name the child
    // sees, which is not always the path that was exec'd - a JIT-compatible `echoc run`
    // keeps the source file as argv[0] while spawning the scratch binary
    int run_wait(const std::string &program, const std::vector<std::string> &argv);

    int run_wait(
        const std::string &program,
        const std::vector<std::string> &argv,
        const std::vector<std::pair<std::string, std::string>> &extra_env
    );

#if defined(_WIN32)
    // CommandLineToArgvW encoding of one argv word: 2n / 2n+1 backslashes before a quote, empty
    // arguments as `""`. CreateProcess is the consumer; tests pin the encoding
    std::string quote_windows_arg(const std::string &arg);
#endif

    // the clang this echoc was built with, so a GNU-ABI `clang` sitting first
    // on PATH (llvm-mingw) cannot link the MSVC objects we emit. empty if none
    std::string host_clang();

    std::optional<std::string> find_program_on_path(const std::string &name);

    // this process's executable. a hook's tool is a child `echoc build`: progress and pointer width
    // are process-wide. empty when the platform would not say
    std::filesystem::path process_executable();

    // directory containing this process's executable. A released Windows
    // echoc looks here (and one level up) for the bundled clang, lld-link
    // and sysroot; a local `build/echoc` has none of those and falls through
    std::filesystem::path process_directory();

    // `{prefix}/sysroot` next to a released Windows echoc: `lib/` is the
    // MSVC/UCRT import libraries, `include/` is the headers clang needs
    // for `#[cc:]`. empty on Unix and on a local Windows build that has
    // not been bundled
    std::filesystem::path windows_sysroot();

    // musl prefix for `--target-libc musl`. empty when none is on this machine,
    // or when MUSL_SYSROOT is set and is not a sysroot. otherwise MUSL_SYSROOT,
    // then next to echoc, then FHS lib/echo/sysroot. a sysroot is libc.a, include/,
    // musl crt objects, and libclang_rt.builtins.a. not cached: MUSL_SYSROOT is
    // read on each ask. the refusal sentence lives in append_musl_target_args
    std::filesystem::path musl_sysroot();

    // the macOS SDK `ld` and Homebrew clang both need to find libSystem. empty
    // off Darwin, and empty when neither $SDKROOT nor `xcrun --show-sdk-path`
    // answered. asked once: xcrun is a fifth of what going straight to `ld`
    // saves, and the path cannot change during a compile. `apple_sdk_root("")`
    // is this
    std::filesystem::path darwin_sdk_root();

    // `"Version"` from `<darwin_sdk_root()>/SDKSettings.json`, the file clang
    // reads. empty off Darwin, and empty when the file is missing or unreadable.
    // asked once: the path cannot change during a compile, and a `$SDKROOT`
    // override is already what darwin_sdk_root followed
    std::string darwin_sdk_version();

    // `xcrun --sdk <name> --show-sdk-path`. empty `sdk` is darwin_sdk_root().
    // empty off Darwin or when xcrun does not know the name. asked once per
    // name: xcrun is the same cost darwin_sdk_root already paid once for macosx
    std::filesystem::path apple_sdk_root(const std::string &sdk);

    // `-isysroot` for the clang driver, compile or link. no-op when
    // darwin_sdk_root() is empty, so Linux and a Darwin machine without
    // Xcode still run; Homebrew clang without this cannot find libSystem
    void append_darwin_sdk_args(std::vector<std::string> &argv);

    // `-isysroot` / `-target` for this row. empty apple_sdk is
    // append_darwin_sdk_args. the min version is in the triple, so clang
    // does not get a second flag. false with a sentence when a named SDK
    // is not on this machine
    bool append_apple_target_args(
        std::vector<std::string> &argv,
        const CodegenTarget &target,
        std::string &out_error
    );

    // one WASI SDK lookup. WASI_SDK_PATH is a closed prefix: no Homebrew fill,
    // no PATH clang mixed with that sysroot. otherwise discovery takes the first
    // complete SDK (Unix /opt and Homebrew, Windows next to echoc). Homebrew
    // wasi-libc / wasi-runtimes fill a leftover sysroot or resource dir only
    // when WASI_SDK_PATH was not set. wasm-ld sits next to clang, or on PATH
    // only when no clang was chosen and the prefix was not closed
    struct WasiSdk
    {
        std::filesystem::path sysroot;
        std::filesystem::path resource_dir;
        std::filesystem::path clang;
        std::filesystem::path wasm_ld;
    };

    const WasiSdk &wasi_sdk();

    // columns of wasi_sdk(). kept as names CBuild, the cache key and the
    // Catch2 suite already ask. wasm_ld is the linker append_wasi_target_args
    // passes as `-fuse-ld=`
    std::filesystem::path wasi_sysroot();
    std::filesystem::path wasi_resource_dir();
    std::filesystem::path wasi_clang();
    std::filesystem::path wasi_wasm_ld();

    // the clang that compiles C objects and drives the link for this row.
    // a WASI row uses the SDK clang. empty when that row has a sysroot and no
    // clang beside it: PATH clang must not be mixed with a scavenged wasi-libc.
    // append_wasi_target_args is the sentence for that case
    std::string cc_driver(const CodegenTarget &target);

    // `-target` / `--sysroot` / `-fuse-ld=<wasm_ld>` for a WASI row. false with a
    // sentence when a WASI sysroot is not on this machine, or wasm-ld is missing
    bool append_wasi_target_args(
        std::vector<std::string> &argv,
        const CodegenTarget &target,
        std::string &out_error
    );

    // `-target` / `--sysroot` / `-static` for a musl row. false with a sentence
    // when no musl sysroot is on this machine, or when MUSL_SYSROOT is set and
    // is not a sysroot
    bool append_musl_target_args(
        std::vector<std::string> &argv,
        const CodegenTarget &target,
        std::string &out_error
    );

    // last on the line, after user objects: `link_words`, `-lc` and compiler-rt
    // builtins as one group, then musl `crtn.o`. no-op without a sysroot.
    // `append_codegen_link_args` already planted crt1/crti. builtins are required
    // of a sysroot, so the tail always names them when it emits
    void append_musl_link_tail(
        std::vector<std::string> &argv,
        const std::vector<std::string> &link_words
    );

    // framework images this program links, and the rpath for each, after the objects so a symbol
    // only an image defines resolves against it
    void append_linked_images(std::vector<std::string> &argv, const CodegenTarget &target);

    // `-target` / `--sysroot` / `-isysroot` / Windows CRT includes for this row.
    // the dispatcher is the row: WASI, musl, Darwin/iOS, Windows, else nothing.
    // CBuild and link_program both call this so they cannot disagree about
    // the triple. false with a sentence when a WASI or musl sysroot is missing
    bool append_codegen_target_args(
        std::vector<std::string> &argv,
        const CodegenTarget &target,
        std::string &out_error
    );

    // **the one symbol a Darwin executable exports**, as the pattern `ld -exported_symbol` takes.
    // a plugin copies the host's hash seed out of the main image and nothing else crosses that
    // boundary - which ELF already says by exporting nothing unless named. Darwin exports every
    // global instead, and a `linkonce_odr` body is a *weak* export: dyld then binds each call to one
    // by name at launch, tens of thousands of lookups before `main`, in every process a test run
    // starts. a pattern rather than the name because naming a symbol the program never minted is an
    // undefined-symbol error, and a program that hashes nothing has no seed
    const char *darwin_executable_export();

    // compile args plus the link-only half of the row. `-mexec-model=reactor` and
    // `-shared` are columns of `target`. `--export-memory` is the program fact
    // `CompilerOptions::export_memory`, not a row column, because CBuild reuses
    // append_codegen_target_args for C compiles. `output_path` is the image
    // being linked: Darwin/ELF take its filename for install_name/soname, and
    // Windows a native lib writes `/IMPLIB:` next to it so a C host can link
    bool append_codegen_link_args(
        std::vector<std::string> &argv,
        const CodegenTarget &target,
        bool export_memory,
        std::string &out_error,
        const std::string &output_path = {}
    );

    // `-fms-runtime-lib=static` so a `#[cc:]` object matches the libcmt
    // Backend always links, then clang's resource include as `-isystem` so
    // emmintrin.h and friends stay ahead of the bundled MSVC copies, then
    // `-isystem` for every directory under sysroot/include so windows.h still
    // beats a host VS. the CRT flag is independent of the bundle; the includes
    // no-op when there is no sysroot, so a developer build still uses the VS
    // that clang finds on its own
    void append_windows_sysroot_cc_args(std::vector<std::string> &argv);

    // the include half of the above, over a sysroot the caller named. tests
    // plant a colliding emmintrin.h here; production goes through the overload
    // that reads windows_sysroot()
    void append_windows_sysroot_cc_args(std::vector<std::string> &argv, const std::filesystem::path &sysroot);

    // `-fuse-ld=lld`, static CRT, and `-Lsysroot/lib` so the clang fallback
    // and a `#[cc:]` shared library hit the bundled linker and libcmt, not
    // PATH's DLL CRT
    void append_windows_sysroot_link_args(std::vector<std::string> &argv);

    // the same spawn, capturing stdout and stderr instead of inheriting them.
    //
    // a test's output belongs under its own row, and a corpus case's golden is a byte comparison, so
    // neither can inherit the streams the way clang's diagnostics do. `timeout_ms` of 0 waits forever.
    // `working_directory` empty means the caller's. `extra_env` is added to (or replaces) the child's
    // copy of this process's environment, so a parallel spawn cannot leak a variable into the parent.
    // `stdin_content` is written to the child's standard input and then closed, so a `readline` case
    // sees end-of-file after the last line; empty inherits the caller's stdin.
    //
    // a fired deadline kills the process group (POSIX) or the job object (Windows), so `echoc build`
    // cannot leave clang running after the parent is gone. `memory_limit`, in bytes, 0 for none, does the
    // same to a child seen holding more than that: its memory is read every 100 ms, since macOS enforces
    // no address-space limit a child could be started with.
    //
    // `stdout_text` / `stderr_text` are the two fds (Windows `stdout` is a stdio macro). `output` is
    // stdout then stderr after `\r` is stripped. two pipes cannot reconstruct write-order
    // interleaving; callers that read `output` still see both streams. two pipes, drained together:
    // a sequential drain deadlocks when the unread side fills
    struct CapturedProcess
    {
        int exit_code = 0;
        std::string stdout_text;
        std::string stderr_text;
        std::string output;
        bool timed_out = false;

        // POSIX signal number, or 0. Windows has no signals; a crash is a non-zero exit_code
        int signal = 0;

        // killed for holding more memory than `memory_limit`, and the most it was seen holding. the peak is
        // read only where a limit was asked for
        bool out_of_memory = false;
        std::uint64_t peak_memory = 0;
    };

    // what `timeout_ms` is counted from: the spawn, or the last byte the child wrote, for a child that
    // reports as it goes and is hung only once it stops
    enum class CaptureDeadline
    {
        t_total,
        t_idle,
    };

    // whose process group a captured child runs in. its own lets a deadline end what it started too; the
    // caller's ends with the caller, for a child that starts nothing and is worth nothing without it
    enum class ChildGroup
    {
        t_own,
        t_callers,
    };

    CapturedProcess run_captured(
        const std::vector<std::string> &argv,
        unsigned timeout_ms = 0,
        const std::filesystem::path &working_directory = {},
        const std::vector<std::pair<std::string, std::string>> &extra_env = {},
        const std::string &stdin_content = {},
        CaptureDeadline deadline = CaptureDeadline::t_total,
        std::uint64_t memory_limit = 0,
        ChildGroup group = ChildGroup::t_own
    );

    // the memory installed in this machine, in bytes. 0 when it cannot be read
    std::uint64_t physical_memory();

    // same spawn, streamed: child's stdout joined to this stderr. for a program that runs *before*
    // the one being built, so `echoc run > out.txt` is still the program's. 127 if it would not start
    int run_streamed(
        const std::vector<std::string> &argv,
        const std::filesystem::path &working_directory,
        const std::vector<std::pair<std::string, std::string>> &extra_env
    );

    // a shell command, for tests that already spelled `2>&1` / `2>nul`. Windows is `cmd /c`
    // with the payload unquoted as a unit; POSIX is `sh -c`
    CapturedProcess run_shell(const std::string &command, unsigned timeout_ms = 0);
};

#endif
