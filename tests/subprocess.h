#ifndef TESTS_SUBPROCESS_H
#define TESTS_SUBPROCESS_H

#pragma once

#include "test_lane.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// the suites' process primitive. Two of them - the e2e corpus and the module cache - drive real `echoc`
// subprocesses, and they had a `popen` block each: same buffer, same wait-status decoding, same quoting.
// One place for it, so a future `timeout:` setting has one place to go and so the wait status is decoded
// exactly once.
namespace EchoTests
{
    // the exit status matters as much as the text: `expect` is what makes a deliberately broken program's
    // rejection part of the contract rather than a coincidence of what it happened to print
    struct ProcessResult
    {
        int exit_code = 0;
        std::string output;

        // true when the deadline fired and the child was SIGKILL'd. exit_code is then `128 + SIGKILL`,
        // but that number is also what a child that raised SIGKILL itself would report, so the flag
        // is what lets a failure say "timed out after the case's deadline" rather than "exited 137"
        bool timed_out = false;
    };

    // the suite's default deadline, in milliseconds. a `timeout:` key on a case overrides it; `0`
    // means wait forever. the e2e corpus gives every case its own `--build-dir`, so the first spawn
    // compiles the stdlib from scratch; sixty seconds covers that on a contended Windows runner, and
    // is still short enough that a hang is a located failure rather than a CI job sitting until its
    // own limit
    constexpr unsigned k_default_timeout_ms = 60000;

    // jobs that install the WASI SDK and wasmtime set this. missing tools then
    // FAIL rather than SKIP, so an e2e shard without the install cannot go green
    // by skipping `target: wasi`. unset locally, and on Windows CI which does
    // not install the tools
    inline bool wasi_tools_required()
    {
        return std::getenv("ECO_REQUIRE_WASI") != nullptr;
    }

    // runs a shell command, capturing merged stdout+stderr. A signal is reported as `128 + signo`, the way a
    // shell reports it, which keeps a JIT segfault distinguishable from a clean rejection in the failure
    // message.
    //
    // Compiler::run_shell, which kills the process group (POSIX) or the job
    // object (Windows) so a pipeline's grandchildren die with the shell
    inline std::vector<std::string> split_command_words(const std::string &text)
    {
        std::vector<std::string> words;
        std::string current;
        bool quoted = false;

        for (char c : text) {
            if (c == '"') {
                quoted = !quoted;
                continue;
            }

            if (!quoted && (c == ' ' || c == '\t')) {
                if (!current.empty()) {
                    words.push_back(current);
                    current.clear();
                }

                continue;
            }

            current += c;
        }

        if (!current.empty()) {
            words.push_back(current);
        }

        return words;
    }

    ProcessResult run_capturing(
        const std::string &command,
        unsigned timeout_ms = k_default_timeout_ms
    );

    // argv spawn with no shell. `working_directory` empty means the caller's.
    // `stdin_content` is written to the child and then closed; empty inherits
    ProcessResult run_process(
        const std::vector<std::string> &argv,
        unsigned timeout_ms = k_default_timeout_ms,
        const std::filesystem::path &working_directory = {},
        const std::vector<std::pair<std::string, std::string>> &extra_env = {},
        const std::string &stdin_content = {}
    );

    // a path as one shell word. The corpus lives under a configured absolute directory, so a space in it is
    // somebody else's checkout rather than a hypothetical
    inline std::string quoted(const std::filesystem::path &path)
    {
        return "\"" + path.string() + "\"";
    }

    // a path an Echo `'...'` literal can hold. generic_string uses `/`, so a Windows
    // `D:\a\...` cannot be read as the unknown escape `\a`
    inline std::string echo_string_path(const std::filesystem::path &path)
    {
        return path.generic_string();
    }

    // true when `output` names `path`, with `/` and `\` treated as the same separator.
    // CMAKE_BINARY_DIR on Windows is `D:/a/...` and a diagnostic's path.string() is
    // `D:\a\...`; those are one directory
    inline bool output_contains_path(const std::string &output, const std::filesystem::path &path)
    {
        std::string generic = output;
        for (char &c : generic) {
            if (c == '\\') {
                c = '/';
            }
        }

        return generic.find(path.generic_string()) != std::string::npos;
    }

    // the one line of a report whose first whitespace-separated field is `first_field`, or "".
    //
    // both `--explain-cache` and `[clean]` print one whitespace-aligned row per module and both suites ask
    // the same question of one - which field follows is what they differ in, and that is the assertion
    inline std::string line_starting_with(const std::string &output, const std::string &first_field)
    {
        std::istringstream stream(output);
        std::string line;

        while (std::getline(stream, line)) {
            std::istringstream fields(line);
            std::string first;
            fields >> first;

            if (first == first_field) {
                return line;
            }
        }

        return "";
    }

    // a whole captured line equals `want`, after stripping a trailing `\r`.
    // `find("1")` is a substring of `10`; wasmtime and `echo` both write lines
    inline bool output_has_line(const std::string &output, const std::string &want)
    {
        std::istringstream stream(output);
        std::string line;
        while (std::getline(stream, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line == want) {
                return true;
            }
        }

        return false;
    }

    // the captured stream is exactly these lines, in order. reopen / two-call
    // cases need the sequence, not that each digit appears somewhere
    inline bool output_equals_lines(
        const std::string &output,
        std::initializer_list<std::string> want
    )
    {
        std::vector<std::string> lines;
        std::istringstream stream(output);
        std::string line;
        while (std::getline(stream, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            lines.push_back(std::move(line));
        }

        if (lines.size() != want.size()) {
            return false;
        }

        size_t i = 0;
        for (const std::string &expected : want) {
            if (lines[i] != expected) {
                return false;
            }
            i += 1;
        }

        return true;
    }

    inline void write_file(const std::filesystem::path &path, const std::string &content)
    {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << content;
    }

    inline std::string read_text(const std::filesystem::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        return text.str();
    }

    inline bool contains(const std::string &text, const std::string &part)
    {
        return text.find(part) != std::string::npos;
    }

    // did a build actually produce this. **Beside write_file and not per suite**, because "the binary is
    // there" is the assertion every target case ends on and two spellings of it is two suites that can
    // disagree about whether a directory counts
    inline std::filesystem::path with_exe(const std::filesystem::path &path)
    {
#if defined(_WIN32)
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec)
            && path.extension().empty()
            && std::filesystem::is_regular_file(std::filesystem::path(path.string() + ".exe"), ec)) {
            return std::filesystem::path(path.string() + ".exe");
        }
#endif
        return path;
    }

    inline bool file_exists(const std::filesystem::path &path)
    {
        std::error_code ec;
        return std::filesystem::is_regular_file(with_exe(path), ec);
    }

    inline ProcessResult run_binary(const std::filesystem::path &exe, unsigned timeout_ms = k_default_timeout_ms)
    {
        return run_process({ with_exe(exe).string() }, timeout_ms);
    }

    // a scratch project directory, removed when the test leaves. Named after the *suite* and then the
    // case, so a failure leaves something identifiable behind when the removal is commented out to
    // inspect it - and so two suites cannot collide on a case name
    class ScopedProject
    {
    public:
        ScopedProject(const std::string &suite, const std::string &name) :
            _root(std::filesystem::path(e2e_tmp_dir()) / suite / name)
        {
            std::error_code ec;
            std::filesystem::remove_all(_root, ec);
            std::filesystem::create_directories(_root, ec);
        }

        ~ScopedProject()
        {
            std::error_code ec;
            std::filesystem::remove_all(_root, ec);
        }

        ScopedProject(const ScopedProject &) = delete;
        ScopedProject &operator=(const ScopedProject &) = delete;

        const std::filesystem::path &root() const { return _root; }
        std::filesystem::path build_dir() const { return _root / "build"; }

        // `cd <dir> && echoc <args>`, because the working directory is what project discovery and
        // manifest resolution both read. The root is the default, which is what every case but the
        // ones testing discovery itself wants
        ProcessResult echoc(
            const std::string &args,
            const std::filesystem::path &working_directory,
            const std::vector<std::pair<std::string, std::string>> &extra_env = {}) const
        {
            std::vector<std::string> argv = { echoc_binary() };
            const std::vector<std::string> words = split_command_words(args);
            argv.insert(argv.end(), words.begin(), words.end());
            return run_process(argv, k_default_timeout_ms, working_directory, extra_env);
        }

        ProcessResult echoc(const std::string &args) const { return echoc(args, _root); }

    private:
        std::filesystem::path _root;
    };
};

#endif
