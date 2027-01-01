#include "Compiler/CommandLineOption.h"

#include "Compiler/TargetFacts.h"
#include "Compiler/TerminalCapabilities.h"
#include "Compiler/TestSelection.h"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace
{
    // vocabularies somebody else already owns, adapted to OptionCheck. They report their own
    // "Expected one of: ..." out of their own tables, which is why those values are not listed a
    // second time in the rows below
    bool check_color(const std::string &value, std::string &out_error)
    {
        Compiler::ColorChoice choice = Compiler::ColorChoice::t_auto;
        return Compiler::parse_color_choice(value, choice, out_error);
    }

    bool check_diagnostics(const std::string &value, std::string &out_error)
    {
        Compiler::DiagnosticFormat format = Compiler::DiagnosticFormat::t_auto;
        return Compiler::parse_diagnostic_format(value, format, out_error);
    }

    // and a third, for the same reason and unlike `--link`: a filter's grammar is a tag and a word, needing
    // no working directory and no TargetFacts, so its refusal can happen at the argv word rather than after
    // the module graph has been read
    bool check_filter(const std::string &value, std::string &out_error)
    {
        Compiler::TestFilter filter;
        return Compiler::parse_test_filter(value, filter, out_error);
    }

    std::vector<Compiler::OptionValue> target_os_values()
    {
        std::vector<Compiler::OptionValue> out;
        for (const std::string &name : Compiler::TargetFacts::known_operating_systems()) {
            // never install: the option itself refuses it
            // a value reaches no further than its option
            unsigned int mask = Compiler::accepts::targeting;
            const char *summary = "evaluate conditions as this OS";
            const char *description =
                "Picks the '#[if: os == ...]' arms. 'build' of ios or wasi is a real cross.";
            if (Compiler::TargetFacts::is_emit_only_operating_system(name)) {
                // prove runs nothing, and a law about `usize` is proven at the width this row gives it
                mask = Compiler::accepts::build
                    | Compiler::accepts::lsp
                    | Compiler::accepts::clean
                    | Compiler::accepts::prove;
                summary = "cross-compile; 'run' and 'test' refuse this OS";
                description =
                    "'build', 'lsp', 'clean' and 'prove' only. 'run' and 'test' would pick this OS's "
                    "constants and then execute them on the host.";
            }
            out.push_back({
                name.c_str(),
                mask,
                0,
                summary,
                description
            });
        }
        return out;
    }

    bool check_target_arch(const std::string &value, std::string &out_error)
    {
        if (Compiler::TargetFacts::is_known_architecture(value)) {
            return true;
        }

        out_error = fmt::format(
            "unknown --target-arch '{}', expected one of: {}",
            value, fmt::join(Compiler::TargetFacts::known_architectures(), ", ")
        );
        return false;
    }

    bool check_timeout(const std::string &value, std::string &out_error)
    {
        if (value.empty()) {
            out_error = "a timeout is a number of milliseconds.";
            return false;
        }

        unsigned long parsed = 0;

        for (char c : value) {
            if (c < '0' || c > '9') {
                out_error = "a timeout is a number of milliseconds, got '" + value + "'.";
                return false;
            }
        }

        try {
            parsed = std::stoul(value);
        } catch (...) {
            out_error = "a timeout is a number of milliseconds, got '" + value + "'.";
            return false;
        }

        (void)parsed;
        return true;
    }

    bool check_checker_memory(const std::string &value, std::string &out_error)
    {
        const bool digits = !value.empty() && value.size() <= 9
            && std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });

        if (!digits || std::stoul(value) == 0) {
            out_error = "the checker's memory is a number of megabytes above zero, got '" + value + "'.";
            return false;
        }

        return true;
    }

    unsigned int code_of(Compiler::PrintKind kind)
    {
        return static_cast<unsigned int>(kind);
    }

    unsigned int code_of(Compiler::ExplainKind kind)
    {
        return static_cast<unsigned int>(kind);
    }

    unsigned int code_of(Compiler::OptimizeMode mode)
    {
        return static_cast<unsigned int>(mode);
    }

    unsigned int code_of(Compiler::ProfileFoldKind kind)
    {
        return static_cast<unsigned int>(kind);
    }

    // `<none|module|whole>` for an option that owns its vocabulary, the written metavar otherwise. one
    // place, so a value added to a row shows up in every usage line without a second string being edited
    std::string metavar_of(const Compiler::CommandLineOption &option)
    {
        if (!Compiler::option_takes_a_value(option)) {
            return "";
        }

        if (option.metavar != nullptr) {
            return option.metavar;
        }

        std::string joined = "<";

        for (const Compiler::OptionValue &value : option.values) {
            if (joined.size() > 1) {
                joined += "|";
            }

            joined += value.name;
        }

        return joined + ">";
    }
};

unsigned int Compiler::bit_of(Subcommand id)
{
    switch (id) {
    case Subcommand::t_run:
        return accepts::run;
    case Subcommand::t_build:
        return accepts::build;
    case Subcommand::t_test:
        return accepts::test;
    case Subcommand::t_clean:
        return accepts::clean;
    case Subcommand::t_lsp:
        return accepts::lsp;
    case Subcommand::t_install:
        return accepts::install;
    case Subcommand::t_profile:
        return accepts::profile;
    case Subcommand::t_prove:
        return accepts::prove;
    case Subcommand::t_abi:
        return accepts::abi;
    case Subcommand::t_none:
        return 0;
    }

    return 0;
}

const char *Compiler::category_heading(OptionCategory category)
{
    switch (category) {
    case OptionCategory::t_inputs:
        return "What is built";
    case OptionCategory::t_build:
        return "How it is built";
    case OptionCategory::t_target:
        return "What it is built for";
    case OptionCategory::t_report:
        return "What echoc tells you";
    case OptionCategory::t_removal:
        return "What clean removes";
    case OptionCategory::t_installation:
        return "Where install puts it";
    case OptionCategory::t_general:
        return "General";
    }

    return "";
}

const char *Compiler::exclusion_group_name(ExclusionGroup group)
{
    switch (group) {
    case ExclusionGroup::t_build_mode:
        return "build mode";
    case ExclusionGroup::t_stdlib_use:
        return "standard library";
    case ExclusionGroup::t_none:
        return "";
    }

    return "";
}

// **the table.** one row per option, in the order a help page lists them within their category.
//
// built once on first call rather than as a namespace-scope object, because the rows hold a
// std::vector<OptionValue> and static initialisation order across translation units is not a thing to
// bet a command line on
const std::vector<Compiler::CommandLineOption> &Compiler::command_line_options()
{
    static const std::vector<CommandLineOption> table = {
        {
            // **no `required_by`, and that is a change rather than an omission.** The question this row
            // used to answer from argv alone - does this invocation name its output - stopped being
            // answerable there the moment a manifest could name it: a project declaring targets names its
            // binaries itself, and one declaring several has no single path to give. So the refusal moved
            // to the one place that already owns "which of these is the program", where the manifest is
            // known, and it is still raised before anything is compiled
            Opt::t_output, "output", nullptr, 'o',
            OptionArity::t_value, OptionCategory::t_inputs,
            accepts::build, 0, ExclusionGroup::t_none,
            "<file>", "",
            "where the executable is written",
            "Where to write the executable.\n"
            "  echoc build -o app src/*.eco\n"
            "If you forget it you hear about it before the compile rather than after: a build with "
            "nowhere to put what it made has wasted every second it spent.\n"
            "A project whose manifest declares targets names its own binaries, one per target, under the "
            "module's build directory - so '-o' is not needed there, and means 'put this one somewhere "
            "else'. It takes one path, so it is refused when more than one target is being built.",
            {}, nullptr
        },
        {
            Opt::t_module, "module", nullptr, 'm',
            OptionArity::t_repeated_value, OptionCategory::t_inputs,
            accepts::project, 0, ExclusionGroup::t_none,
            "<manifest>", "",
            "build a module from its manifest",
            "Build a module from its manifest. Point it at the 'module.eco' file or at the directory "
            "holding one, whichever you find easier to type:\n"
            "  echoc build -m lib -o app main.eco\n"
            "  echoc build -m lib/module.eco -o app main.eco\n"
            "You only ever name the modules you care about. The graph is resolved as a whole, so a "
            "library that depends on another pulls the other in too, once, ahead of it, and you never "
            "have to spell out a dependency yourself.\n"
            "When you do name several, the order you write them in is the order they are parsed, never "
            "the order they happen to sit in on disk.",
            {}, nullptr
        },
        {
            Opt::t_target, "target", nullptr, '\0',
            OptionArity::t_repeated_value, OptionCategory::t_inputs,
            accepts::compiling, 0, ExclusionGroup::t_none,
            "<name>", "",
            "the program to build, of the ones declared",
            "Build one of the programs a manifest declares, rather than all of them:\n"
            "  echoc build --target clock\n"
            "  echoc run --target clock\n"
            "A manifest says what its module produces with '#[target: exe { name: ..., entry: ... }]', "
            "naming one of the module's own files as the entry point. That file's top level is the "
            "program; every other file of the module contributes its declarations to all of them.\n"
            "'echoc build' with no target builds every one declared, each into its own binary under the "
            "module's build directory. Name one and only that one is built, and then '-o' may put it "
            "wherever you like. 'echoc run' takes exactly one, since one invocation runs one program.\n"
            "There is no checker on this flag, because the names belong to the manifest rather than to "
            "echoc - a name no target carries is refused with the ones that are.",
            {}, nullptr
        },
        {
            Opt::t_filter, "filter", nullptr, '\0',
            OptionArity::t_repeated_value, OptionCategory::t_inputs,
            accepts::test, 0, ExclusionGroup::t_none,
            "<spec>", "",
            "which tests to run, of the ones there are",
            "Run some of the tests rather than all of them:\n"
            "  echoc test --filter adds_up\n"
            "  echoc test --filter group:parsing --filter group:lexing\n"
            "  echoc test --filter file:src/math.eco\n"
            "A bare word is a test's name. Tag it to select by something else - 'group:', 'file:' or "
            "'module:' - which is the same tagged vocabulary '--link' reads, for the same reason: a "
            "misspelled tag is refused at the word that is wrong rather than read as a name nothing "
            "carries.\n"
            "Written more than once the filters add up, so two '--filter group:' words run both groups. A "
            "'file:' matches any path ending in what you wrote, so you need only enough of it to be "
            "unambiguous.\n"
            "A filter that matches no test at all is a refusal rather than a run of nothing - a test suite "
            "that reports success having executed nothing is the one failure it must not have.",
            {}, check_filter
        },
        {
            Opt::t_workspace, "workspace", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_inputs,
            accepts::test, 0, ExclusionGroup::t_none,
            nullptr, "",
            "test every module of the workspace in one build",
            "Run the tests of this module and of every module its manifest lists as a member:\n"
            "  #[workspace: [\"modules/*\", \"examples/blog\"]]\n"
            "  echoc test --workspace\n"
            "It is the same run as naming each of them with '-m': one build, one runner, and every "
            "module compiled once however many members depend on it. Each member still sees only its own "
            "program - the names its test files declare at file scope stay its own, and a table collected "
            "with 'attr::of' holds what that member's own build would have collected.\n"
            "Packages come from one directory, the workspace root's 'vendor/', so that is where every "
            "member's requirements have to be installed. Narrow the run to one member with "
            "'--filter module:<name>'.\n"
            "A pattern that matches no module is refused, since a member that silently went missing is a "
            "suite that silently stopped running.",
            {}, nullptr
        },
        {
            Opt::t_build_dir, "build-dir", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_inputs,
            // compiling | clean: the server builds nothing and writes no artifact
            accepts::checking | accepts::clean, 0, ExclusionGroup::t_none,
            "<dir>", "",
            "where build artifacts are written",
            "Keep the build's leftovers somewhere other than beside your sources:\n"
            "  echoc build --build-dir /tmp/echo-build -o app main.eco\n"
            "The whole build then lands in that one directory, one subdirectory per module. By default "
            "each module builds into 'ecobuild' beside its own manifest, or into whatever that "
            "manifest's '#[build_dir: ...]' names.\n"
            "A directory you name yourself has to carry echoc's CACHEDIR.TAG before echoc writes into it "
            "or removes anything from it. An empty one is marked for you; one that already holds files "
            "echoc did not put there is refused. That refusal is the whole reason 'echoc clean' cannot "
            "empty your source tree over a typo.",
            {}, nullptr
        },
        {
            Opt::t_package_dir, "package-dir", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_inputs,
            accepts::checking | accepts::lsp, 0, ExclusionGroup::t_none,
            "<dir>", "",
            "directory that holds vendored packages",
            "Override the search for 'vendor/':\n"
            "  echoc build --package-dir /tmp/pkgs -o app\n"
            "A '#[requires: \"libcurl\"]' resolves to '<dir>/libcurl'. Without this flag the "
            "package directory is 'vendor/' beside the entry manifest, or the ancestor named "
            "'vendor' when the entry itself sits inside 'vendor/<pkg>' or "
            "'vendor/<vendor>/<pkg>' - so 'cd vendor/echolang/libcurl && echoc test' still "
            "finds the project's other packages. A 'vendor/' further up, past another "
            "module.eco, is not consulted.\n"
            "It is not an input to a module's cache key: paths are folded as basenames, and "
            "swapping one vendored tree for another changes the source bytes.",
            {}, nullptr
        },
        {
            Opt::t_link, "link", nullptr, '\0',
            OptionArity::t_repeated_value, OptionCategory::t_inputs,
            accepts::compiling, 0, ExclusionGroup::t_none,
            "<requirement>", "",
            "add a link requirement",
            "Tell the linker about something no module declared:\n"
            "  echoc build --link lib:m --link search:/opt/homebrew/lib -o app main.eco\n"
            "Four kinds, and the tag is not optional: 'lib:<name>' for a library, 'framework:<name>' for "
            "a Darwin framework, 'search:<dir>' for a directory to look in, 'object:<file>' for an "
            "object to link straight in.\n"
            "Most of the time you should not need any of them. A module says what it needs with "
            "'#[link:]', and whoever uses that module writes '#[depends:]' and nothing else. This flag "
            "is for the half that belongs to your machine rather than to the module, like a library "
            "installed somewhere nobody could have predicted.\n"
            "Whatever you write here is merged after every manifest's, so a declaration wins and a "
            "search path you give is consulted last.",
            {}, nullptr
        },
        {
            Opt::t_debug, "debug", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_build_mode,
            nullptr, "",
            "keep 'assert' and the runtime checks",
            "Keep 'assert' and the runtime checks the compiler emits for you, like the null check on a "
            "'ptr<T>' to 'T&' narrowing:\n"
            "  echoc build --debug -o app main.eco\n"
            "'run' does this already, 'build' does not, so this is the flag you write when you want a "
            "checked native binary.\n"
            "It decides which checks your program carries and nothing else. Optimization and debug "
            "symbols are separate axes, so a checked build can still be fully optimized. Mix them "
            "however you like.",
            {}, nullptr
        },
        {
            Opt::t_release, "release", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_build_mode,
            nullptr, "",
            "drop 'assert' and the runtime checks",
            "Drop 'assert' and the runtime checks the compiler emits for you:\n"
            "  echoc run --release bench.eco\n"
            "'build' does this already, so the interesting use is the one above: measuring something "
            "without the checks in the way.",
            {}, nullptr
        },
        {
            Opt::t_optimize, "optimize", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_none,
            "<mode>", "module",
            "how hard, and over how much at once",
            "How hard the optimizer works, and how much of your program it may look at once:\n"
            "  echoc build --optimize whole -o app main.eco\n"
            "An ordinary build already optimizes every unit on its own, so reach for this when you want "
            "either less than that or more.\n"
            "It used to be two flags, '-O' and '--no-optimize'. They read like opposites and were not: "
            "one chose what is compiled together, the other whether the pipeline ran at all, so writing "
            "both was legal and meant almost nothing. It is one option with three values now.",
            {
                {
                    "none", accepts::compiling, code_of(OptimizeMode::t_none),
                    "skip the per-unit pipeline",
                    "Skip the pipeline entirely and emit the IR as codegen wrote it. Use it when you want to read "
                    "raw IR, or to find out whether the optimizer is the one miscompiling your program."
                },
                {
                    "module", accepts::compiling, code_of(OptimizeMode::t_module),
                    "optimize each unit on its own",
                    "Optimize each unit on its own, which is what you get when you say nothing at all. Also the "
                    "only mode that leaves a per-module object worth storing, so it is the only one your build "
                    "cache can help with, and that is why it is the default rather than 'whole'."
                },
                {
                    "whole", accepts::compiling, code_of(OptimizeMode::t_whole),
                    "merge every unit, then optimize",
                    "Fold every unit into one module first, then optimize the lot. The optimizer can only inline a "
                    "body it can see, so this is what gets you inlining across module boundaries, and it is the "
                    "mode to reach for when you are shipping.\n"
                    "The catch: there are no per-module objects left afterwards, so it bypasses the cache and "
                    "every build starts over. If you only need one function to stay inlinable, mark it "
                    "'#[inline]' and keep your fast builds."
                }
            },
            nullptr
        },
        {
            Opt::t_debug_symbols, "debug-symbols", nullptr, 'g',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_none,
            nullptr, "",
            "emit DWARF, so you can step through it",
            "Emit DWARF, so a debugger can step through your '.eco' files, line by line, with your own "
            "variable names:\n"
            "  echoc build -g -o app main.eco\n"
            "  lldb ./app\n"
            "On macOS echoc runs 'dsymutil' for you afterwards, because the linker leaves the DWARF "
            "behind in the objects and lldb would find nothing.\n"
            "It also turns --optimize down to none, unless you asked for a level yourself. A line table "
            "over optimized output describes a program nobody wrote, so stepping through one is a good "
            "way to lose an afternoon.\n"
            "Despite the name this is not --debug with a shorter spelling. That pair decides which "
            "checks your program carries, this decides what the object tells a debugger, and a build "
            "with no assertions that you can still step through is exactly the build you tend to want a "
            "debugger for. Use it with 'build', which puts the program where you can open it.",
            {}, nullptr
        },
        {
            Opt::t_no_tbaa, "no-tbaa", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_none,
            nullptr, "",
            "emit no type-based alias metadata",
            "Emit no type-based alias metadata, which is echoc's way of telling the optimizer that two "
            "accesses cannot possibly touch the same storage.\n"
            "  echoc build --no-tbaa -o app main.eco\n"
            "Not a tuning knob: a bisection tool. A well-defined program has to give the same answer "
            "with it and without it, so if yours only works once you pass this, the flag has just told "
            "you something. Either you found a bug in echoc's access-family table, or an 'unsafe' block "
            "in your code is promising something that is not true. Either way, that comparison is what "
            "the flag is for.",
            {}, nullptr
        },
        {
            Opt::t_fixed_hash_seed, "fixed-hash-seed", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_none,
            nullptr, "",
            "hash map keys with no per-process seed",
            "Hash map keys with a constant 0 seed instead of the per-process seed every program "
            "otherwise draws at startup:\n"
            "  echoc build --fixed-hash-seed -o app main.eco\n"
            "A seed is what keeps a map keyed by somebody else's input from being a collision set they "
            "worked out in advance, so leave it on for anything that reads untrusted keys. Turn it off "
            "when a map's iteration order has to be the same on every run of that binary. String hashes "
            "still go through mix, so numbers from before seeding still differ. To repeat one run "
            "without rebuilding, set ECHO_HASH_SEED=<number> instead.",
            {}, nullptr
        },
        {
            Opt::t_track_allocations, "track-allocations", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_none,
            nullptr, "",
            "count outstanding allocations",
            "Have the program keep count of how many allocations are still outstanding, so 'mem::"
            "live_allocations()' can be read from Echo:\n"
            "  echoc run --track-allocations leak_test.eco\n"
            "Without the flag that builtin is refused at compile time rather than quietly answering 0, "
            "so a leak test can never pass because somebody forgot to turn the counter on.\n"
            "It is its own flag rather than something --debug switches on, which means you can leave it "
            "out of a debug build and put it into a release one. Very handy: the build you check for "
            "leaks is then the build you actually ship.",
            {}, nullptr
        },
        {
            Opt::t_alloc_cache, "alloc-cache", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_none,
            nullptr, "",
            "per-thread page heap for small allocations",
            "A per-thread page heap for allocations that fit in one 16 KiB page. Off unless you "
            "write it:\n"
            "  echoc build --alloc-cache -o app main.eco\n"
            "Native only. Wasm keeps libc, and the flag is refused there. Small blocks are "
            "slots in 16 KiB pages with no per-object prefix. A live block above that still "
            "goes to malloc, with a 16-byte prefix so realloc can grow in place.",
            {}, nullptr
        },
        {
            Opt::t_check_refcounts, "check-refcounts", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_none,
            nullptr, "",
            "trap on releasing an already-dead object",
            "Have every class release check that the object it is about to decrement is still alive, "
            "and stop with the type's name when it is not:\n"
            "  echoc run --check-refcounts app.eco\n"
            "A reference counted one time too many frees an object a live handle still points at. "
            "Nothing fails there; the program dies later, in an unrelated allocation, with a pointer "
            "that was never allocated. This flag moves the stop to the release that was one too many.\n"
            "To do that it keeps every class box instead of freeing it, poisoned, so a later release "
            "still finds the poison rather than whatever reused the memory. That leaks by design: the "
            "run costs memory in exchange for naming the fault, which is why it is a flag of its own "
            "and not something --debug switches on.",
            {}, nullptr
        },
        {
            Opt::t_no_stdlib, "no-stdlib", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::checking | accepts::lsp, 0, ExclusionGroup::t_stdlib_use,
            nullptr, "",
            "compile without the standard library",
            "Compile without the standard library:\n"
            "  echoc run --no-stdlib bare.eco\n"
            "'array', 'string', 'die', 'assert' and the 'contract::', 'mem::', 'str::', 'arr::', "
            "'hash::' and 'std::' namespaces are then simply undeclared names. Even '0 .. 10' stops "
            "meaning anything, because a range is an ordinary operator written in Echo rather than "
            "something the compiler knows about.\n"
            "The standard library is a module like any other, so nothing stops you from leaving it out. "
            "Good for a freestanding program, and a fine way to find out how little of Echo is actually "
            "built into echoc.",
            {}, nullptr
        },
        {
            Opt::t_emit_stdlib_header, "emit-stdlib-header", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::compiling, 0, ExclusionGroup::t_stdlib_use,
            nullptr, "",
            "regenerate the embedded stdlib header",
            "Regenerate 'stdlib/build/stdlib_embedded.h' from the standard library sources, which is how "
            "a downloaded echoc carries a standard library at all:\n"
            "  echoc build --emit-stdlib-header -o app main.eco\n"
            "Only interesting if you work on echoc itself. The header embeds the bytes rather than a "
            "file list, so regenerate it whenever you edit a stdlib file and not only when you add one.\n"
            "Rewriting a tracked file is opt-in rather than a side effect of every compile. Refused "
            "beside --no-stdlib, where there would be no standard library to write out.",
            {}, nullptr
        },
        {
            Opt::t_no_hooks, "no-hooks", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::checking, 0, ExclusionGroup::t_none,
            nullptr, "",
            "run none of the manifest's hooks",
            "Build without running any of the root manifest's '#[hook: before_build { ... }]' tools:\n"
            "  echoc build --no-hooks\n"
            "Whatever the hooks would have written is compiled as it is on disk, stale or not. For a "
            "build that must not run anything of somebody else's, and it is what echoc passes itself "
            "when it builds a dependency's tool, since that dependency's hooks are its author's "
            "business and never its consumer's.",
            {}, nullptr
        },
        {
            Opt::t_target_os, "target-os", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_target,
            // not install: what it installs runs on this machine, so another OS's binary has nowhere to go
            accepts::targeting, 0, ExclusionGroup::t_none,
            "<name>", "",
            "evaluate '#[if:]' as if targeting this OS",
            "Look at the code the way another platform sees it. Every '#[if: os == ...]' condition is "
            "evaluated against the name you give here, so the other platform's regions are the ones that "
            "get parsed:\n"
            "  echoc run --target-os linux main.eco\n"
            "One of 'darwin', 'linux', 'windows', 'ios', 'android' or 'wasi'. A name outside that list is an "
            "error rather than a condition that is quietly false, because '#[if: os == darwn]' should "
            "not be a region that vanishes in silence.\n"
            "On Darwin, 'echoc build --target-os ios' is a real cross-compile: objects and C "
            "sources target the iOS simulator SDK (`<arch>-apple-ios15.0-simulator`, this "
            "machine's arch unless '--target-arch' says otherwise). Pass '--ios-device' as "
            "well for the iPhoneOS SDK (`arm64-apple-ios15.0`). 'echoc build --target-os wasi' "
            "is a real cross on every host (`wasm32-unknown-wasip1`, needs a WASI SDK or "
            "`WASI_SDK_PATH`). 'wasi' is refused on 'run' and 'test': those would pick wasi "
            "constants and then execute them on the host. 'echoc run --target-os ios' still "
            "only picks '#[if:]' arms and builds for this machine. 'echoc build --target-os linux' "
            "off Linux, or for another arch, is a real cross too and needs '--sysroot'.\n"
            "'clean' takes it too, because a manifest may hide its '#[depends:]' behind a condition: "
            "without the same flag, the graph 'clean' walks is not the graph your build produced.\n"
            "'lsp' takes 'wasi' so a wasi-only project's '#[wasm:]' is accepted in the editor.\n"
            "'prove' takes 'wasi' so a law is checked where 'usize' is 32 bits wide: a law about "
            "'usize' or 'isize' holds at the width it was proven at, which is this machine's otherwise.",
            target_os_values(), nullptr
        },
        {
            Opt::t_target_arch, "target-arch", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_target,
            // not install, for --target-os's reason
            accepts::targeting, 0, ExclusionGroup::t_none,
            "<name>", "",
            "the same for the architecture",
            "The same thing for '#[if: arch == ...]', against the same closed arch list a condition "
            "admits:\n"
            "  echoc build --target-arch x86_64 -o app main.eco\n"
            "One of 'arm64', 'x86_64' or 'wasm32'. Combined with '--target-os ios' on "
            "'build' it also chooses the simulator triple's arch. '--ios-device' is arm64: an "
            "explicit '--target-arch' other than arm64 is refused, while a host that is not "
            "arm64 still emits arm64 and conditions see arm64 too. '--target-os wasi' on "
            "'build' defaults to wasm32 when this flag is omitted, and refuses any other "
            "arch. An unknown name is an error.",
            {}, check_target_arch
        },
        {
            Opt::t_ios_device, "ios-device", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_target,
            accepts::build, 0, ExclusionGroup::t_none,
            nullptr, "",
            "compile for a physical iPhone",
            "Compile for a physical iPhone rather than the simulator:\n"
            "  echoc build --target-os ios --ios-device --target pbr\n"
            "The triple becomes `arm64-apple-ios15.0` and C sources see the iPhoneOS SDK. Without this "
            "flag `echoc build --target-os ios` stays the simulator. Refused without `--target-os ios`, "
            "off Darwin, or with `--target-arch` other than arm64. Only 'build' takes it: the other "
            "subcommands do not emit an iOS artifact.",
            {}, nullptr
        },
        {
            Opt::t_target_libc, "target-libc", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_target,
            // this machine's arch: a static command, not another OS. install copies it
            accepts::build | accepts::install, 0, ExclusionGroup::t_none,
            "<name>", "",
            "which libc a linux command links",
            "Which libc a linux command is linked against:\n"
            "  echoc build --target-libc musl -o app main.eco\n"
            "  echoc install --target-libc musl\n"
            "'host' is this machine and the default. 'musl' is a static command that runs on Linux 3.2 "
            "and newer. It needs a musl sysroot: a released Linux echoc ships one, or set MUSL_SYSROOT "
            "to a prefix that holds lib/libc.a.\n"
            "'build' and 'install' take it. Off Linux, or with a non-linux '--target-os', it is refused. "
            "A lib target is refused too: a musl image is a static command.",
            {
                { "host", accepts::build | accepts::install, 0,
                    "this machine's libc",
                    "The default. Links against the libc on this machine." },
                { "musl", accepts::build | accepts::install, 0,
                    "static, runs on old linux kernels",
                    "A fully static command. Needs a musl sysroot next to echoc or MUSL_SYSROOT. "
                    "'install' copies it into the install directory." },
            }, nullptr
        },
        {
            Opt::t_sysroot, "sysroot", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_target,
            // not install, for --target-os's reason
            accepts::build, 0, ExclusionGroup::t_none,
            "<dir>", "",
            "the Linux root a linux cross build links against",
            "Build a Linux program on another machine:\n"
            "  echoc build --target-os linux --target-arch arm64 --sysroot ~/roots/debian-arm64 -o app\n"
            "The directory is a Linux root: usr/include, usr/lib with the libc, the C runtime objects "
            "(crt1.o, crti.o) and gcc's crtbegin, and the dynamic loader. '#[cc:]' sources compile "
            "against its headers and '#[link: lib]' resolves in its library directories.\n"
            "A linux build off Linux, or for another arch than this machine's, needs one. On Linux it "
            "also builds against a root other than '/'. The link goes through the lld inside echoc, so "
            "no ELF linker has to be installed. x86_64 and arm64 only. Refused with '--target-libc musl', "
            "which links against a sysroot of its own, and with any '--target-os' but linux.",
            {}, nullptr
        },
        {
            Opt::t_define, "define", nullptr, '\0',
            OptionArity::t_repeated_value, OptionCategory::t_target,
            accepts::project, 0, ExclusionGroup::t_none,
            "<name>", "",
            "declare a flag '#[if: NAME]' can test",
            "Switch on a region of your own code, guarded by '#[if: NAME]':\n"
            "  echoc run --define TRACE --define VERBOSE app.eco\n"
            "Bare names only. There is no '--define NAME=value', because naming a value is what a "
            "'const' declaration is for and echoc would rather have one way to do that than two.\n"
            "A flag you never define is false rather than an error, which is the opposite of how the os "
            "and arch vocabularies behave. It has to be: if an undefined flag were an error, "
            "'#[if: TRACE]' could never take its else arm, which is the arm you spend most of your time "
            "in.",
            {}, nullptr
        },
        {
            Opt::t_target_cpu, "target-cpu", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_target,
            accepts::compiling, 0, ExclusionGroup::t_none,
            "<name>", "",
            "which CPU to select instructions for",
            "Which CPU to optimize and select instructions for:\n"
            "  echoc build --target-cpu native -o app main.eco\n"
            "The default is the platform baseline, never this machine. 'native' is the interesting value "
            "and it is deliberately opt-in: a binary built that way may greet the machine next to yours "
            "with an illegal instruction rather than a diagnostic, and a compiler should not hand you "
            "that by default.\n"
            "It shares a word with --target-os and nothing else. That one changes what a condition sees, "
            "this one changes what comes out: every cost model in the optimizer, and instruction "
            "selection itself, sit downstream of it.",
            {}, nullptr
        },
        {
            Opt::t_target_features, "target-features", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_target,
            accepts::compiling, 0, ExclusionGroup::t_none,
            "<list>", "",
            "features to enable or disable",
            "Turn individual target features on or off, when the CPU name alone is not the answer:\n"
            "  echoc build --target-features +sve,-crc -o app main.eco\n"
            "A comma-separated list, each entry prefixed '+' or '-'. Empty unless you ask for something, "
            "and applied on top of whatever --target-cpu already implies.",
            {}, nullptr
        },
        {
            Opt::t_print, "print", nullptr, 'p',
            OptionArity::t_repeated_value, OptionCategory::t_report,
            accepts::checking, 0, ExclusionGroup::t_none,
            "<what>", "",
            "dump what the compiler built, by layer",
            "Watch what the compiler built, one layer at a time:\n"
            "  echoc run -p ast-resolved -p ir app.eco\n"
            "Ask for two layers and you get two dumps rather than only the last one, which is what makes "
            "'the AST said this, the IR said that' a single command.\n"
            "Each dump writes a '[section]' header, so the output greps cleanly and is stable enough to "
            "assert on in a test.",
            {
                {
                    "ast", accepts::checking, code_of(PrintKind::t_ast),
                    "the AST as parsed",
                    "The AST as parsed, before any semantic pass has touched it. This is your code, as a tree, and "
                    "nothing more."
                },
                {
                    "ast-resolved", accepts::checking, code_of(PrintKind::t_ast_resolved),
                    "the AST after the semantic passes",
                    "The AST after the semantic passes, which is where the interesting reading is. Every deref, "
                    "drop, retain and release is a real node here that does not exist in 'ast', so this is how you "
                    "find out what echoc decided about a reference count without going near the IR."
                },
                {
                    "ir", accepts::compiling, code_of(PrintKind::t_ir),
                    "the merged whole-program LLVM IR",
                    "The LLVM IR, as one whole-program module. Worth knowing: printing it implies the merge, "
                    "because one dump can only look at one module. So what you are reading describes the "
                    "'--optimize whole' build even when you did not ask for one, and 'ir-units' is the dump that "
                    "describes an ordinary build."
                },
                {
                    "ir-units", accepts::compiling, code_of(PrintKind::t_ir_units),
                    "each unit, as the object writer gets it",
                    "Each compilation unit's IR on its own, exactly as the object writer receives it. No merge, so "
                    "this is the only dump that shows what an ordinary build really emits."
                },
                {
                    "symbols", accepts::checking, code_of(PrintKind::t_symbols),
                    "the registered symbol table",
                    "The registered symbol table: the namespace tree holding the types, and the function registry "
                    "holding the overload sets. Read it when echoc cannot find a name you are sure you declared."
                },
                {
                    "instances", accepts::checking, code_of(PrintKind::t_instances),
                    "generic instances and rewired calls",
                    "Which generic instances were minted, which call sites were rewired to them, and which structs "
                    "were instantiated. When a generic goes wrong, start here rather than in the IR."
                },
                {
                    "manifest", accepts::compiling, code_of(PrintKind::t_manifest),
                    "the named manifests, as JSON",
                    "Dump each named manifest as JSON and stop. Unlike every other --print value this is an "
                    "answer, not a dump of something the compiler built: it does not resolve the module graph, "
                    "so a '#[requires:]' that is not on disk yet is still readable.\n"
                    "epm is why. It must not re-implement the attribute grammar, and it reads a manifest "
                    "*before* it has fetched anything. Combine this with another --print value and it is "
                    "refused: those other values need a compile."
                },
                {
                    "decls", accepts::checking, code_of(PrintKind::t_decls),
                    "declarations as JSON",
                    "Dump the resolved declarations as JSON. It is answered once the declarations are "
                    "settled, before the instances and the body checks, so an error in a function body "
                    "is not reported and costs the dump nothing. A declaration that is wrong on its "
                    "own, such as an unknown type or an unmet conformance, still fails it. Under "
                    "prove, or beside ast-resolved or instances, every pass runs. User modules only, "
                    "unless --decls-all is also given. Types are structured trees (prim, string, array, "
                    "map, optional, named, ptr, function). Tool attributes and "
                    "declaration docblocks are included."
                },
                {
                    "tools", accepts::compiling, code_of(PrintKind::t_tools),
                    "dependencies' public tools, as JSON",
                    "List the programs this module's direct dependencies offer - every '#[target: exe]' they "
                    "marked 'public: true', including a require inside a target scope - as JSON, and stop. "
                    "Each comes with the names that select it, the manifest a build of it starts from, and "
                    "the path that build writes the binary to.\n"
                    "Like 'manifest' this is an answer rather than a dump, and it is what 'epm run' reads: the "
                    "rule for which name means which tool lives here and nowhere else. It reads the edges of "
                    "the graph and no source, so it works before a hook has generated anything."
                }
            },
            nullptr
        },
        {
            Opt::t_explain, "explain", nullptr, '\0',
            OptionArity::t_repeated_value, OptionCategory::t_report,
            accepts::checking, 0, ExclusionGroup::t_none,
            "<what>", "",
            "explain a decision the compiler made",
            "Ask echoc why, instead of guessing:\n"
            "  echoc build --explain cache --explain time -o app main.eco\n"
            "These are ordinary output rather than debugging leftovers, and they earn their keep: the "
            "very first run of 'time' turned up that expanding the standard library's source globs cost "
            "more than lexing all 1938 lines of it.\n"
            "Each writes a '[section]' header, so you can grep for the one you wanted.",
            {
                {
                    "cache", accepts::compiling, code_of(ExplainKind::t_cache),
                    "each module's key, and what changed",
                    "Why a module was rebuilt: its cache key, whether a stored object was found, and on a miss the "
                    "input that changed. The report to reach for when a build recompiles something you were sure "
                    "it had cached."
                },
                {
                    "prune", accepts::jitting, code_of(ExplainKind::t_prune),
                    "what the JIT prune dropped",
                    "How many function definitions the JIT threw away before running, and which ones your entry "
                    "point still reaches. 'run' and 'test' only, because only the JIT prunes - and on a 'test' "
                    "the roots it keeps are the tests being run. Written on a 'build' it is a refusal that names "
                    "them, rather than a flag quietly doing nothing."
                },
                {
                    "memory", accepts::compiling, code_of(ExplainKind::t_memory),
                    "live allocations when the program ended",
                    "How many allocations your program still held when it ended, printed by the program itself. "
                    "The odd one out here: it changes what echoc emits rather than reporting what echoc did, which "
                    "is why it implies --track-allocations."
                },
                {
                    "time", accepts::checking, code_of(ExplainKind::t_time),
                    "where the compile spent its time",
                    "Where the compile spent its time, phase by phase, as a tree. Start here before you optimize "
                    "anything about your build."
                }
            },
            nullptr
        },
        {
            Opt::t_diagnostics, "diagnostics", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_report,
            // compiling | clean | profile: the server publishes LSP diagnostics, it does not render any
            accepts::reporting, 0, ExclusionGroup::t_none,
            "<auto|pretty|ascii|json>", "auto",
            "how a diagnostic is drawn",
            "How an error or a warning is drawn:\n"
            "  echoc build --diagnostics json -o app main.eco\n"
            "'json' is JSON Lines, one object per diagnostic and one summary object at the end, which is "
            "what an editor or a language server wants to read. 'pretty' draws the boxes and 'ascii' "
            "keeps to plain characters, for when you want to pick by hand.\n"
            "'auto' picks 'pretty' when stderr is a terminal that can draw it and 'ascii' when it is not, "
            "so a CI log, a Windows console and a golden test all end up with the same plain output and "
            "nobody has to configure anything.\n"
            "Diagnostics go to stderr whichever form you choose, so '2>' is how you capture them.",
            {}, check_diagnostics
        },
        {
            Opt::t_color, "color", "colour", '\0',
            OptionArity::t_value, OptionCategory::t_report,
            // compiling | clean | profile: the server renders nothing
            accepts::reporting, 0, ExclusionGroup::t_none,
            "<auto|always|never>", "auto",
            "colourise diagnostics",
            "Colourise diagnostics:\n"
            "  echoc build --color always -o app main.eco 2> build.log\n"
            "That example is not a mistake. 'always' really does put escape sequences into a file or a "
            "pipe, which is exactly what you want when something downstream renders them back out later. "
            "'never' is the other direction, and 'auto' colours a terminal and nothing else.\n"
            "NO_COLOR, CLICOLOR_FORCE and TERM=dumb are honoured, so a machine that has already said how "
            "it feels about colour does not need this flag at all.",
            {}, check_color
        },
        {
            Opt::t_silent, "silent", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_report,
            // compiling | clean | profile: the server draws no checklist
            accepts::reporting, 0, ExclusionGroup::t_none,
            nullptr, "",
            "do not draw the progress checklist",
            "Stop drawing the checklist that rewrites itself as each module and phase finishes:\n"
            "  echoc build --silent -o app main.eco\n"
            "That is all it silences. Your diagnostics, your warnings and every --print and --explain "
            "dump were asked for by name and stay exactly where they are. A flag that goes quiet because "
            "some other flag was set is a flag you cannot rely on.\n"
            "You may not need it: the checklist is only ever drawn when stderr is a terminal that can be "
            "redrawn, so a pipe, a redirect and a CI log are silent already. There is no --progress on "
            "the other side either, because nobody wants a carriage return in a stored log.",
            {}, nullptr
        },
        {
            Opt::t_verbose, "verbose", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_report,
            accepts::test, 0, ExclusionGroup::t_none,
            nullptr, "",
            "list every test, with how long each one took",
            "List every test under the file it is written in, with how long it took:\n"
            "  echoc test --verbose\n"
            "Without it a run reports a counter and its failures, which is the right answer for a suite "
            "you expect to pass. Ask for this when you want the transcript: every test that ran, passes "
            "included, the milliseconds each one cost, and a count and a total under each file.\n"
            "It also keeps a passing test's own output, indented under its line. That is thrown away "
            "otherwise, and it is the one thing a 'dprint' in a green test has no other way of reaching "
            "you.\n"
            "It replaces the live counter rather than adding to it, so what you read on a terminal is what "
            "a pipe and a CI log record. A failure still gets its full block under the summary, where it "
            "is worth looking twice.",
            {}, nullptr
        },
        {
            Opt::t_timeout, "timeout", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_report,
            accepts::test, 0, ExclusionGroup::t_none,
            "<ms>", "",
            "kill a hanging test after this many ms",
            "Give each test a deadline, in milliseconds:\n"
            "  echoc test --timeout 2000\n"
            "A test that is still running when the clock fires is killed and reported as timed out, "
            "rather than hanging the run until something outside echoc stops it. Zero waits forever, "
            "which is the default and the behaviour a run without this flag has always had.\n"
            "The parent watches the clock - poll, then SIGKILL - so the deadline is milliseconds "
            "and a child that ignores signals still dies. A test that loops forever is then a "
            "located failure, not a CI job that sits until its own limit.",
            {}, check_timeout
        },
        {
            Opt::t_with_stdlib, "with-stdlib", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_removal,
            accepts::clean, 0, ExclusionGroup::t_none,
            nullptr, "",
            "also remove the standard library's store",
            "Also empty the standard library's store:\n"
            "  echoc clean --with-stdlib\n"
            "Cleaning a project leaves that store alone, because every project on this machine shares it "
            "and it is the slowest thing in any build to produce again. Ask for it when you suspect the "
            "stdlib objects themselves, and expect the next build to take a while.",
            {}, nullptr
        },
        {
            Opt::t_dry_run, "dry-run", nullptr, 'n',
            OptionArity::t_flag, OptionCategory::t_removal,
            accepts::clean, 0, ExclusionGroup::t_none,
            nullptr, "",
            "print what would be removed, remove nothing",
            "Print what would be removed and remove nothing:\n"
            "  echoc clean -n\n"
            "A good habit in general, and worth the extra command whenever you have pointed a build "
            "somewhere of your own with --build-dir or '#[build_dir:]'.",
            {}, nullptr
        },
        {
            Opt::t_stdio, "stdio", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_general,
            accepts::lsp, 0, ExclusionGroup::t_none,
            nullptr, "",
            "speak over stdin and stdout",
            "Name the stdio transport:\n"
            "  echoc lsp --stdio\n"
            "It is the only transport echoc has, so writing this flag and omitting it are the same "
            "thing. Several language-server clients pass it by convention - vscode-languageclient "
            "appends it when you ask for stdio - and refusing a name for the default would make those "
            "clients fail for a word that meant nothing.",
            {}, nullptr
        },
        {
            Opt::t_help, "help", nullptr, 'h',
            OptionArity::t_flag, OptionCategory::t_general,
            accepts::all, 0, ExclusionGroup::t_none,
            nullptr, "",
            "print this page, or one option in full",
            "Print a page. Which page depends on what you put around it:\n"
            "  echoc --help\n"
            "  echoc build --help\n"
            "  echoc build --help optimize\n"
            "The last form is where the prose lives: the compact page has one line per option, and the "
            "paragraphs, the values and the gotchas are one command further in.\n"
            "The option name goes in bare, without its dashes, and a short spelling works too: 'echoc "
            "build --help g' is the --debug-symbols page.",
            {}, nullptr
        },
        {
            Opt::t_version, "version", nullptr, 'v',
            OptionArity::t_flag, OptionCategory::t_general,
            accepts::all, 0, ExclusionGroup::t_none,
            nullptr, "",
            "print the version",
            "Print the version this echoc was built as, and exit:\n"
            "  echoc --version",
            {}, nullptr
        },
        {
            Opt::t_decls_all, "decls-all", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_report,
            accepts::checking, 0, ExclusionGroup::t_none,
            nullptr, "",
            "include dependency declarations in --print decls",
            "With --print decls, include declarations from every module in the bundle, including "
            "dependencies and the standard library. Without --print decls it is refused:\n"
            "  echoc build -p decls --decls-all -o app main.eco",
            {}, nullptr
        },
        {
            Opt::t_dir, "dir", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_installation,
            accepts::install, 0, ExclusionGroup::t_none,
            "<dir>", "",
            "the directory programs are installed into",
            "Install somewhere other than your own bin directory:\n"
            "  echoc install --dir /usr/local/bin\n"
            "Without it the directory is $ECHO_BIN_DIR when that is set, and '~/.echo/bin' when it is not "
            "('%LOCALAPPDATA%\\echo\\bin' on Windows, which is where the echoc installer already put "
            "echoc). The directory is created if it does not exist.",
            {}, nullptr
        },
        {
            Opt::t_profile, "profile", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::run | accepts::build, 0, ExclusionGroup::t_none,
            nullptr, "",
            "sample time and count allocations",
            "Sample time, count allocations and copies. `run` writes an .ecoprof and prints a short summary; "
            "`build` instruments the binary:\n"
            "  echoc run --profile app.eco\n"
            "A build without this flag is unchanged. Checks and --optimize stay what the subcommand "
            "already chose (`run` still asserts unless --release). You get line-table DWARF and frame pointers.",
            {}, nullptr
        },
        {
            Opt::t_profile_calls, "profile-calls", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::run | accepts::build, 0, ExclusionGroup::t_none,
            nullptr, "",
            "instrument every call for exact counts",
            "Instrument function entry and exit for exact call counts and times:\n"
            "  echoc run --profile-calls app.eco\n"
            "Implies --profile. Samples still follow the subcommand's --optimize; this is the extra "
            "exact-calls view beside them.",
            {}, nullptr
        },
        {
            Opt::t_profile_stdlib, "profile-stdlib", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::run | accepts::build, 0, ExclusionGroup::t_none,
            nullptr, "",
            "instrument the standard library too",
            "With --profile-calls, also instrument the standard library:\n"
            "  echoc run --profile-calls --profile-stdlib app.eco\n"
            "Implies --profile. Call sites in the standard library need --profile-calls too.",
            {}, nullptr
        },
        {
            Opt::t_coverage, "coverage", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::test, 0, ExclusionGroup::t_none,
            nullptr, "",
            "count which lines and branches tests ran",
            "Instrument the test runner and write per-test coverage under the build directory:\n"
            "  echoc test --coverage\n"
            "Each child maps a file so a failed assert still leaves its counts. After the run echoc "
            "prints one summary line and keeps the files. A compile without this flag is unchanged. "
            "run and build do not take it: covering a binary with no test id is a different product.",
            {}, nullptr
        },
        {
            Opt::t_coverage_stdlib, "coverage-stdlib", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_build,
            accepts::test, 0, ExclusionGroup::t_none,
            nullptr, "",
            "also count the standard library",
            "With --coverage, also plant counters in the standard library:\n"
            "  echoc test --coverage --coverage-stdlib\n"
            "Implies --coverage. Test bodies themselves stay uncounted either way.",
            {}, nullptr
        },
        {
            Opt::t_report, "report", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_report,
            accepts::test, 0, ExclusionGroup::t_none,
            "<file>", "",
            "write a JSON Lines result stream",
            "Write one JSON object per line for the run, each test, and the totals:\n"
            "  echoc test --report results.jsonl\n"
            "A test that stopped with die or a failed assert carries a failure object parsed\n"
            "from the abort text. The terminal listing is unchanged.",
            {}, nullptr
        },
        {
            Opt::t_text, "text", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_report,
            accepts::profile, 0, ExclusionGroup::t_none,
            nullptr, "",
            "print the fuller human-readable profile dump",
            "Print the same summary `run --profile` prints, with more rows and the file's stack counts:\n"
            "  echoc profile --text app.ecoprof",
            {}, nullptr
        },
        {
            Opt::t_folded, "folded", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_report,
            accepts::profile, 0, ExclusionGroup::t_none,
            "<what>", "",
            "write collapsed stacks for a flamegraph",
            "Write collapsed stacks for speedscope or flamegraph.pl:\n"
            "  echoc profile --folded time app.ecoprof",
            {
                { "time", accepts::profile, code_of(ProfileFoldKind::t_time),
                    "sampled inclusive time",
                    "Collapsed stacks weighted by sample count." },
                { "self", accepts::profile, code_of(ProfileFoldKind::t_self),
                    "sampled self time",
                    "Collapsed stacks weighted by the leaf frame's samples." },
                { "allocs", accepts::profile, code_of(ProfileFoldKind::t_allocs),
                    "allocation counts",
                    "Collapsed stacks weighted by allocation count." },
                { "alloc-bytes", accepts::profile, code_of(ProfileFoldKind::t_alloc_bytes),
                    "allocation bytes",
                    "Collapsed stacks weighted by allocated bytes." },
                { "live-bytes", accepts::profile, code_of(ProfileFoldKind::t_live_bytes),
                    "bytes still live at exit",
                    "Collapsed stacks weighted by bytes still allocated at exit." },
                { "copies", accepts::profile, code_of(ProfileFoldKind::t_copies),
                    "copy counts",
                    "Collapsed stacks weighted by copy count." },
                { "copy-bytes", accepts::profile, code_of(ProfileFoldKind::t_copy_bytes),
                    "copied bytes",
                    "Collapsed stacks weighted by copied bytes." },
                { "calls", accepts::profile, code_of(ProfileFoldKind::t_calls),
                    "exact call counts",
                    "Collapsed stacks weighted by --profile-calls counts." },
            }, nullptr
        },
        {
            Opt::t_approve_spec, "approve-spec", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_report,
            accepts::prove, 0, ExclusionGroup::t_none,
            nullptr, "",
            "approve what each law now states, in laws.lock",
            "Write laws.lock beside each checked module's manifest from what its laws state now:\n"
            "  echoc prove --approve-spec\n"
            "A law whose specification differs from its line in laws.lock fails until a person\n"
            "approves it this way. Nothing else writes laws.lock, so review sees every change.\n"
            "Under '--target-os wasi' it is laws.ptr32.lock: a law about 'usize' states something\n"
            "else where a pointer is 32 bits, so each width is approved on its own.",
            {}, nullptr
        },
        {
            Opt::t_audit, "audit", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_report,
            accepts::prove, 0, ExclusionGroup::t_none,
            nullptr, "",
            "list what each law rests on",
            "After the verdicts, list the axioms, the laws that hold only under axioms, the\n"
            "waived obligations and each law's specification identity:\n"
            "  echoc prove --audit",
            {}, nullptr
        },
        {
            Opt::t_emit_obligations, "emit-obligations", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_report,
            accepts::prove, 0, ExclusionGroup::t_none,
            "<dir>", "",
            "write what the checker is asked to check",
            "Write the statement the checker checks, as echo-core text, to <dir>/statement.core,\n"
            "and every certificate the checker accepted to <dir>/<law>.cert:\n"
            "  echoc prove --emit-obligations obligations\n"
            "A certificate in the module's proofs/ directory is offered for its law in place of\n"
            "the one echoc would build.",
            {}, nullptr
        },
        {
            Opt::t_checker_memory, "checker-memory", nullptr, '\0',
            OptionArity::t_value, OptionCategory::t_report,
            accepts::prove | accepts::test, 0, ExclusionGroup::t_none,
            "<MB>", "",
            "the most memory the law checker may hold",
            "Stop the law checker once it holds more than this many megabytes:\n"
            "  echoc prove --checker-memory 16384\n"
            "The law it was searching for is reported as not proven, the rest of the laws are\n"
            "checked again without that search, and nothing is recorded, so the next run searches\n"
            "again. Without this flag the limit is 8 GB, or half the machine's memory where that\n"
            "is less.",
            {}, check_checker_memory
        },
        {
            Opt::t_prove, "prove", nullptr, '\0',
            OptionArity::t_flag, OptionCategory::t_report,
            accepts::test, 0, ExclusionGroup::t_none,
            nullptr, "",
            "prove the laws too, before the tests run",
            "Check the laws 'echoc prove' checks, then run the tests:\n"
            "  echoc test --prove\n"
            "A law that is not proven fails the run before a single test starts. Without this flag a "
            "test run drops every law unread, as 'run' and 'build' do, so the proof search and the "
            "checker cost it nothing.",
            {}, nullptr
        }
    };

    // the identity option_for relies on, asserted where the table is built rather than trusted at every
    // lookup. tests/command_line.cpp pins it too, for a release build where this does not run
    assert(table.size() == static_cast<size_t>(Opt::t_prove) + 1 && "an Opt has no row in the table");

    return table;
}

const Compiler::CommandLineOption &Compiler::option_for(Opt id)
{
    const std::vector<CommandLineOption> &table = command_line_options();
    const size_t index = static_cast<size_t>(id);

    assert(index < table.size() && table[index].id == id && "the option table is out of order");

    return table[index];
}

const Compiler::CommandLineOption *Compiler::option_for_long(const std::string &name)
{
    for (const CommandLineOption &option : command_line_options()) {
        if (name == option.name) {
            return &option;
        }

        if (option.alias != nullptr && name == option.alias) {
            return &option;
        }
    }

    return nullptr;
}

const Compiler::CommandLineOption *Compiler::option_for_short(char shorthand)
{
    if (shorthand == '\0') {
        return nullptr;
    }

    for (const CommandLineOption &option : command_line_options()) {
        if (option.shorthand == shorthand) {
            return &option;
        }
    }

    return nullptr;
}

bool Compiler::option_takes_a_value(const CommandLineOption &option)
{
    return option.arity != OptionArity::t_flag;
}

std::string Compiler::option_flag_names(const CommandLineOption &option)
{
    std::string names;

    if (option.shorthand != '\0') {
        names += "-";
        names += option.shorthand;
        names += ", ";
    }

    names += "--";
    names += option.name;

    if (option.alias != nullptr) {
        names += ", --";
        names += option.alias;
    }

    return names;
}

std::string Compiler::option_spelling(const CommandLineOption &option)
{
    const std::string metavar = metavar_of(option);

    if (metavar.empty()) {
        return option_flag_names(option);
    }

    return option_flag_names(option) + " " + metavar;
}

std::string Compiler::option_value_list(const CommandLineOption &option, Subcommand subject)
{
    const unsigned int wanted = subject == Subcommand::t_none ? ~0u : bit_of(subject);
    std::string joined;

    for (const OptionValue &value : option.values) {
        if ((value.subcommands & wanted) == 0) {
            continue;
        }

        if (!joined.empty()) {
            joined += "|";
        }

        joined += value.name;
    }

    return joined;
}

const Compiler::OptionValue *Compiler::option_value_for_code(
    const CommandLineOption &option,
    unsigned int code
)
{
    for (const OptionValue &value : option.values) {
        if (value.code == code) {
            return &value;
        }
    }

    return nullptr;
}

const std::vector<Compiler::SubcommandInfo> &Compiler::subcommand_table()
{
    static const std::vector<SubcommandInfo> table = {
        {
            Subcommand::t_run, "run", accepts::run,
            "compile a program and run it",
            "Compile your program, link it and run it, without leaving a binary for you to clean up. Modules "
            "that did not change are reused, which makes this the quickest way to try something out:\n"
            "  echoc run app.eco\n"
            "Everything after a bare '--' belongs to your program rather than to echoc:\n"
            "  echoc run app.eco -- --verbose input.txt\n"
            "Assertions and the compiler's runtime checks are on unless you say --release, which is the "
            "opposite of what 'build' does.",
            true,
            nullptr,
            "<sources...>",
            "the .eco files to compile and run",
            "The .eco files to compile and run. Loose files like these become the 'main' module.\n"
            "A '*' is expanded by echoc itself, through the same expander a manifest's '#[sources:]' "
            "uses, so a pattern means the same thing here as it does there. A file you name and echoc "
            "cannot find fails the build rather than being quietly left out.\n"
            "Name none at all and your program is whatever manifest this invocation points at: the one "
            "--module names, or the 'module.eco' in your working directory.",
            true
        },
        {
            Subcommand::t_build, "build", accepts::build,
            "compile and link a native executable",
            "Compile your program and link a real native executable, which needs 'clang' on your PATH "
            "for the link step:\n"
            "  echoc build -o app src/*.eco\n"
            "Assertions and the compiler's runtime checks are off unless you say --debug.\n"
            "Every module that comes from a manifest is served from its stored object for as long as "
            "nothing it depends on has changed, so a second build usually only recompiles the program "
            "itself. That part is never cached, because its unit is where the C 'main' is created.",
            true,
            nullptr,
            "<sources...>",
            "the .eco files to compile",
            "The .eco files to compile. Loose files like these become the 'main' module.\n"
            "A '*' is expanded by echoc itself, through the same expander a manifest's '#[sources:]' "
            "uses, so a pattern means the same thing here as it does there. A file you name and echoc "
            "cannot find fails the build rather than being quietly left out.\n"
            "Name none at all and your program is whatever manifest this invocation points at: the one "
            "--module names, or the 'module.eco' in your working directory.",
            false
        },
        {
            Subcommand::t_install, "install", accepts::install,
            "build the declared programs onto your PATH",
            "Build this project's programs in release and copy them onto your PATH:\n"
            "  echoc install\n"
            "  echoc install --target clock\n"
            "With no '--target', it takes the exe targets marked 'install: true', or every exe when "
            "the manifest marks none. A lib or a test is never installed.\n"
            "They land in '~/.echo/bin' ('%LOCALAPPDATA%\\echo\\bin' on Windows), in $ECHO_BIN_DIR "
            "when that is set, or in '--dir'. Installing twice replaces what was there. The build "
            "itself still sits in the module's build directory, like any 'echoc build'.\n"
            "This is not 'epm install'. That one fetches dependencies into 'vendor/'. This one "
            "installs the project itself.",
            false,
            "It installs the programs a manifest declares: run it beside the 'module.eco', or "
            "point at one with '-m'.",
            nullptr,
            nullptr,
            nullptr,
            false
        },
        {
            Subcommand::t_test, "test", accepts::test,
            "compile and run this project's tests",
            "Run the 'test' blocks of the modules this invocation points at, each one in a process of its "
            "own so that a failure stops that test and nothing else:\n"
            "  echoc test\n"
            "  echoc test --filter group:parsing\n"
            "  echoc test math.eco\n"
            "Like 'run' it links a program and leaves you no binary. Assertions are on unless you say "
            "--release - and a test run without them asserts nothing at all, which is worth knowing before "
            "you ask for one.\n"
            "A 'test' block is compiled only by this command. Every other invocation drops one before it "
            "is ever parsed, so tests cost a normal build nothing and cannot end up in a binary.\n"
            "Only the modules you pointed at are searched. A library you depend on keeps its own tests, "
            "and running them is a matter of pointing at it instead.\n"
            "Laws are not checked unless you ask with --prove; 'echoc prove' checks them alone.",
            true,
            nullptr,
            "<sources...>",
            "the .eco files whose tests to run",
            "The .eco files to compile and take the tests of. Loose files like these become the 'main' "
            "module, exactly as they do under 'run'.\n"
            "Name none at all and the tests are those of whatever manifest this invocation points at: the "
            "one --module names, or the 'module.eco' in your working directory.\n"
            "To run *some* of what is there, this is not the flag - use --filter, which selects by name, "
            "by group, by file or by module.",
            false
        },
        {
            Subcommand::t_prove, "prove", accepts::prove,
            "check this project's laws (experimental)",
            "Prove the 'law' declarations of the modules this invocation points at:\n"
            "  echoc prove\n"
            "  echoc prove math.eco\n"
            "A law states a fact about the program for every value of its parameters. This command "
            "reads the functions a law mentions and shows the claim from what they do, without running "
            "anything. A law that is false is reported with the values that break it.\n"
            "It writes no program. 'echoc test --prove' checks the same laws, then runs the tests.\n"
            "Laws are experimental: what is proven holds, but the syntax may still change, and a large "
            "project can take minutes.\n"
            "Only the modules you pointed at are checked, as with 'test'.",
            true,
            nullptr,
            "<sources...>",
            "the .eco files whose laws to check",
            "The .eco files to read and take the laws of. Loose files like these become the 'main' "
            "module, exactly as they do under 'run'.\n"
            "Name none at all and the laws are those of whatever manifest this invocation points at: the "
            "one --module names, or the 'module.eco' in your working directory.",
            false
        },
        {
            Subcommand::t_clean, "clean", accepts::clean,
            "remove what a build produced",
            "Empty every build directory this project's modules write into:\n"
            "  echoc clean -n\n"
            "  echoc clean\n"
            "Do it in that order the first time. '-n' prints what would go and removes nothing.\n"
            "It parses no source and runs no pass, which is deliberate: which build directories exist "
            "follows from the manifests and from the flags that decide where artifacts go, and reading a "
            "single .eco file to work that out would make 'clean' fail on exactly the program you most "
            "want to clean, the one that does not compile.\n"
            "So it takes the flags that locate a build, like --module, --build-dir and --target-os, and "
            "refuses every flag that describes one. A flag a command accepts and silently ignores is "
            "worse than one it rejects.",
            false,
            "It parses none and runs no pass.",
            nullptr,
            nullptr,
            nullptr,
            false
        },
        {
            Subcommand::t_lsp, "lsp", accepts::lsp,
            "speak LSP over stdio",
            "Speak the Language Server Protocol over stdin and stdout, so an editor can ask echoc about "
            "the program it is looking at:\n"
            "  echoc lsp\n"
            "  echoc lsp -m lib\n"
            "The workspace root arrives from the client's initialize request, or from --module if you "
            "point at one. Nothing is compiled to an executable and nothing is written beside your "
            "sources.\n"
            "Stdout carries only LSP frames. Logging goes to stderr, or to the client as "
            "window/logMessage. A test block is dropped before it is parsed, the same as every command "
            "that is not 'test'.\n"
            "It answers diagnostics, hover, go-to-definition, document symbols, find-references, "
            "workspace symbols, signature help, completion, rename, document highlight and inlay "
            "hints.",
            false,
            "It parses none and runs no pass.",
            nullptr,
            nullptr,
            nullptr,
            false
        },
        {
            Subcommand::t_profile, "profile", accepts::profile,
            "read a profile file and print a summary",
            "Read an .ecoprof file, symbolize it if it is still raw, and print the same summary "
            "`echoc run --profile` prints:\n"
            "  echoc profile app.ecoprof\n"
            "  echoc profile --text app.ecoprof\n"
            "  echoc profile --folded time app.ecoprof",
            true,
            nullptr,
            "<file>",
            "the .ecoprof file to read",
            "The profile file `echoc run --profile` wrote. If it is still raw, this command "
            "symbolizes it from the binary named inside.",
            false
        },
        {
            Subcommand::t_abi, "abi", accepts::abi,
            "compare two interfaces of a framework",
            "List what changed between two interfaces of one framework, the '.ecoi' directories its "
            "builds write beside the image:\n"
            "  echoc abi diff shipped/widgets.ecoi ecobuild/widgets.ecoi\n"
            "Each change is a line. A breaking one is one a program built against the old interface may "
            "not survive: a removed or retyped public function, a '#[frozen]' layout that moved, an enum "
            "case that went, a requirement added with no default, a new abi. The rest is listed and "
            "allowed: a new function, a new case of an unfrozen enum, a new private field.\n"
            "It exits 1 when a change breaks, so a release script can refuse to ship one.",
            true,
            nullptr,
            "diff <old> <new>",
            "the two interfaces to compare",
            "'diff', then the interface a program was built against and the one it is to run against: "
            "two '.ecoi' directories, or their module.eco.",
            false
        }
    };

    return table;
}

const Compiler::SubcommandInfo *Compiler::subcommand_for_word(const std::string &word)
{
    for (const SubcommandInfo &info : subcommand_table()) {
        if (word == info.name) {
            return &info;
        }
    }

    return nullptr;
}

const Compiler::SubcommandInfo &Compiler::subcommand_info(Subcommand id)
{
    for (const SubcommandInfo &info : subcommand_table()) {
        if (info.id == id) {
            return info;
        }
    }

    assert(false && "Subcommand::t_none has no info row - ask the table only about a real command");

    return subcommand_table().front();
}

const char *Compiler::retired_spelling(const std::string &word)
{
    // every spelling the overhaul removed, beside the sentence naming what replaced it. the sentences
    // say what to write rather than that something changed, because the reader wants the new word
    static const std::vector<std::pair<const char *, const char *>> retired = {
        { "-O", "'-O' is retired. Write '--optimize whole' for the merged whole-program build, which is "
                "what it did." },
        { "--no-optimize", "'--no-optimize' is retired. Write '--optimize none'." },
        { "-a", "'-a' is retired. Write '--print ast'." },
        { "--print-ast", "'--print-ast' is retired. Write '--print ast'." },
        { "-ar", "'-ar' is retired. Write '--print ast-resolved'." },
        { "--print-resolved-ast", "'--print-resolved-ast' is retired. Write '--print ast-resolved'." },
        { "--print-ir", "'--print-ir' is retired. Write '--print ir'." },
        { "-pu", "'-pu' is retired. Write '--print ir-units'." },
        { "--print-unit-ir", "'--print-unit-ir' is retired. Write '--print ir-units'." },
        { "-syt", "'-syt' is retired. Write '--print symbols'." },
        { "--print-symbol-table", "'--print-symbol-table' is retired. Write '--print symbols'." },
        { "-pi", "'-pi' is retired. Write '--print instances'." },
        { "--print-instances", "'--print-instances' is retired. Write '--print instances'." },
        { "-ec", "'-ec' is retired. Write '--explain cache'." },
        { "--explain-cache", "'--explain-cache' is retired. Write '--explain cache'." },
        { "-ep", "'-ep' is retired. Write '--explain prune'." },
        { "--explain-prune", "'--explain-prune' is retired. Write '--explain prune'." },
        { "-em", "'-em' is retired. Write '--explain memory'." },
        { "--explain-memory", "'--explain-memory' is retired. Write '--explain memory'." },
        { "-t", "'-t' is retired. Write '--explain time'." },
        { "--timings", "'--timings' is retired. Write '--explain time'." },
        { "-ta", "'-ta' is retired. Write '--track-allocations'." },
        { "--debug-info", "'--debug-info' is retired. Write '--debug-symbols', or '-g'." },
        { "--stdlib", "'--stdlib' is retired. Write '--with-stdlib'." }
    };

    for (const auto &[spelling, sentence] : retired) {
        if (word == spelling) {
            return sentence;
        }
    }

    return nullptr;
}
