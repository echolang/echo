#include "eco.h"
#include "Lexer.h"
#include "AST/ASTLaw.h"
#include "AST/ASTBundle.h"
#include "AST/ASTModule.h"
#include "AST/ASTInterfaceDigest.h"
#include "AST/ASTObjectPrivacy.h"
#include "Compiler/ModuleWarnings.h"
#include "AST/ASTCollector.h"
#include "AST/ASTFileRoot.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTDiagnostic.h"
#include "AST/ASTDiagnosticRenderer.h"
#include "AST/ASTValueType.h"
#include "AST/ASTModuleEmbedder.h"
#include "AST/ASTMonomorphizer.h"
#include "AST/ASTMangler.h"
#include "AST/ASTWasm.h"
#include "AST/FunctionDeclNode.h"
#include "Parser/ManifestParser.h"
#include "Parser/DroppedDeclaration.h"
#include "Parser/ModuleParser.h"
#include "Compiler/LawLock.h"
#include "Compiler/LawProver.h"
#include "Compiler/LawStore.h"
#include "Compiler/BuildHooks.h"
#include "Compiler/BuildLayout.h"
#include "Compiler/CBuild.h"
#include "Compiler/CodegenTarget.h"
#include "Compiler/CommandLine.h"
#include "Compiler/CommandLineHelp.h"
#include "Compiler/CommandLineOption.h"
#include "Compiler/DeclsJson.h"
#include "Compiler/DriverOptions.h"
#include "Compiler/ElfLinker.h"
#include "Compiler/FrameworkBuild.h"
#include "Compiler/FrameworkInterface.h"
#include "Compiler/ParsePipeline.h"
#include "Compiler/Lsp/LspServer.h"
#include "Compiler/CompilerException.h"
#include "Compiler/CrashReport.h"
#include "Compiler/HostTool.h"
#include "Compiler/Install.h"
#include "Compiler/LinkRequirement.h"
#include "Compiler/ModuleCache.h"
#include "Compiler/PhaseTimings.h"
#include "Compiler/ProfileDriver.h"
#include "Compiler/CoverageDriver.h"
#include "Compiler/TestReportWriter.h"
#include "Compiler/AllocRuntime.h"
#include "Compiler/CertificateCache.h"
#include "Compiler/SpawnRuntime.h"
#include "Compiler/ProgramStamp.h"
#include "Compiler/ProgressReporter.h"
#include "Compiler/PublicTools.h"
#include "Compiler/SettledPath.h"
#include "Compiler/TargetFacts.h"
#include "Compiler/TargetSubtarget.h"
#include "Compiler/TestReporter.h"
#include "Compiler/TestRunner.h"
#include "Compiler/TestSelection.h"
#include "Compiler/ViewLifetimes.h"
#include "Compiler/LLVM/LLVMCompiler.h"
#include "Compiler/LLVM/Codegen/TypeLayout.h"

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <llvm/Support/DynamicLibrary.h>
#include <llvm/TargetParser/Host.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <thread>
#include <unordered_set>

// the files an argument names, expanding wildcards. `missing` counts the paths that were named
// literally and are not there - a caller has to refuse those rather than compile what is left, since
// a build that quietly omits one of its inputs is a build that links against nothing
//
// a wildcard matching nothing is deliberately not counted: an empty glob is a pattern with no
// matches, not a file somebody expected to exist
std::vector<std::filesystem::path> get_file_list_from_args(
    const std::vector<std::string> &path_strings,
    std::vector<std::string> &missing
)
{
    std::vector<std::filesystem::path> files;

    for (const auto &path_string : path_strings) {
        std::filesystem::path path{path_string};

        // check for wildcards. through the same expander a manifest's `#[sources:]` uses, so a pattern
        // does not mean one thing on the command line and another in a manifest
        if (path_string.find('*') != std::string::npos) {
            auto paths = Parser::expand_source_pattern(path);

            for (const auto &p : paths) {
                if (std::filesystem::exists(p) && std::filesystem::is_regular_file(p)) {
                    files.push_back(p);
                }
            }
        } else {
            if (std::filesystem::exists(path) && std::filesystem::is_regular_file(path)) {
                files.push_back(path);
            }
            else {
                // named and not there. dropping it silently left the caller reporting "No source
                // files provided" for a path that was very much provided - so one typo in a filename
                // answered with a complaint about something else entirely, and a *second* file on the
                // same command line made the typo vanish without a word
                missing.push_back(path_string);
            }
        }
    }

    return files;
}

// what a `#[if:]` may see, off the command line. **before the parse**, and that is not a preference: the
// conditional filter runs between lexing and pass 1, so what a condition sees has to be settled before a
// single file is read. Everything here comes off the command line, so there is nothing to wait for.
//
// shared with `echoc clean`, which resolves the same facts for the same reason - a manifest may gate its
// `#[depends:]` behind an `#[if:]`, so the graph reached without them is not the graph the build produced
static bool resolve_target_facts(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    Compiler::TargetFacts &out
)
{
    std::string error;

    if (!Compiler::TargetFacts::resolve(
        driver.target_os,
        driver.target_arch,
        driver.defines,
        out,
        error,
        driver.ios_device
    )) {
        diagnostics.render_untyped("Invalid Target", error);
        return false;
    }

    // only an invocation that checks laws parses them; everything else has the filter drop them
    out.laws = driver.checks_laws;

    return true;
}

static bool resolve_manifests(
    const std::vector<std::string> &named_roots,
    bool with_stdlib,
    bool allow_project_discovery,
    const AST::DiagnosticRenderer &diagnostics,
    const Compiler::TargetFacts &facts,
    const std::filesystem::path &package_dir_override,
    std::vector<Parser::ModuleManifest> &out,
    std::vector<std::filesystem::path> &out_roots,
    Parser::ManifestRead read = Parser::ManifestRead::t_full
)
{
    Parser::ManifestScratch scratch(facts);

    if (!Compiler::resolve_front_end_manifests(
        named_roots,
        with_stdlib,
        allow_project_discovery,
        Compiler::discovery_directory(),
        package_dir_override,
        scratch,
        out,
        out_roots,
        read
    )) {
        scratch.bundle.collector.print_issues(diagnostics);
        return false;
    }

    return true;
}

// one program this invocation produces.
//
// **there is one of these whether or not a target was declared.** A module declaring no `#[target:]` is
// one program whose entry is every file root of it and whose path came from `-o` - which is what every
// program compiled before targets existed was - so nothing downstream has an arm for "no targets"
struct Program
{
    // the declaring target's name, empty when no target declared this program. what the checklist calls
    // it, and what `argv[0]` reads under `run`
    std::string name;

    std::string entry_module;

    // the one file of that module whose root is the program. **empty means every file root of it**, and
    // that is the shape a target-less program has always had
    std::filesystem::path entry_file;

    std::filesystem::path output;

    // whose `#[target: ...] { ... }` scopes this program opens. **Deliberately not derivable from `name`**:
    // a test run has no target name at all and still opens every test target of every module it was
    // pointed at, and a target-less build opens nothing while naming nothing either.
    //
    // read only through Parser::module_contribution_for, which is the one owner of what a module compiles
    Parser::ActiveTargets active_targets;

    // settled here with the Program. a lib has no entry and a different
    // suffix; everything else is a command. the whole row, so run_front_end
    // copies it once rather than overwriting exec_model on the invocation's
    Compiler::CodegenTarget codegen;

    // false for a program whose laws a `test --prove` reads as a build compiles it, its tests not in it
    bool compiles_tests = true;
};

// the laws of a run, read once in every program of it that compiles other sources
struct LawSession
{
    Compiler::LawLockLedger ledger;

    // the files of the certificate store any program of the run read or wrote
    std::set<std::filesystem::path> certificates;

    // each law's result in the first program that has it, or in the first that breaks it
    std::vector<Compiler::LawResult> laws;

    // every error a program of the run already showed, see says_something_new
    std::set<std::string> shown_errors;

    // the programs read so far, and whether each one's laws were
    size_t programs = 0;
    bool complete = true;
};

// what an invocation settles once, before any program is compiled.
//
// **the split is the whole of what a target costs.** Which modules there are, what platform they are read
// for, and where their artifacts go are facts about the *invocation*; parsing them and generating code is
// work done per *program*. Resolving the module graph a second time to find out what a manifest declares
// would be a second answer to a question that already has an owner, so it is resolved here, once, and
// handed down to every program built from it
struct Invocation
{
    Compiler::TargetFacts target_facts;
    Compiler::CodegenTarget codegen;

    // **every manifest this project reaches**, in dependency order - which, since a `#[target: ...] { }`
    // scope may declare a `#[depends:]`, is no longer the same set as the modules a given program
    // compiles. Parser::module_contribution_for, asked of a program's active targets, is that
    // narrower answer
    std::vector<Parser::ModuleManifest> manifests;

    // the user's roots only, never the standard library - this is what "which module is the program" is
    // asked of, and being told "the standard library" would answer it wrongly
    std::vector<std::filesystem::path> roots;

    // the loose `.eco` files named on the command line, expanded
    std::vector<std::filesystem::path> sources;

    Compiler::BuildLayout layout;

    // the modules whose `test` blocks this invocation compiles, by name. **empty for everything but
    // `echoc test`**, so a normal build's tokens never reach a parser that would keep one.
    //
    // settled here beside `roots` because it is derived from them and from nothing else: an invocation
    // compiles the tests of the modules it pointed at, which is the same separation `roots` exists for
    std::set<std::string> test_modules;

    // the modules whose laws this invocation proves: the roots under `prove` and `test --prove`, empty
    // otherwise. which `#[target: test]` scopes open is a different question, `resolve_programs`'
    std::set<std::string> checked_modules;

    // the `#[target: test]`s this invocation selected, empty when the entry manifest declares none or when
    // this is not a test invocation.
    //
    // **beside `programs` rather than inside one**, because a test target is not a program: a test run
    // compiles the module exactly once whichever targets were named, and what a target contributes is a
    // *selection* over the tests that come out. Several of them therefore mean one compile and a union,
    // where several `exe` targets mean several builds
    std::vector<Parser::ModuleTarget> test_targets;

    // a test run pointed at more than one root and no sources. the roots are all libraries to a `main`
    // module that holds nothing but the runner's entry point
    bool several_test_roots = false;

    std::vector<Program> programs;

    // every C header this invocation's C builds hashed, shared by each program's stamp probes and build.
    // a cache, so a const Invocation can still fill it
    mutable Compiler::CHeaderDigests c_headers;
};

// builds the bundle both `run` and `build` compile: the stdlib module, the manifest modules, then the
// main module with the user's sources. one function rather than two copies, because the copies had
// already drifted - `build` never created a stdlib module at all, so any program calling `mem::` or
// `std::math::` compiled under `run` and failed under `build`
//
// **the manifests arrive resolved.** Which modules there are is an invocation-wide fact and this runs once
// per program - see Invocation
static int build_bundle(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Invocation &invocation,
    const Program &program,
    const std::vector<const Parser::ModuleManifest *> &manifests,
    AST::Bundle &bundle,
    Parser::ModuleParser &parser
)
{
    // the manifest modules first, in dependency order, and the loose sources after them - so a program on
    // the command line can name anything a manifest declared, and no manifest can name it back. That is
    // the same one-way rule that holds between two manifests, for the same reason
    const std::vector<std::filesystem::path> &source_files = invocation.sources;

    if (!source_files.empty() && Compiler::manifest_claims_main_module(manifests)) {
        std::cerr << "A manifest already declares the '" << ECO_MAIN_MODULE_NAME
                  << "' module, so the source files on the command line have nowhere to go."
                  << std::endl;
        return 1;
    }

    const Compiler::ParseRequest parse_request{
        manifests,
        invocation.roots,
        program.active_targets,
        source_files,
        !driver.no_stdlib,
        {},
        invocation.several_test_roots
            ? Compiler::root_program_plans(invocation.manifests, program.active_targets, invocation.roots)
            : std::vector<Compiler::RootProgramPlan>{}
    };

    if (const std::optional<Compiler::FrontEndFailure> failure =
            Compiler::parse_front_end_bundle(parse_request, bundle, parser)) {
        if (failure->diagnostic.has_value()) {
            diagnostics.render(*failure->diagnostic);
            diagnostics.render_summary(1, 0, false);
        }
        else {
            diagnostics.render_untyped(failure->title, failure->message);
        }

        return 1;
    }

    // regenerating the embeddable header is a build step, not a compile step. running it on
    // every `echoc run` would rewrite a tracked file as a side effect of compiling
    if (driver.emit_stdlib_header) {
        if (bundle.modules.find_module_ptr("stdlib") == nullptr) {
            std::cerr << "--emit-stdlib-header needs the standard library in the build." << std::endl;
            return 1;
        }

        AST::write_embedded_stdlib(
            STDLIB_SOURCE_DIR,
            STDLIB_SOURCE_DIR "/build/stdlib_embedded.h"
        );
    }

    if (driver.prints(Compiler::PrintKind::t_symbols)) {
        // two stores, deliberately: the namespace tree holds the types, the function registry
        // holds the overload sets
        std::cout << bundle.collector.namespaces.root().debug_dump_symbols() << std::endl;
        std::cout << "[functions]" << std::endl;
        std::cout << bundle.collector.functions.debug_dump() << std::endl;
    }

    if (driver.prints(Compiler::PrintKind::t_ast)) {
        for (const auto &mod : bundle.modules) {
            std::cout << "Module: " << mod->debug_description() << std::endl;
        }
    }

    return 0;
}

// the same dump, after the semantic passes have rewritten the tree. its own flag rather than a
// replacement for -a, because the two answer different questions and both get asked: -a is what the
// parser produced, and this is what codegen will actually walk
//
// that difference is not cosmetic. every implicit thing in this language is made explicit by a pass -
// each auto-deref by AST::PointerAdjuster, each destructor call, retain and release by
// AST::OwnershipPass - and none of them exists yet at -a time. checking that a reference count
// balances means reading the tree *here*
static void print_resolved_ast(const Compiler::DriverOptions &driver, AST::Bundle &bundle)
{
    if (!driver.prints(Compiler::PrintKind::t_ast_resolved)) {
        return;
    }

    for (const auto &mod : bundle.modules) {
        std::cout << "Module: " << mod->debug_description() << std::endl;
    }
}

// manifest roots plus loose `.eco` files as a module of their own
static std::set<std::string> invocation_root_modules(const Invocation &invocation)
{
    std::set<std::string> result;

    for (const Parser::ModuleManifest &manifest : invocation.manifests) {
        if (Compiler::manifest_is_a_root(manifest, invocation.roots)) {
            result.insert(manifest.name);
        }
    }

    if (!invocation.sources.empty()) {
        result.insert(ECO_MAIN_MODULE_NAME);
    }

    return result;
}

// the roots, minus the toolchain. `-p decls` describes the program
static std::unordered_set<std::string> decls_user_modules(const Invocation &invocation)
{
    std::unordered_set<std::string> names;

    for (const std::string &name : invocation_root_modules(invocation)) {
        const auto manifest = std::find_if(
            invocation.manifests.begin(),
            invocation.manifests.end(),
            [&name](const Parser::ModuleManifest &m) { return m.name == name; }
        );

        if (manifest == invocation.manifests.end() || !Compiler::is_compiler_supplied_module(*manifest)) {
            names.insert(name);
        }
    }

    // a framework root's declarations are its whole image's: every module it is made of
    for (const Parser::ModuleManifest &manifest : invocation.manifests) {
        if (manifest.framework != manifest.name && names.count(manifest.framework) > 0) {
            names.insert(manifest.name);
        }
    }

    return names;
}

static void print_decls(
    const Compiler::DriverOptions &driver,
    const Invocation &invocation,
    AST::Bundle &bundle
)
{
    if (!driver.prints(Compiler::PrintKind::t_decls)) {
        return;
    }

    std::cout << Compiler::decls_as_json(bundle, decls_user_modules(invocation), driver.decls_all);
}

// **a dump of the checked program is the whole of what was asked.** `-p decls` exists for tools, which
// read the JSON and have no use for a binary - and a generator run from a hook asks this once per
// build, so going on to generate, optimize and link the program it described is a second full build
// nobody looks at. true once the front end has answered, and each command then stops where it stands
static bool answered_by_the_front_end(const Compiler::DriverOptions &driver)
{
    return driver.prints(Compiler::PrintKind::t_decls);
}

// where the kernel's certificates for this invocation's laws are kept: the first checked module's build
// directory, so `clean` reaches them. none for loose sources, whose directory is thrown away
static std::filesystem::path certificate_cache_of(const Invocation &invocation)
{
    if (!invocation.sources.empty()) {
        return {};
    }

    for (const Parser::ModuleManifest &manifest : invocation.manifests) {
        if (invocation.checked_modules.contains(manifest.name)
            && invocation.layout.prepare_module_dir(manifest) == Compiler::BuildDirState::t_ready) {
            return invocation.layout.module_dir(manifest) / "law-certificates";
        }
    }

    return {};
}

static bool law_failed(const Compiler::LawResult &law)
{
    return law.verdict != Compiler::LawVerdict::t_proven && law.verdict != Compiler::LawVerdict::t_waived
        && law.verdict != Compiler::LawVerdict::t_assumed;
}

// how much less than proven a verdict that is no failure says
static int law_reservation(Compiler::LawVerdict verdict)
{
    return verdict == Compiler::LawVerdict::t_waived ? 2 : verdict == Compiler::LawVerdict::t_assumed ? 1 : 0;
}

// what two programs say of one law, each field at its worst: a report never says more than every program showed
static void merge_law(Compiler::LawResult &known, Compiler::LawResult &&law)
{
    const auto join = [](std::vector<std::string> &into, const std::vector<std::string> &more) {
        for (const std::string &one : more) {
            if (std::find(into.begin(), into.end(), one) == into.end()) {
                into.push_back(one);
            }
        }
    };

    join(known.axioms, law.axioms);
    join(known.assumes, law.assumes);
    join(known.targets, law.targets);
    join(known.waived_in_range, law.waived_in_range);

    known.vacuity = std::max(known.vacuity, law.vacuity);

    // one type that keeps what a law assumes is enough, whichever program has it
    known.kept_by_no_type = known.kept_by_no_type && law.kept_by_no_type;

    const bool worse = law_failed(law) ? !law_failed(known)
        : !law_failed(known) && law_reservation(law.verdict) > law_reservation(known.verdict);

    if (worse) {
        known.verdict = law.verdict;
        known.detail = std::move(law.detail);
        known.counterexample = std::move(law.counterexample);
        known.statement = std::move(law.statement);
        known.specification = std::move(law.specification);
        known.verification = std::move(law.verification);
    }
}

// adds what one program says of its laws. false when it is not the first and breaks none the ones before kept
static bool merge_laws(LawSession &session, const Program &program, std::vector<Compiler::LawResult> laws)
{
    session.programs++;

    if (session.programs == 1) {
        session.laws = std::move(laws);
        return true;
    }

    bool broke = false;

    // two laws of one name are told apart by their order
    std::unordered_set<size_t> met;

    for (Compiler::LawResult &law : laws) {
        size_t known = 0;

        while (known < session.laws.size()
            && (met.contains(known) || session.laws[known].module != law.module || session.laws[known].file != law.file
                || session.laws[known].name != law.name)) {
            known++;
        }

        met.insert(known);
        const bool is_new = known == session.laws.size();

        if (law_failed(law) && (is_new || !law_failed(session.laws[known]))) {
            broke = true;

            if (law.detail.empty()) {
                law.detail = program.name.empty() ? "with no target's scope open" : fmt::format("in the target '{}'", program.name);
            }
        }

        if (is_new) {
            session.laws.push_back(std::move(law));
        }
        else {
            merge_law(session.laws[known], std::move(law));
        }
    }

    return broke;
}

// notes what this program's errors say, and answers whether any of them is new to the run
static bool says_something_new(LawSession &session, const AST::Bundle &bundle)
{
    bool is_new = false;

    for (const auto &issue : bundle.collector.issues) {
        if (!issue->is_critical()) {
            continue;
        }

        const AST::Diagnostic said = AST::to_diagnostic(*issue);
        const std::string file = said.primary.file != nullptr ? said.primary.file->get_path().string() : "";

        is_new = session.shown_errors.insert(fmt::format(
            "{}:{}:{} {} {}",
            file, said.primary.start.line, said.primary.start.column, said.code.value_or(""), said.message
        )).second || is_new;
    }

    return is_new;
}

// the analysis pipeline between parsing and codegen. shared for the same reason build_bundle is:
// a pass added to one entry point and forgotten in the other is a silent behaviour difference.
// Compiler::run_semantic_pipeline is the sequence; this is the driver's ProgressStep, dump, flush
// and summary around it
static int run_semantic_passes(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    AST::Bundle &bundle,
    const Compiler::CompilerOptions &options,
    const Invocation &invocation,
    const Program &program,
    LawSession &session
)
{
    bool repeated = false;

    Compiler::ProgressStep step(
        Compiler::ProgressReporter::instance(),
        Compiler::ProgressPhase::t_semantic_passes
    );

    // a generator's decls pass asks once per build, and the instances and the type checker cost it
    // the most for nothing it prints. a dump of the checked tree beside it still needs them, and so
    // does a law, which is about that tree
    const bool declarations_only = answered_by_the_front_end(driver)
        && !driver.checks_laws
        && !driver.prints(Compiler::PrintKind::t_ast_resolved)
        && !driver.prints(Compiler::PrintKind::t_instances);

    Compiler::run_semantic_pipeline(bundle, options, [&](AST::Monomorphizer &monomorphizer) {
        if (driver.prints(Compiler::PrintKind::t_instances)) {
            // **the one dump written while a progress row is live.** Every other one in this file sits
            // between steps, which is the measure of whether the steps are placed right - so this is the
            // whole of the suspend list rather than the first entry in one
            Compiler::ProgressReporter::instance().suspend();
            std::cout << monomorphizer.debug_dump_instances() << std::endl;
        }
    }, declarations_only);

    // a law is about the resolved tree, so it is checked once that tree has no errors of its own
    if (driver.checks_laws && !bundle.collector.has_critical_issues()) {
        Compiler::ScopedPhase phase("laws");
        Compiler::LawRun run;
        run.approve_specifications = driver.approve_specifications;
        run.emit_obligations = driver.emit_obligations;
        run.checker_memory = driver.checker_memory;
        run.certificate_cache = certificate_cache_of(invocation);
        run.proof_store = Compiler::law_store_directory();
        run.witnesses = driver.audit || driver.format == Compiler::DiagnosticFormat::t_json;
        run.ledger = &session.ledger;
        run.kept_certificates = &session.certificates;

        // each program states its own, so the ones after the first go beside it
        if (session.programs > 0 && !run.emit_obligations.empty()) {
            run.emit_obligations /= program.name.empty() ? "without-targets" : program.name;
        }

        const bool broke = merge_laws(session, program, Compiler::prove_laws(bundle, run));
        repeated = !says_something_new(session, bundle) && !broke;
    }
    else {
        session.complete = false;
    }

    // a later program with nothing new to say about any law says nothing
    if (repeated) {
        const bool passed = !bundle.collector.has_critical_issues();
        step.finish(passed);
        AST::retire_laws(bundle, {});
        return passed ? 0 : 1;
    }

    if (session.programs > 1 || (session.programs == 1 && !session.complete)) {
        diagnostics.render_untyped("In Another Program", fmt::format(
            "what follows is about {}, which compiles other sources than the program read before it.",
            program.name.empty() ? std::string("this module as its consumers compile it, no target's scope open")
                : fmt::format("the target '{}'", program.name)
        ));
    }

    // **closed before anything is printed**, so the row is above the diagnostics that explain it rather
    // than under them. The driver learns the outcome here, from the collector, which is the moment the
    // row can honestly be drawn
    const bool compiled = !bundle.collector.has_critical_issues();
    step.finish(compiled);

    print_resolved_ast(driver, bundle);
    print_decls(driver, invocation, bundle);

    // **stdout is flushed first, always.** Diagnostics go to stderr and a JIT'd program's output goes to
    // stdout; the two are unbuffered and buffered respectively, so a reader that merged them would see
    // them out of order without this
    std::cout.flush();

    bundle.collector.print_issues(diagnostics);

    // the view lifetime experiment, off unless asked for: it renders and collects nothing
    if (compiled) {
        Compiler::check_view_lifetimes(bundle, diagnostics);
    }

    diagnostics.render_summary(
        bundle.collector.error_count(),
        bundle.collector.warning_count(),
        compiled
    );

    // checked and reported, and no part of what codegen walks. an unchecked run retired them at parse
    if (compiled && driver.checks_laws) {
        AST::retire_laws(bundle, {});
    }

    return compiled ? 0 : 1;
}

// what a build reuses and what it has to produce.
//
// Only manifest modules are cacheable, and the entry module never is: its unit is where the C `main` is
// created, so serving it from a store would leave codegen with no entry point to attach one to. It is also the
// module being edited, so it would miss every time anyway.
struct ModuleArtifact
{
    // where the freshly compiled object must be written
    std::filesystem::path object;

    // the sidecar to write once that object exists, so the next miss can name what changed
    std::filesystem::path record;

    // the warnings its object-private bodies raised, which a hit replays - Compiler::module_warnings_path
    std::filesystem::path warnings;

    // why a sealed object under this key was still not reused, for `--explain cache`. empty when none is
    std::string held_back;
};

struct ModulePlan
{
    // no compilation unit is created for these, and their stored object is linked instead
    std::set<std::string> cached;

    // the objects already on disk, in module order
    std::vector<std::filesystem::path> reused;

    // what each freshly compiled module is to leave behind, by module name. A module absent from this map is
    // not cacheable, and its object goes to a scratch path beside the executable.
    //
    // one map rather than one per artifact: the two paths are decided together and are always both present or
    // both absent, so two containers would only offer a way for them to disagree
    std::map<std::string, ModuleArtifact> emit_to;

    // name → stored object, only for modules that grow counters
    std::map<std::string, std::filesystem::path> objects;

    // name → the warnings record beside each reused object, read while planning so one that does not
    // read is a miss. replayed in place of its dormant bodies
    std::map<std::string, std::vector<AST::Diagnostic>> replay;
};

// decides, per manifest module, whether its object can be reused.
//
// **and prepares the store while it is there**, which is the one thing it writes: a marker is what makes a
// directory removable, and preparing on the miss path alone leaves a fully-cached project's directory
// unmarked - see the call below. So this is where a build provisions, not only where it plans
static ModulePlan plan_module_artifacts(
    const Compiler::BuildLayout &layout,
    const std::vector<const Parser::ModuleManifest *> &manifests,
    const std::map<std::string, Compiler::ModuleCacheKey> &keys,
    const std::string &entry_module,
    const Compiler::CompilerOptions &options,
    AST::Bundle &bundle
)
{
    ModulePlan plan;

    for (const Parser::ModuleManifest *entry : manifests) {
        const Parser::ModuleManifest &manifest = *entry;
        if (manifest.name == entry_module) {
            continue;
        }

        // **its object is the framework image**: no unit of its own, and bodies only a caller's analysis
        // reads, as for any other module served from elsewhere
        if (options.codegen.provided_by_image(manifest.name)) {
            plan.cached.insert(manifest.name);
            plan.replay.emplace(manifest.name, std::vector<AST::Diagnostic>{});
            continue;
        }

        auto found = keys.find(manifest.name);
        if (found == keys.end()) {
            continue;
        }

        const std::filesystem::path object = Compiler::module_object_path(manifest, found->second, layout);
        const std::filesystem::path warnings = Compiler::module_warnings_path(manifest, found->second, layout);

        // **before the hit, so a store in use always carries its marker**, not only one that was written to
        // today. Preparing on the miss path alone leaves a fully-cached project's directory unmarked and
        // therefore unremovable, which is a `clean` that works only after a build that changed something
        const Compiler::BuildDirState state = layout.prepare_module_dir(manifest);

        const bool compiler_supplied = Compiler::is_compiler_supplied_module(manifest);
        const bool stores_coverage = options.coverage_instruments_module(compiler_supplied);

        // deliberately not gated on that: a read-only store still serves what is already in it, and a build
        // that refused to reuse an object it can see would be slower for no reason at all
        // the warnings record is part of the hit, read and not only found: a reused module's private bodies
        // are not analysed, so an object without it would build silently where its compile warned
        const bool object_hit = Compiler::cached_object_is_hit(object);
        std::vector<AST::Diagnostic> replayed;
        std::string held_back;

        if (object_hit) {
            if (!Compiler::module_warnings_are_stored(warnings)) {
                held_back = "its object is there, but not the record of the warnings it raised";
            }
            else if (!Compiler::coverage_allows_reuse(options, compiler_supplied, object)) {
                held_back = "its object is there, but not the coverage map a --coverage build reads";
            }
            else if (!Compiler::read_module_warnings(warnings, bundle, replayed)) {
                held_back = "its object is there, but the record of the warnings it raised does not read";
            }
        }

        if (object_hit && held_back.empty()) {
            plan.cached.insert(manifest.name);
            plan.reused.push_back(object);
            plan.replay.emplace(manifest.name, std::move(replayed));
            if (stores_coverage) {
                plan.objects.emplace(manifest.name, object);
            }
            continue;
        }

        // **an unwritable store is not an error.** A read-only library directory, a toolchain installed
        // system-wide, a full disk: the module is compiled to a scratch object and simply not kept. Failing
        // the build over a missed optimization would make a cache a liability
        if (state != Compiler::BuildDirState::t_ready) {
            continue;
        }

        plan.emit_to[manifest.name] = ModuleArtifact{
            object, Compiler::module_inputs_path(manifest, layout), warnings, std::move(held_back) };
        if (stores_coverage) {
            plan.objects.emplace(manifest.name, object);
        }
    }

    return plan;
}

// **the whole-program path.** An optimized or dumped build folds every unit into one module first, because both
// the O3 pipeline and the IR dump can only look at one - and that is exactly what a per-module object cache
// cannot have. So the two are mutually exclusive by construction rather than by a warning: `-O` and `-p` get
// whole-program optimization and no cache, everything else gets the cache.
// the cache key of every manifest module. Computed whenever anything downstream reads one - the plan, or
// `--explain-cache` - and skipped entirely otherwise, because a key costs a read of every source in the
// build and a whole-program build reuses nothing
static bool compute_cache_keys(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const std::vector<const Parser::ModuleManifest *> &manifests,
    const Compiler::CompilerOptions &options,
    const Compiler::TargetFacts &facts,
    const std::set<std::string> &test_modules,
    const Parser::ActiveTargets &active_targets,
    const Compiler::BuildLayout &layout,
    AST::Bundle &bundle,
    const AST::ObjectPrivacy &privacy,
    std::map<std::string, Compiler::ModuleCacheKey> &out_keys
)
{
    Compiler::ScopedPhase phase("cache keys");

    // what a later module is keyed on of each one, read off the parse - see AST::interface_digest. only a
    // checked run kept any law tokens to leave out
    std::map<std::string, uint64_t> interfaces;
    for (auto &module_ptr : bundle.modules) {
        const std::vector<std::pair<size_t, size_t>> laws = driver.checks_laws
            ? Parser::law_token_ranges(module_ptr->tokens)
            : std::vector<std::pair<size_t, size_t>>{};

        interfaces.emplace(module_ptr->name, AST::interface_digest(*module_ptr, privacy, laws));
    }

    std::string error;
    if (!Compiler::compute_module_keys(
        manifests,
        options,
        facts,
        test_modules,
        active_targets,
        driver.optimize_is_whole_program(),
        layout,
        &interfaces,
        out_keys,
        error
    )) {
        diagnostics.render_untyped("Module Cache Error", error);
        return false;
    }

    return true;
}

// what the build decided, per module: reused, or compiled and why.
//
// **it reports the plan rather than re-deriving it from the filesystem.** Asking again would be a second
// answer to a question the plan already owns, and the two could disagree - which is exactly the bug this
// diagnostic exists to help find
static void report_cache_plan(
    const Compiler::DriverOptions &driver,
    const std::vector<const Parser::ModuleManifest *> &manifests,
    const std::map<std::string, Compiler::ModuleCacheKey> &keys,
    const ModulePlan &plan,
    const std::string &entry_module_name,
    bool bypassed
)
{
    if (!driver.explains(Compiler::ExplainKind::t_cache)) {
        return;
    }

    std::cout << "[cache]" << std::endl;

    if (bypassed) {
        std::cout << "  bypassed: an optimized or dumped build is whole-program, so no module object is "
                     "reusable" << std::endl;
    }
    else if (!plan.cached.empty() && !driver.reuses_module_bodies()) {
        // the one reason a reused module is still analysed in full, said once rather than per line
        std::cout << "  analysed in full: "
                  << (driver.checks_laws
                      ? "a law reads the bodies it calls"
                      : "a dump of the analysed tree prints every body")
                  << std::endl;
    }

    for (const Parser::ModuleManifest *entry : manifests) {
        const Parser::ModuleManifest &manifest = *entry;

        auto found = keys.find(manifest.name);
        if (found == keys.end()) {
            continue;
        }

        const Compiler::ModuleCacheKey &key = found->second;

        std::cout << "  " << manifest.name << "  " << key.hex << "  ";

        if (plan.cached.count(manifest.name) > 0) {
            std::cout << "hit";

            if (!bypassed && driver.reuses_module_bodies()) {
                std::cout << "  (its private bodies were not analysed)";
            }

            std::cout << std::endl;
            continue;
        }

        std::cout << "miss";

        // three different reasons a module is not being reused, and they have to read differently: it is the
        // program, its store cannot be written, or one of its inputs changed. Only the last is about the source
        auto artifact = plan.emit_to.find(manifest.name);
        if (artifact == plan.emit_to.end()) {
            if (bypassed) {
                std::cout << std::endl;
            }
            else if (manifest.name == entry_module_name) {
                std::cout << "  (the program itself is never cached)" << std::endl;
            }
            else {
                std::cout << "  (its cache directory is not writable)" << std::endl;
            }
            continue;
        }

        // a sealed object the plan held back says why. one under the key's own name that was not sealed
        // is one this user's echoc did not write, which explain_miss, comparing inputs, would otherwise
        // call a compiler change
        std::error_code ec;
        const std::string why = !artifact->second.held_back.empty()
            ? artifact->second.held_back
            : std::filesystem::is_regular_file(artifact->second.object, ec)
            ? "an object is there, but this user's echoc did not seal it"
            : Compiler::explain_miss(artifact->second.record, key);

        if (!why.empty()) {
            std::cout << "  (" << why << ")";
        }

        std::cout << std::endl;
    }
}


// emits every module that was not reused, then links the reused objects together with them.
//
// the module's object goes straight into the cache rather than being emitted elsewhere and copied: an object in
// the store is by definition one this compiler just produced for that exact key, and a copy step is one more
// thing that can half-succeed.
static bool emit_and_link_modules(
    LLVMCompiler &compiler,
    const Compiler::BuildLayout &layout,
    const std::string &output,
    const ModulePlan &plan,
    const std::vector<Compiler::LinkRequirement> &link,
    const std::map<std::string, Compiler::ModuleCacheKey> &keys,
    const std::filesystem::path *reuse_record
)
{
    std::vector<std::filesystem::path> objects = plan.reused;

    // a module with nowhere to be stored - the entry module, or anything not from a manifest - gets a
    // scratch object. **inside the build directory and not beside the executable**: an
    // `out.main.o` nobody asked for, that no command removes, and that every project's
    // .gitignore would have to know about
    //
    // the cache key hex is in the filename, same identity a stored object carries, so a link
    // reuse record can key on paths instead of hashing object bytes
    const auto object_for = [&](const std::string &module_name) -> std::filesystem::path {
        auto found = plan.emit_to.find(module_name);
        if (found != plan.emit_to.end()) {
            return found->second.object;
        }

        auto key = keys.find(module_name);
        if (key != keys.end()) {
            return layout.scratch_object(module_name + "-" + key->second.hex);
        }

        return layout.scratch_object(module_name);
    };

    if (!compiler.emit_objects(object_for, objects)) {
        return false;
    }

    return compiler.link_program(output, objects, link, reuse_record);
}

// the inputs each freshly emitted module was built from, so the next miss can name what changed.
//
// best effort: a store that cannot be written is a cache that will miss next time, which is slow rather than
// wrong. Refusing the build over it would make an unwritable directory fatal to compiling.
//
// **one walk.** `.inputs` describes a stored object, so it stays on `emit_to`. the embed sidecar is
// for every keyed module, including the entry: that is what the next `compute_module_keys` folds, and
// ProgramStamp asks that before the frontend. an entry that never writes one never sees a changed
// `std::embed` file
static void store_module_records(
    const ModulePlan &plan,
    const std::map<std::string, std::string> &warning_records,
    const std::map<std::string, Compiler::ModuleCacheKey> &keys,
    const std::map<std::string, std::vector<std::filesystem::path>> &embedded_paths,
    const Compiler::BuildLayout &layout,
    const std::vector<const Parser::ModuleManifest *> &manifests
)
{
    for (const Parser::ModuleManifest *entry : manifests) {
        const Parser::ModuleManifest &manifest = *entry;
        auto found = keys.find(manifest.name);
        if (found == keys.end()) {
            continue;
        }

        auto artifact = plan.emit_to.find(manifest.name);
        if (artifact != plan.emit_to.end()) {
            Compiler::write_inputs_record(artifact->second.record, found->second);

            // none means the front end did not flatten one, and the next build misses rather than guess
            auto warnings = warning_records.find(manifest.name);
            if (warnings != warning_records.end()) {
                Compiler::write_module_warnings(artifact->second.warnings, warnings->second);
            }
        }

        // **a reused module keeps the list its own compile wrote.** its bodies were dormant this build, so
        // no `std::embed` in them was read - writing what was would truncate the list its key folds
        if (plan.cached.count(manifest.name) > 0) {
            continue;
        }

        auto embedded = embedded_paths.find(manifest.name);
        if (embedded == embedded_paths.end()) {
            continue;
        }

        if (layout.prepare_module_dir(manifest) != Compiler::BuildDirState::t_ready) {
            continue;
        }

        Compiler::write_embed_inputs_record(
            Compiler::module_embed_inputs_path(
                layout.module_dir(manifest),
                manifest.name,
                found->second.embed_identity
            ),
            embedded->second
        );
    }
}

// prints a codegen exception and answers the process status a subcommand returns for it.
//
// one function for the same reason resolve_options is one: both subcommands answer this the same way
// and a second spelling would let them drift. the status is part of the rule, not the caller's - a
// module whose codegen threw part way through a function is neither runnable nor linkable, and
// printing the diagnostic and then carrying on would report success on a failed compile: the
// exit code would say 0 while MCJIT ran over a half-built module, or the emit path would write
// objects for one that may be null or only partly linked. the e2e corpus' `expect:` asserts it
static int report_compiler_exception(
    const AST::DiagnosticRenderer &diagnostics,
    const Compiler::CompilerException &e
)
{
    std::cout.flush();

    // InternalCompilerException is a sibling of ASTCompilerException, not a subclass, so the
    // catch beside compile_bundle names the common base. left uncaught an ICE is std::terminate,
    // abort, and on Darwin CrashReporter holding the e2e worker until the deadline SIGKILLs it -
    // with the verifier text sitting in the exception and never on the captured stream
    if (const AST::IssueRecord *issue = e.as_issue()) {
        // the same renderer Collector::print_issues uses, so the two cannot drift on how an issue reads
        diagnostics.render_issue(*issue);
    } else {
        diagnostics.render_untyped("Internal Compiler Error", e.what());
    }

    diagnostics.render_summary(1, 0, /*compiled=*/false);

    return 1;
}

// everything both subcommands do before codegen, and the answers they carry into it.
//
// one function for the same reason build_bundle and run_semantic_passes are one each: a phase added to one
// entry point and forgotten in the other is a silent behaviour difference, and the two tails below are all
// that legitimately differ - `run` merges and JITs, `build` emits objects and links.
// a sanitizer build frees what the others leak on the way out, so a leak report means a leak
static bool sanitizer_frees_at_exit()
{
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
    return true;
#endif
    return false;
}

// `build` and `install` free one bundle per target. the others leave it to the process exit
static bool abandons_ast_at_exit(const Compiler::DriverOptions &driver)
{
    if (sanitizer_frees_at_exit()) {
        return false;
    }

    return driver.subcommand != Compiler::Subcommand::t_build
        && driver.subcommand != Compiler::Subcommand::t_install;
}

// the AST's teardown, started once codegen stops reading it, on its own thread so its memory is
// gone while ISel peaks. `abandon` is run's and test's exit: finish() lets the module being freed end
// and leaks the rest, as those subcommands always did with all of it
class AstRelease
{
public:
    AstRelease(std::vector<std::unique_ptr<AST::Module>> modules, bool abandon) :
        _modules(std::move(modules)), _abandon(abandon)
    {
        _thread = std::thread([this] {
            for (std::unique_ptr<AST::Module> &module : _modules) {
                if (_stop.load(std::memory_order_relaxed)) {
                    return;
                }
                module.reset();
            }
        });
    }

    AstRelease(const AstRelease &) = delete;
    AstRelease &operator=(const AstRelease &) = delete;

    ~AstRelease() {
        _stop.store(_abandon, std::memory_order_relaxed);
        _thread.join();

        if (_abandon) {
            for (std::unique_ptr<AST::Module> &module : _modules) {
                (void)module.release();
            }
        }
    }

private:
    std::vector<std::unique_ptr<AST::Module>> _modules;
    bool _abandon = false;
    std::atomic<bool> _stop = false;
    std::thread _thread;
};

struct FrontEnd
{
    // **borrowed, not copied.** Which modules there are, what platform they were read for and where
    // artifacts go are the invocation's answers, settled before the first program is compiled - see
    // Invocation. Holding them again here made two live answers to each, and a build of several targets
    // deep-copied the whole manifest graph once per target to do it. The Invocation outlives every
    // FrontEnd built from it, both being locals of the subcommand
    const Invocation *invocation = nullptr;

    // which of that invocation's programs this front end is for. **the only thing here that differs
    // between two of them**, which is why it is a pointer rather than five copied fields: a per-program
    // fact forgotten on the way in is one that silently reads as the previous program's
    const Program *program = nullptr;

    Compiler::CompilerOptions options;

    // usize width for this program, from the emit row. lives as long as this FrontEnd
    // so parse, typecheck, and codegen (integer literals) agree. restoring on destroy
    // is what keeps an in-process wasm32 compile from poisoning later tests
    std::optional<AST::PointerSizeScope> pointer_size;
    std::optional<Compiler::LLVM::LayoutQueryScope> layout_query;

    // empty unless something downstream reads one - see needs_cache_keys
    std::map<std::string, Compiler::ModuleCacheKey> cache_keys;

    // **which objects this program reuses, decided once, before the semantic passes** - the passes skip
    // a reused module's private bodies, so codegen planning again could disagree with what was analysed.
    // empty for a whole-program build and for a front end that links no per-module objects
    ModulePlan plan;

    // the warnings record each module the plan emits owes, flattened right after the semantic passes,
    // while the files a span points into still exist - Compiler::module_warnings_record
    std::map<std::string, std::string> warning_records;

    // a framework's interface, planned off the checked parse and written once its image linked
    Compiler::FrameworkInterface interface;

    // **the modules this program compiles, in dependency order** - which is not every module the project
    // has: a dependency reached only through some other target's `#[target: ...] { #[depends:] }` is not
    // one of them. Filled once, in run_front_end.
    //
    // pointers into the invocation's list rather than copies, and a *different type* from that list
    // deliberately: a reader that means "everything this project reaches" and one that means "what this
    // program is made of" are two questions, and the compiler is what keeps a new reader from picking the
    // wrong one by writing the name it half-remembered
    std::vector<const Parser::ModuleManifest *> compiled;

    // the laws of the run this front end is one program of, for the command that reports them
    LawSession *session = nullptr;

    // set once codegen is done with the AST. declared after everything above so it is joined first
    std::unique_ptr<AstRelease> released_ast;

    // spellings over the two above, so a reader says what it wants rather than which carrier holds it
    const std::vector<const Parser::ModuleManifest *> &manifests() const { return compiled; }
    const Compiler::TargetFacts &target_facts() const { return invocation->target_facts; }
    const std::set<std::string> &test_modules() const {
        static const std::set<std::string> none;
        return program->compiles_tests ? invocation->test_modules : none;
    }
    const std::set<std::string> &checked_modules() const { return invocation->checked_modules; }
    const Compiler::BuildLayout &layout() const { return invocation->layout; }
    const std::string &entry_module() const { return program->entry_module; }
    const std::filesystem::path &entry_file() const { return program->entry_file; }

    // what one module contributes to *this* program - its sources, dependencies, link line and C build,
    // with whatever scopes this program opened folded in. The one owner of that question, asked here
    // rather than each reader picking a field off the manifest
    Parser::ModuleContribution contribution(
        const Parser::ModuleManifest &manifest,
        std::string *out_link_error = nullptr
    ) const {
        return Parser::module_contribution_for(manifest, program->active_targets, out_link_error);
    }
};

// where an artifact goes when the program is a loose .eco file rather than a project: there is no manifest
// to put one beside, so nothing here is worth keeping and nothing should be left behind. Per process, so
// two builds running at once do not share a directory one of them is going to remove
static std::filesystem::path fallback_scratch_dir()
{
#if defined(_WIN32)
    const int pid = _getpid();

    // not `%TEMP%`: Defender treats a newly-linked unsigned exe there as a dropper
    // and blocks the thread. stdlib objects already live under `%LOCALAPPDATA%\echo`
    if (const char *local = std::getenv("LOCALAPPDATA"); local != nullptr && *local != '\0') {
        return std::filesystem::path(local) / "echo" / "scratch" / std::to_string(pid);
    }
#else
    const int pid = getpid();
#endif

    return std::filesystem::temp_directory_path() / "echoc" / std::to_string(pid);
}

// keying a module reads every one of its sources, so it is not free. Only two things ever look at a key: the
// plan, which a whole-program build does not have, and `--explain-cache`
static bool needs_cache_keys(const Compiler::DriverOptions &driver)
{
    return !driver.whole_program || driver.explains(Compiler::ExplainKind::t_cache);
}

// what a refusal quotes back when it has to name a set, joined the one way.
//
// four refusals here name one - the targets a `--target` could have meant, the programs a `run` was handed
// several of, the tests a `--filter` matched none of - and they are the ones a user compares side by side,
// so they read alike by sharing this rather than by each being got right
template <typename T, typename Spell>
static std::string comma_list(const std::vector<T> &items, Spell spell)
{
    std::string list;

    for (const T &item : items) {
        if (!list.empty()) {
            list += ", ";
        }

        list += spell(item);
    }

    return list;
}

static std::string target_name_list(const std::vector<Parser::ModuleTarget> &targets)
{
    return comma_list(targets, [](const Parser::ModuleTarget &target) { return target.name; });
}

static std::string test_name_list(const std::vector<Compiler::TestCase> &tests)
{
    return comma_list(tests, Compiler::test_display_name);
}

// the declared targets this invocation builds, or a refusal naming what there was to choose from.
//
// **`--target` has no checker on its option row**, deliberately: the names belong to the manifest and not
// to echoc, so this is the first point at which one can be wrong, and it is the only one that can say what
// the right ones were
static bool select_targets(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Parser::ModuleManifest &entry,
    std::vector<Parser::ModuleTarget> &out
)
{
    // **the subcommand decides which kinds it is even looking at**, and without this arm `echoc build`
    // starts building the test targets a manifest declares: they are in the same list, and a target with no
    // entry file would then be handed to codegen as a program whose body is every file root
    const auto accepts = [&](Parser::TargetKind kind) {
        if (Compiler::checks_as_one_program(driver.subcommand)) {
            return kind == Parser::TargetKind::t_test;
        }

        // `install` for `run`'s reason, plus one more: a lib has no entry and nothing to put on a PATH
        if (driver.subcommand == Compiler::Subcommand::t_run
            || driver.subcommand == Compiler::Subcommand::t_install) {
            return kind == Parser::TargetKind::t_executable;
        }

        return Parser::is_buildable_target(kind);
    };

    std::vector<Parser::ModuleTarget> candidates;

    for (const Parser::ModuleTarget &target : entry.targets) {
        if (accepts(target.kind)) {
            candidates.push_back(target);
        }
    }

    const auto refuse_lib = [&](const Parser::ModuleTarget &target) {
        const char *kind = target.kind == Parser::TargetKind::t_framework ? "framework" : "lib";

        if (driver.subcommand == Compiler::Subcommand::t_install) {
            diagnostics.render_untyped("Nothing To Install", fmt::format(
                "'{}' is a {} target, and 'install' installs programs. Build it with "
                "'echoc build --target {}'.",
                target.name, kind, target.name
            ));
            return;
        }

        diagnostics.render_untyped("No Entry To Run", fmt::format(
            "'{}' is a {} target and has no entry to run. Build it with 'echoc build --target {}'.",
            target.name, kind, target.name
        ));
    };

    // `install: true` is a default, nothing more
    // unnamed, the marked exes are what `install` takes, or every exe when none is marked
    // named, `--target` wins whatever the marks say
    if (driver.targets.empty() && driver.subcommand == Compiler::Subcommand::t_install) {
        std::vector<Parser::ModuleTarget> marked;

        std::copy_if(
            candidates.begin(),
            candidates.end(),
            std::back_inserter(marked),
            [](const Parser::ModuleTarget &target) { return target.install; }
        );

        if (!marked.empty()) {
            candidates = std::move(marked);
        }
    }

    if (driver.targets.empty()) {
        // run and install both skip libs
        // the empty-candidate loop is the one place that still sees the original list, so the
        // two refusals cannot drift
        if (candidates.empty()
            && (driver.subcommand == Compiler::Subcommand::t_run
                || driver.subcommand == Compiler::Subcommand::t_install)) {
            for (const Parser::ModuleTarget &target : entry.targets) {
                if (Parser::is_library_target(target.kind)) {
                    refuse_lib(target);
                    return false;
                }
            }
        }

        out = candidates;
        return true;
    }

    for (const std::string &named : driver.targets) {
        auto declared = std::find_if(
            entry.targets.begin(),
            entry.targets.end(),
            [&named](const Parser::ModuleTarget &target) { return target.name == named; }
        );

        if (declared == entry.targets.end()) {
            diagnostics.render_untyped("No Such Target", fmt::format(
                "'{}' declares no target called '{}'. It declares: {}.",
                entry.name, named, target_name_list(candidates)
            ));
            return false;
        }

        if (!accepts(declared->kind)) {
            if ((driver.subcommand == Compiler::Subcommand::t_run
                    || driver.subcommand == Compiler::Subcommand::t_install)
                && Parser::is_library_target(declared->kind)) {
                refuse_lib(*declared);
                return false;
            }

            diagnostics.render_untyped("No Such Target", fmt::format(
                "'{}' declares no target called '{}'. It declares: {}.",
                entry.name, named, target_name_list(candidates)
            ));
            return false;
        }

        // a name written twice is one program, not two links over one path
        if (std::none_of(out.begin(), out.end(), [&named](const Parser::ModuleTarget &target) {
            return target.name == named;
        })) {
            out.push_back(*declared);
        }
    }

    return true;
}

// **the modules whose `test` blocks this build compiles**, and the sole answer to that question.
//
// two readers, and they have to agree or the cache is unsound rather than merely ineffective:
// Parser::ModuleParser, which decides what the token filter keeps, and Compiler::compute_module_keys, which
// decides what object those tokens are stored under.
//
// only the roots, never a dependency - a project's `echoc test` runs the project's tests, and a library it
// depends on is somebody else's module with somebody else's tests. That is the separation `Invocation::roots`
// already exists for, applied to a second question
static std::set<std::string> resolve_test_modules(
    const Compiler::DriverOptions &driver,
    const Invocation &invocation
)
{
    // `prove` reads the same modules and runs no test, so a test body is not its to type-check
    if (driver.subcommand != Compiler::Subcommand::t_test) {
        return {};
    }

    return invocation_root_modules(invocation);
}

// the modules whose laws this invocation proves
static std::set<std::string> resolve_checked_modules(
    const Compiler::DriverOptions &driver,
    const Invocation &invocation
)
{
    if (!driver.checks_laws) {
        return {};
    }

    return invocation_root_modules(invocation);
}

// what a program's laws are read off, spelled: each module it compiles, with its sources and what it reaches
static std::string law_sources(const Invocation &invocation, const Program &program)
{
    std::string out = program.compiles_tests && !invocation.test_modules.empty() ? "tests\n" : "";

    for (const Parser::ModuleManifest *manifest :
        Compiler::program_manifests(invocation.manifests, program.active_targets, invocation.roots)) {
        const Parser::ModuleContribution made = Parser::module_contribution_for(*manifest, program.active_targets);
        out += manifest->name + "\n";

        for (const std::filesystem::path &path : made.sources) {
            out += "  " + path.string() + "\n";
        }

        for (const std::filesystem::path &path : made.depends) {
            out += "  > " + path.string() + "\n";
        }
    }

    return out;
}

// **a law outside a target's scope holds in every program that compiles it**, and a scope may declare what
// a call in it resolves to. so beside the tests' program: the module as a consumer compiles it, no scope
// open, and each program a checked module builds. only the ones whose sources differ from all before
static void add_law_programs(Invocation &out, const std::set<std::string> &roots)
{
    std::vector<Program> candidates(1);

    for (const Parser::ModuleManifest &manifest : out.manifests) {
        if (!roots.contains(manifest.name)) {
            continue;
        }

        for (const Parser::ModuleTarget &target : manifest.targets) {
            if (target.kind != Parser::TargetKind::t_test) {
                Program &program = candidates.emplace_back();
                program.name = target.name;
                program.active_targets[manifest.name].insert(target.name);
            }
        }
    }

    std::set<std::string> known = { law_sources(out, out.programs.front()) };

    for (Program &program : candidates) {
        program.entry_module = out.programs.front().entry_module;
        program.codegen = out.codegen;
        program.compiles_tests = false;

        if (known.insert(law_sources(out, program)).second) {
            out.programs.push_back(std::move(program));
        }
    }
}

// **which programs this invocation produces, and where each one goes.**
//
// the one owner of *"a build that points at several roots and gives no sources has no answer
// to which of these is the program"*. a manifest naming its targets is that answer written
// down, so this is where the two meet
static bool resolve_programs(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    Invocation &out
)
{
    // an entry point has to come from somewhere, and there are two natural spellings because there are two
    // natural shapes of program: a script is a file, an application is a project.
    //
    // loose sources on the command line become the `main` module. Otherwise the program is *the manifest
    // this invocation pointed at* - the one `-m`, or the module.eco in the working directory - whatever it
    // happens to call itself. A build that points at several roots and gives no sources has no answer to
    // "which of these is the program", and guessing would pick one silently
    const Parser::ModuleManifest *entry = nullptr;

    // **a test run has no "which of these is the program" to answer.** every root it was pointed at
    // contributes its tests to one runner, so several of them are a request and not an ambiguity
    out.several_test_roots = Compiler::checks_as_one_program(driver.subcommand)
        && out.sources.empty() && out.roots.size() > 1;

    // the first root, in the order they were named: it lends the runner its build directory
    const Parser::ModuleManifest *first_root = nullptr;

    if (out.several_test_roots) {
        for (const std::filesystem::path &root : out.roots) {
            first_root = Compiler::manifest_at_root(out.manifests, root);

            if (first_root != nullptr) {
                break;
            }
        }

        if (first_root == nullptr) {
            std::cerr << "Internal: none of the root manifests is among the resolved modules." << std::endl;
            return false;
        }

        if (Compiler::manifest_claims_main_module(out.manifests)) {
            std::cerr << "A manifest declares the '" << ECO_MAIN_MODULE_NAME
                      << "' module, which a test run over several manifests needs for its runner."
                      << std::endl;
            return false;
        }
    }
    else if (out.sources.empty()) {
        if (out.roots.size() != 1) {
            if (out.roots.empty()) {
                std::cerr << "No source files provided, and no 'module.eco' in the working directory."
                          << std::endl;
            }
            else {
                std::cerr << "Several manifests were given and no source files, so it is ambiguous which "
                             "module is the program. Name its sources on the command line, or build one "
                             "manifest at a time." << std::endl;
            }
            return false;
        }

        // the root's own name, resolved through the loaded set rather than from the path - the manifest
        // decides what its module is called. Through Compiler::manifest_is_a_root and not a comparison
        // of its own, which is what taught it that `-m lib` and `-m lib/module.eco` are one root
        auto found = std::find_if(out.manifests.begin(), out.manifests.end(), [&out](const Parser::ModuleManifest &manifest) {
            return Compiler::manifest_is_a_root(manifest, out.roots);
        });

        if (found == out.manifests.end()) {
            std::cerr << "Internal: the root manifest '" << out.roots.front().string()
                      << "' is not among the resolved modules." << std::endl;
            return false;
        }

        entry = &*found;
    }
    else {
        const bool manifest_is_the_program = std::any_of(
            out.manifests.begin(),
            out.manifests.end(),
            [](const Parser::ModuleManifest &manifest) { return manifest.name == ECO_MAIN_MODULE_NAME; }
        );

        if (manifest_is_the_program) {
            std::cerr << "A manifest already declares the '" << ECO_MAIN_MODULE_NAME
                      << "' module, so the source files on the command line have nowhere to go."
                      << std::endl;
            return false;
        }
    }

    // **the layout before the programs**, because a target's binary is a path this owns. It is a function
    // of the entry manifest and `--build-dir`, both of which are settled by here, and resolving it once is
    // what stops two answers disagreeing about a directory one of them has written into
    out.layout = Compiler::BuildLayout::resolve(
        driver.build_dir,
        out.several_test_roots ? first_root : entry,
        out.roots,
        fallback_scratch_dir(),
        out.several_test_roots
    );

    // **the one refusal a build directory can earn, and it is asked before anything is built.** An
    // unwritable store is never fatal - it is an optimization - but a directory that is somebody else's
    // is a build pointed at the wrong place, and writing into it and reporting nothing is how a later
    // `echoc clean` would delete their work
    const std::string foreign = out.layout.first_foreign_directory(out.manifests);

    if (!foreign.empty()) {
        diagnostics.render_untyped("Build Directory In Use", foreign);
        return false;
    }

    // **a test run is one compile, whatever it was pointed at.** There is no entry file - in test mode no
    // file root becomes the program at all - so there is nothing here for a target to vary, and every
    // declared one it selected narrows which tests run instead. That is why this arm is ahead of all of the
    // executable reasoning below rather than a case inside it: none of "which of these is the program",
    // "run runs one" or "-o is one path" is a question a test invocation has
    if (Compiler::checks_as_one_program(driver.subcommand)) {
        // **a declared test target narrows only when it is asked for by name.** `echoc test` runs every test
        // the module has, which is what a person means by it - so an unnamed target is a *saved* selection
        // rather than one in force. Selecting all of them instead would make two targets mean the union of
        // their narrowings, and a module declaring a bare `#[target: test]` beside a narrow one would then
        // run the narrow one's tests and call that everything. `prove` opens the same scopes so a law
        // written in one is visible
        if (entry != nullptr && !driver.targets.empty()
            && !select_targets(driver, diagnostics, *entry, out.test_targets)) {
            return false;
        }

        const bool proving = driver.subcommand == Compiler::Subcommand::t_prove;

        if (out.several_test_roots && !driver.targets.empty()) {
            diagnostics.render_untyped("No Such Target", proving
                ? "'--target' names a target one manifest declares, and this run checks the laws of "
                  "several. Narrow them with '--filter', which selects by module too."
                : "'--target' names a test target one manifest declares, and this run's tests are those of "
                  "several. Narrow them with '--filter', which selects by module too.");
            return false;
        }

        if (entry == nullptr && !driver.targets.empty()) {
            diagnostics.render_untyped("No Such Target", proving
                ? "'--target' names a target a manifest declares, and this run checks the laws of "
                  "the source files on the command line. Narrow them with '--filter' instead."
                : "'--target' names a test target a manifest declares, and this run's tests are those of "
                  "the source files on the command line. Narrow them with '--filter' instead.");
            return false;
        }

        Program test_program;
        test_program.entry_module = entry == nullptr ? ECO_MAIN_MODULE_NAME : entry->name;

        // the row is what gives `usize` its width, so `prove --target-os wasi` reads laws at 32 bits
        test_program.codegen = out.codegen;

        // **which scopes a test run opens is not which targets it selected.** `out.test_targets` is a
        // *selection* and stays empty on a bare `echoc test` on purpose, one line above; the sources a
        // test target declares are a different question and every test target of every module this
        // invocation pointed at answers it: its roots, under `test` and `prove` alike, and whether laws
        // are proven there changes nothing about which tests run
        const std::set<std::string> roots = invocation_root_modules(out);

        for (const Parser::ModuleManifest &manifest : out.manifests) {
            if (!roots.contains(manifest.name)) {
                continue;
            }

            for (const Parser::ModuleTarget &target : manifest.targets) {
                if (target.kind == Parser::TargetKind::t_test) {
                    test_program.active_targets[manifest.name].insert(target.name);
                }
            }
        }

        out.programs.push_back(std::move(test_program));

        if (driver.checks_laws && !answered_by_the_front_end(driver)) {
            add_law_programs(out, roots);
        }

        return true;
    }

    // loose sources are the program, so a manifest reached with `-m` is a library to them however many
    // programs it declares for its own sake.
    //
    // **the *executable* targets and not every target**, or a manifest declaring only `#[target: test]`
    // would fall through to the loop below and build no program at all, silently
    if (entry == nullptr || !Compiler::module_declares_a_program(*entry)) {
        // an installed program is found by its name, and nothing here has one
        // dropping a binary called `main` onto somebody's PATH is worse than a refusal
        // so this is one before `--target` is even looked at
        if (driver.subcommand == Compiler::Subcommand::t_install) {
            diagnostics.render_untyped("Nothing To Install", entry == nullptr
                ? "'install' installs a program a manifest names, and this one is the source files on the "
                  "command line. Give the project a 'module.eco' with "
                  "'#[target: exe { name: ..., entry: ... }]'."
                : fmt::format(
                    "'{}' declares no programs, so there is no name to install one under. Add "
                    "'#[target: exe {{ name: ..., entry: ... }}]' to its manifest.",
                    entry->name
                ));
            return false;
        }

        if (!driver.targets.empty()) {
            diagnostics.render_untyped("No Such Target", entry == nullptr
                ? "'--target' names a program a manifest declares, and this build's program is the source "
                  "files on the command line."
                : fmt::format(
                    "'{}' declares no programs, so it produces the one its module is. Add "
                    "'#[target: exe {{ name: ..., entry: ... }}]' to its manifest to give it more.",
                    entry->name
                ));
            return false;
        }

        if (driver.subcommand == Compiler::Subcommand::t_build && driver.output.empty()) {
            // **the refusal `-o` cannot make from argv alone.** this is the function that knows
            // whether a manifest named its own binaries
            diagnostics.render_untyped("No Output File", fmt::format(
                "'build' needs '-o, --output <file>' - nothing here names the binary. {}",
                entry == nullptr
                    ? "A program built from loose source files has no other name to take."
                    : fmt::format("'{}' declares no programs, so its manifest does not name one either.", entry->name)
            ));
            return false;
        }

        out.programs.push_back(Program {
            /*name=*/{},
            entry == nullptr ? ECO_MAIN_MODULE_NAME : entry->name,
            /*entry_file=*/{},
            out.codegen.output_path(driver.output),
            /*active_targets=*/{},
            out.codegen
        });

        return true;
    }

    std::vector<Parser::ModuleTarget> selected;

    if (!select_targets(driver, diagnostics, *entry, selected)) {
        return false;
    }

    // **one invocation runs one program**, so `run` is where several is a refusal rather than a loop.
    // Named rather than guessed at: picking the first would run something nobody asked for
    if (driver.subcommand == Compiler::Subcommand::t_run && selected.size() > 1) {
        diagnostics.render_untyped("Which Program", fmt::format(
            "'{}' declares {} programs and 'run' runs one. Name it with '--target': {}.",
            entry->name, selected.size(), target_name_list(selected)
        ));
        return false;
    }

    // `-o` is one path, so it can only mean something when one binary is being written
    if (!driver.output.empty() && selected.size() > 1) {
        diagnostics.render_untyped("Too Many Targets For One Output", fmt::format(
            "'-o' names one file and {} targets are being built. Name the one you meant with "
            "'--target', or drop '-o' and let each go to its own binary under '{}'.",
            selected.size(), out.layout.module_dir(*entry).string()
        ));
        return false;
    }

    for (const Parser::ModuleTarget &target : selected) {
        const Compiler::CodegenTarget row = out.codegen.for_program(
            target.kind == Parser::TargetKind::t_framework ? Compiler::ExecModel::t_framework
            : target.kind == Parser::TargetKind::t_library ? Compiler::ExecModel::t_library
            : Compiler::ExecModel::t_command
        );

        if (row.is_framework()
            && !Compiler::refuse_unshared_image(driver, diagnostics, row, fmt::format("'{}' is a framework", target.name))) {
            return false;
        }

        if (row.is_library()) {
            if (auto refusal = Compiler::library_refusal(out.target_facts)) {
                diagnostics.render_untyped("Lib Needs Host", *refusal);
                return false;
            }

            if (row.uses_musl()) {
                diagnostics.render_untyped(
                    "Musl Is A Command",
                    "a musl image is a static command, and a lib target is a loadable library"
                );
                return false;
            }
        }

        const std::filesystem::path named = driver.output.empty()
            ? out.layout.target_binary(
                *entry,
                row.is_framework() ? row.framework_file_name(target.name, target.abi)
                : row.is_library() ? row.library_file_name(target.name)
                : target.name
            )
            : driver.output;

        Program program {
            target.name,
            entry->name,
            target.entry,
            row.output_path(named),
            /*active_targets=*/{},
            row
        };

        // **only the target being built, and only in the module that declared it.** Two targets of one
        // module are two programs here, so each opens its own scope and neither sees the other's - which
        // is what makes their module keys differ and stops the second linking the first's object
        program.active_targets[entry->name].insert(target.name);

        out.programs.push_back(std::move(program));
    }

    return true;
}
// a scoped `#[requires:]` nobody vendored, refused now that a program opened its scope
static bool refuse_unvendored_scopes(
    const AST::DiagnosticRenderer &diagnostics,
    const Invocation &invocation,
    const Program &program
)
{
    // the usual answer, and one that needs no scratch to give
    const bool any_unresolved = std::any_of(
        invocation.manifests.begin(), invocation.manifests.end(), [](const Parser::ModuleManifest &manifest) {
            return std::any_of(manifest.targets.begin(), manifest.targets.end(), [](const Parser::ModuleTarget &target) {
                return !target.unresolved.empty();
            });
        }
    );

    if (!any_unresolved) {
        return true;
    }

    Parser::ManifestScratch scratch(invocation.target_facts);
    bool clean = true;

    for (const Parser::ModuleManifest &manifest : invocation.manifests) {
        if (!Parser::refuse_unresolved_scope_requirements(manifest, program.active_targets, scratch)) {
            clean = false;
        }
    }

    if (!clean) {
        scratch.bundle.collector.print_issues(diagnostics);
    }

    return clean;
}

// everything settled before the first program is compiled: the platform, the module graph, where artifacts
// go, and which programs there are to build
static bool resolve_invocation(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    Invocation &out
)
{
    if (!resolve_target_facts(driver, diagnostics, out.target_facts)) {
        return false;
    }

    // `build` emits objects, so it always fills a row. emit-only OSes (wasi) fill a row
    // on every analysis path so `usize` and `#[wasm:]` match `build`. `run` / `test`
    // keep the host row, which is what keeps `--target-os ios` a facts-only look
    // `install` is a `build`, and the same row is what lets it reuse that build's objects
    if (driver.subcommand == Compiler::Subcommand::t_build
        || driver.subcommand == Compiler::Subcommand::t_install
        || Compiler::TargetFacts::is_emit_only_operating_system(out.target_facts.operating_system)) {
        std::string error;

        if (!Compiler::resolve_codegen_target(
            out.target_facts,
            driver.ios_device,
            out.codegen,
            error,
            driver.target_libc,
            driver.sysroot
        )) {
            diagnostics.render_untyped("Invalid Target", error);
            return false;
        }
    }

    // **the subtarget, checked here and used much later.** it changes nothing the parse can see, so it
    // has no reason to be before it - except that a mistyped `--target-cpu` is a command line mistake,
    // and every other one of those is reported by the driver rather than by whatever stage first trips
    // over it. The answer itself is not carried: Compiler::resolve_subtarget is pure, so the backend
    // and the cache key each ask it and cannot disagree
    {
        Compiler::Subtarget subtarget;
        std::string error;

        if (!Compiler::resolve_subtarget(
            out.codegen.effective_triple(),
            driver.options.target_cpu,
            driver.options.target_features,
            subtarget,
            error
        )) {
            diagnostics.render_untyped("Invalid Target", error);
            return false;
        }
    }

    {
        Compiler::ScopedPhase phase("resolve manifests");

        // edges first: a hook may write the files `#[sources:]` has to match, so the glob waits
        if (!resolve_manifests(
            driver.modules,
            !driver.no_stdlib,
            driver.sources.empty(),
            diagnostics,
            out.target_facts,
            driver.package_dir,
            out.manifests,
            out.roots,
            Parser::ManifestRead::t_dependencies
        )) {
            return false;
        }
    }

    if (!Compiler::run_before_build_hooks(
        driver,
        diagnostics,
        out.target_facts,
        out.manifests,
        out.roots
    )) {
        return false;
    }

    {
        Compiler::ScopedPhase phase("expand sources");

        Parser::ManifestScratch scratch(out.target_facts);
        bool ok = true;

        for (Parser::ModuleManifest &manifest : out.manifests) {
            if (!Parser::complete_manifest_sources(manifest, scratch)) {
                ok = false;
            }
        }

        if (!ok) {
            scratch.bundle.collector.print_issues(diagnostics);
            return false;
        }
    }

    std::vector<std::string> missing_files;
    out.sources = get_file_list_from_args(driver.sources, missing_files);

    // a named file that is not there fails the build, even when others compiled. it is an input the
    // user asked for, so carrying on would produce a binary missing whatever was in it. through the
    // renderer so `--diagnostics=json` is a diagnostic, the same shape a missing manifest already has
    if (!missing_files.empty()) {
        for (const std::string &path_string : missing_files) {
            diagnostics.render_untyped(
                "No Such File",
                fmt::format("Cannot open '{}': no such file.", path_string)
            );
        }

        return false;
    }

    // after the graph and the sources, both of which it reads, and before anything parses
    out.test_modules = resolve_test_modules(driver, out);
    out.checked_modules = resolve_checked_modules(driver, out);

    if (!resolve_programs(driver, diagnostics, out)) {
        return false;
    }

    for (const Program &program : out.programs) {
        if (!refuse_unvendored_scopes(diagnostics, out, program)) {
            return false;
        }
    }

    if (driver.options.profiling()) {
        if (const auto issue = Compiler::profile_refuse_host()) {
            diagnostics.render_untyped(issue->title, issue->message);
            return false;
        }

        for (const Program &program : out.programs) {
            if (const auto issue = Compiler::profile_refuse_target(program.codegen, out.target_facts)) {
                diagnostics.render_untyped(issue->title, issue->message);
                return false;
            }
        }
    }

    if (driver.options.track_allocations || driver.options.report_allocations) {
        for (const Program &program : out.programs) {
            // a framework counts into the counter of the program loading it, which is the one that reports
            if (program.codegen.is_library() && !program.codegen.is_framework()) {
                diagnostics.render_untyped(
                    "Nothing To Track",
                    "'--track-allocations' reports from main's epilogue, and a lib has none"
                );
                return false;
            }
        }
    }

    if (driver.options.using_alloc_cache()) {
        for (const Program &program : out.programs) {
            if (program.codegen.is_wasm()) {
                diagnostics.render_untyped(
                    "Allocation Cache Unavailable",
                    "'--alloc-cache' needs a host clang the wasi row does not always have"
                );
                return false;
            }
        }
    }

    // last, because it builds every image a program links: a refusal above costs nothing to reach
    std::vector<Compiler::ImageLinkingProgram> linking;

    for (Program &program : out.programs) {
        linking.push_back({ program.entry_module, program.output, program.active_targets, program.codegen });
    }

    return Compiler::link_framework_images(
        driver,
        diagnostics,
        { out.target_facts, out.codegen, out.manifests, out.roots },
        linking
    );
}

// the options one program is compiled with: the driver's, with the program's row and the invocation's facts
// seated. **one spelling**, because the front end and the program stamp both need them before anything is
// parsed, and a stamp keyed on options the build did not use is a stamp describing a different build. the
// row is the Program's: resolve_programs already set exec_model on it
static Compiler::CompilerOptions program_options(
    const Compiler::DriverOptions &driver,
    const Invocation &invocation,
    const Program &program
)
{
    Compiler::CompilerOptions options = driver.options;
    options.codegen = program.codegen;
    options.facts = invocation.target_facts;
    return options;
}

static Compiler::ProgramStampRequest program_stamp_request(
    const Compiler::DriverOptions &driver,
    const Invocation &invocation,
    const Program &program
)
{
    return Compiler::ProgramStampRequest{
        invocation.manifests,
        invocation.roots,
        program.entry_module,
        program.active_targets,
        program_options(driver, invocation, program),
        invocation.test_modules,
        driver.optimize_is_whole_program(),
        program.name,
        program.entry_file,
        program.output,
        invocation.layout,
        driver.link,
        invocation.target_facts,
        !invocation.sources.empty(),
        driver.prints_anything() || driver.emit_stdlib_header
    };
}

// the front end for **one program**: parse the whole bundle, then run the semantic passes over it.
//
// what it is handed rather than deriving is exactly what a second program would derive identically - the
// platform, the module graph, the layout - and what it settles is what differs between two of them, which
// today is nothing but the entry file. That it *could* therefore run once for every target is true and is
// not this: `compile_bundle` builds the LLVMContext its units live in, so proving it re-entrant over one
// AST::Bundle is a separate piece of work with its own way of going quietly wrong
static bool run_front_end(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Invocation &invocation,
    const Program &program,
    AST::Bundle &bundle,
    FrontEnd &out,
    bool links_objects
)
{
    out.invocation = &invocation;
    out.program = &program;
    out.compiled = Compiler::program_manifests(
        invocation.manifests,
        program.active_targets,
        invocation.roots
    );

    // **settled before anything is parsed.** AST::TypeChecker reads it - it refuses
    // `mem::live_allocations()` when nothing is counting - so it has to exist by the semantic
    // passes
    out.options = program_options(driver, invocation, program);

    out.pointer_size.emplace(out.options.codegen.pointer_size());
    out.layout_query.emplace(out.options);

    // **after the facts and not before**, which is why the parser is built here rather than handed in: it
    // takes them at construction, so there is no window in which one exists that has not been told what
    // platform it is reading for. Neither subcommand touches it once the front end is done
    Parser::ModuleParser parser(out.target_facts(), out.test_modules());

    {
        Compiler::ScopedPhase phase("parse");
        if (build_bundle(driver, diagnostics, invocation, program, out.compiled, bundle, parser) != 0) {
            return false;
        }
    }

    // a module that is not checking its laws never sees them, like its `test` blocks. outside `prove` and
    // `test --prove` the token filter already dropped them; this retires a dependency's under those two
    AST::retire_laws(bundle, out.checked_modules());

    // **the keys and the plan come before the semantic passes**, which is what lets a reused module's
    // object-private bodies go unwalked: an object the plan links is one nothing needs analysed again.
    // and after the parse, which the interface digests are read off: the program stamp's keys, taken
    // before it, are only ever as precise as the sources. `export_memory`, set below, is in no key
    std::optional<AST::ObjectPrivacy> privacy;

    if (needs_cache_keys(driver)) {
        privacy.emplace(bundle);

        if (!compute_cache_keys(
            driver,
            diagnostics,
            out.manifests(),
            out.options,
            out.target_facts(),
            out.test_modules(),
            program.active_targets,
            out.layout(),
            bundle,
            *privacy,
            out.cache_keys
        )) {
            return false;
        }
    }

    Compiler::settle_framework_row(out.entry_module(), out.manifests(), out.options.codegen);

    if (links_objects && !driver.whole_program) {
        out.plan = plan_module_artifacts(
            out.layout(),
            out.manifests(),
            out.cache_keys,
            out.entry_module(),
            out.options,
            bundle
        );

        if (driver.reuses_module_bodies()) {
            for (auto &module_ptr : bundle.modules) {
                module_ptr->object_reused = out.plan.cached.count(module_ptr->name) > 0;
            }

            AST::mark_dormant_bodies(bundle, *privacy);

            // before the passes, which print: a replayed warning reads as the live ones do
            for (auto &[name, replayed] : out.plan.replay) {
                std::move(replayed.begin(), replayed.end(), std::back_inserter(bundle.collector.replayed));
            }
        }
    }

    {
        Compiler::ScopedPhase phase("semantic passes");
        LawSession own;

        if (run_semantic_passes(
            driver,
            diagnostics,
            bundle,
            out.options,
            invocation,
            program,
            out.session != nullptr ? *out.session : own
        ) != 0) {
            return false;
        }
    }

    // the same privacy dormancy asked, so what a record holds and what a hit skips cannot disagree
    if (!out.plan.emit_to.empty()) {
        for (auto &module_ptr : bundle.modules) {
            if (out.plan.emit_to.count(module_ptr->name) > 0) {
                out.warning_records.emplace(
                    module_ptr->name,
                    Compiler::module_warnings_record(bundle, *module_ptr, *privacy)
                );
            }
        }
    }

    // the link flag, read off the checked bundle
    out.options.export_memory = AST::wasm_exports_memory(bundle);

    if (!Compiler::plan_framework_build_interface(
        driver,
        diagnostics,
        bundle,
        privacy,
        out.options.codegen,
        out.manifests(),
        out.entry_module(),
        out.program->active_targets,
        out.program->output,
        out.interface
    )) {
        return false;
    }

    return true;
}

// one library `run` has to open, and who to blame if it will not
struct NativeLibrary
{
    std::filesystem::path path;

    // the module that declared the requirement, empty for a `--link` - the sentence below reads
    // differently for each, and a linker's own message can say neither
    std::string declared_by;

    // how it was asked for, as written. `lib:glfw` rather than `libglfw.dylib`, because the manifest line
    // the reader has to go and edit says the former - and for a library no requirement named, the
    // attribute that produced it, for the same reason
    std::string asked_for;
};

// the driver's reading of Compiler::collect_program_link: the sentence goes through the renderer
static bool collect_link_requirements(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const std::vector<const Parser::ModuleManifest *> &manifests,
    const Parser::ActiveTargets &active_targets,
    const Compiler::TargetFacts &facts,
    std::vector<Compiler::LinkRequirement> &out
)
{
    std::string error;

    if (!Compiler::collect_program_link(manifests, active_targets, driver.link, facts, out, error)) {
        diagnostics.render_untyped("Invalid Link Requirement", error);
        return false;
    }

    return true;
}

// `__eco_static_once` names pthread_self / sched_yield. the compiler emitted those
// symbols, so it owes the requirement - a `--no-stdlib` static must still link.
// merge after codegen, which is when the helper is first asked for
static bool merge_emitted_runtime_link(
    const AST::DiagnosticRenderer &diagnostics,
    LLVMCompiler &compiler,
    std::vector<Compiler::LinkRequirement> &link
)
{
    if (!compiler.needs_pthread()) {
        return true;
    }

    Compiler::LinkRequirement pthread;
    pthread.scheme = Compiler::LinkScheme::t_library;
    pthread.value = "pthread";
    pthread.declared_by = "echoc";
    pthread.runtime = Compiler::LinkRuntime::t_process;

    std::string error;

    if (!Compiler::merge_link_requirements({ pthread }, link, error)) {
        diagnostics.render_untyped("Invalid Link Requirement", error);
        return false;
    }

    return true;
}

// what a failed link owes a person beyond whatever the linker already printed.
//
// a linker names a symbol or a library and has no idea which of a build's manifests asked for it, which in
// a program made of a handful of modules leaves the reader with nowhere to start. Each requirement carries
// its declarer for exactly this moment.
//
// **here rather than in the backend**, for the reason the JIT's sibling message is: the sentence needs the
// renderer, and a second ad-hoc printer beside it is a message `--diagnostics=json` cannot consume

// who to blame for a requirement - the reading of `declared_by` both reporters below need. Empty is a
// `--link`, credited to nobody, which is the same emptiness Compiler::link_requirement_spelling switches
// the spelling on
static std::string asker_of(const std::string &declared_by)
{
    return declared_by.empty()
        ? std::string("the command line")
        : fmt::format("module '{}'", declared_by);
}

static void report_link_failure(
    const AST::DiagnosticRenderer &diagnostics,
    const std::vector<Compiler::LinkRequirement> &link
)
{
    std::string blame = "the linker rejected this program.";

    for (const Compiler::LinkRequirement &requirement : link) {
        // the spelling a manifest holds, never the settled value - a note naming `glfw` sends the reader
        // looking for it in a file that says `lib:glfw`
        blame += fmt::format(
            "\n  '{}' was asked for by {}",
            Compiler::link_requirement_spelling(requirement), asker_of(requirement.declared_by)
        );
    }

    diagnostics.render_untyped("Linking Failed", blame);
}

// compiles every module's C sources, and says what the result is *for*.
//
// on a `build` each object joins the link as an `object:` requirement, which is the whole of the wiring: it
// then flows through Compiler::partition_link_requirements into the object group ahead of every library,
// and a failed link names the module that brought it. On a `run` there is no link at all, so the objects go
// into a loadable library instead and the JIT opens it - see Backend::prepare_execution
//
// exactly one of the two is filled, which is what `for_jit` selects - returned together rather than as two
// out-parameters, so neither caller has to name a variable it is going to throw away
struct CModuleBuilds
{
    std::vector<Compiler::LinkRequirement> objects;
    std::vector<NativeLibrary> libraries;
};

static bool build_c_modules(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const FrontEnd &front,
    bool for_jit,
    CModuleBuilds &out
)
{
    const bool explaining = driver.explains(Compiler::ExplainKind::t_cache);

    std::vector<std::string> explain;

    for (const Parser::ModuleManifest *entry : front.manifests()) {
        const Parser::ModuleManifest &manifest = *entry;
        const Parser::ModuleContribution contribution = front.contribution(manifest);

        if (contribution.cc.empty()) {
            continue;
        }

        // the framework image holds the module's C as it holds its Echo
        if (!for_jit && front.options.codegen.provided_by_image(manifest.name)) {
            continue;
        }

        Compiler::ProgressStep step(
            Compiler::ProgressReporter::instance(),
            Compiler::ProgressPhase::t_cc,
            manifest.name
        );

        const size_t sources = contribution.cc.sources.size();
        step.summary(fmt::format("{} source{}", sources, sources == 1 ? "" : "s"));

        // the module's directory is marked before its C store goes in it: made on the way past, it holds
        // something and carries no marker, and a directory somebody asked for is then refused as theirs.
        // one that cannot be marked builds into the scratch instead
        const bool vouched = front.layout().prepare_module_dir(manifest) == Compiler::BuildDirState::t_ready;
        const std::filesystem::path cache_dir = vouched ? front.layout().module_cc_dir(manifest) : std::filesystem::path();

        Compiler::CBuildResult result;
        std::string error;

        if (!Compiler::build_c_sources(
            contribution.cc,
            front.options,
            cache_dir,
            front.layout().scratch_cc_dir(manifest),
            front.invocation->c_headers,
            explain,
            result,
            error
        )) {
            diagnostics.render_untyped("C Build Failed", error);
            return false;
        }

        if (!for_jit) {
            for (const std::filesystem::path &object : result.objects) {
                Compiler::LinkRequirement requirement;
                requirement.scheme = Compiler::LinkScheme::t_object;
                requirement.value = object.string();
                requirement.declared_by = manifest.name;
                out.objects.push_back(requirement);
            }

            step.finish(true);
            continue;
        }

        // **the module's own link line, not the build's.** a shim calling into GLFW has to resolve those
        // symbols when the library is *loaded*, and the requirements another module declared have nothing
        // to do with it
        std::vector<std::filesystem::path> own_objects;
        std::vector<std::string> link_words;
        Compiler::partition_link_requirements(contribution.link, own_objects, link_words);

        std::filesystem::path library;

        if (!Compiler::build_c_shared_library(
            contribution.cc,
            result,
            link_words,
            cache_dir,
            front.layout().scratch_cc_dir(manifest),
            library,
            error
        )) {
            diagnostics.render_untyped("C Build Failed", error);
            return false;
        }

        // the attribute that produced it, spelled the way the manifest spells it: this library was never
        // asked for by name, so quoting a link spelling would send its reader looking for a line nothing
        // contains
        out.libraries.push_back(NativeLibrary{ library, manifest.name, "#[cc: sources]" });
        step.finish(true);
    }

    if (explaining && !explain.empty()) {
        std::cout << "[cc cache]" << std::endl;
        for (const std::string &line : explain) {
            std::cout << line << std::endl;
        }
    }

    return true;
}

// the human half of a library that would not open.
//
// **the whole of why this is in the driver rather than in Backend::prepare_execution.** The backend can
// LoadLibraryPermanently perfectly well - the registry it loads into is process-global, so where it happens
// does not matter - but it has neither the requirement's declaring module nor the renderer, and this
// message needs both
static void report_unloadable_library(
    const AST::DiagnosticRenderer &diagnostics,
    const NativeLibrary &library,
    const std::string &reason
)
{
    diagnostics.render_untyped("Cannot Run This Program", fmt::format(
        "{} asked to link '{}', and '{}' could not be loaded: {}\n\n"
        "'echoc run' resolves a program's external symbols inside this process, so a declared library "
        "has to be openable before the program starts. If it is installed somewhere the loader does not "
        "search, name the directory: 'echoc run --link search:<dir>'.",
        asker_of(library.declared_by), library.asked_for, library.path.string(), reason
    ));
}

// resolves every requirement to a file and opens it, before the JIT exists.
//
// **a failure is fatal, and that is the whole of what this function is for.** MCJIT resolves an external
// out of the running process and nothing else ever puts one there - so a declared library that will not
// open is a program whose symbols cannot resolve, and carrying on past a warning does not degrade to a
// useful error: it hangs inside the engine with the note scrolled off the top.
//
// **a requirement with no runtime spelling is reported too.** An `object:` cannot be opened at all, and
// dropping it silently leaves the same hang with nothing said about the declaration that was never applied
static bool load_native_libraries(
    const AST::DiagnosticRenderer &diagnostics,
    const std::vector<Compiler::LinkRequirement> &link,
    const std::vector<NativeLibrary> &already_built
)
{
    std::vector<NativeLibrary> libraries = already_built;
    bool refused = false;

    for (const Compiler::LinkRequirement &requirement : link) {
        std::string refusal;

        if (const auto resolved = Compiler::runtime_library_of(requirement, link, refusal)) {
            libraries.push_back(NativeLibrary{
                resolved.value(),
                requirement.declared_by,
                Compiler::link_requirement_spelling(requirement) });
            continue;
        }

        if (!refusal.empty()) {
            diagnostics.render_untyped("Cannot Run This Program", refusal);
            refused = true;
        }
    }

    for (const NativeLibrary &library : libraries) {
        std::string reason;

        // LoadLibraryPermanently puts the symbols into the process's own search list, which is the only
        // list MCJIT's resolver consults - so this has to happen before the engine finalizes, and being
        // ahead of prepare_execution entirely is the version of that ordering nobody can get wrong
        if (llvm::sys::DynamicLibrary::LoadLibraryPermanently(library.path.string().c_str(), &reason)) {
            report_unloadable_library(diagnostics, library, reason);
            refused = true;
        }
    }

    return !refused;
}

// what a JIT'd program should see as its own `argv[0]`
//
// the source file the invocation named, because that is the closest thing a program with no process of
// its own has to a path it was started from. `echoc` is emphatically the wrong answer: it is the
// process but not the program, and handing it over would have `env::exe()` name the compiler. A
// manifest-only invocation names no source file, and then the module root is the best there is - and
// the program's own name covers the last case, a manifest discovered rather than asked for
std::string program_name(const Compiler::DriverOptions &driver, const Program &program)
{
    const std::vector<std::string> &sources = driver.sources;
    if (!sources.empty()) {
        return sources.front();
    }

    // **a declared target is asked before the module root**, because it is the more specific answer and
    // the only one that tells two programs of one module apart
    if (!program.name.empty()) {
        return program.name;
    }

    const std::vector<std::string> &modules = driver.modules;
    if (!modules.empty()) {
        return modules.front();
    }

    return program.entry_module;
}

// the whole-program optimizer, run iff `-O` asked for it - the same answer for both subcommands.
//
// read off the flag rather than off the resolved options. making this unconditional on `build`
// would make `-O` a switch it accepted and silently ignored, and leave no way at all to see
// what codegen emitted for a release build, since `-p` only ever showed the optimizer's output
static void optimize_if_asked(const Compiler::DriverOptions &driver, LLVMCompiler &compiler)
{
    if (!driver.optimize_is_whole_program()) {
        return;
    }

    Compiler::ScopedPhase phase("optimize");
    Compiler::ProgressStep step(
        Compiler::ProgressReporter::instance(),
        Compiler::ProgressPhase::t_optimize
    );

    compiler.optimize();
    step.finish(true);
}

// cache plan, C objects, codegen, optional whole-program merge, emit, link, store.
// **one path**, so `build`, `run`, and a linked test runner cannot drift on `--print ir`,
// `-O`, or which objects they reuse.
//
// nullopt is success; anything else is the exit status the subcommand owes its caller
static std::optional<int> compile_and_link_program(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    FrontEnd &front,
    AST::Bundle &bundle,
    LLVMCompiler &compiler,
    const std::string &output,
    const std::filesystem::path *reuse_record = nullptr
)
{
    const bool whole_program = driver.whole_program;
    const std::string &entry_module = front.entry_module();

    // planned by run_front_end, before the passes - see FrontEnd::plan
    const ModulePlan &plan = front.plan;

    report_cache_plan(
        driver,
        front.manifests(),
        front.cache_keys,
        plan,
        entry_module,
        whole_program
    );

    // **a reused module gets a row and a rebuilt one does not.** Work that did not happen is the
    // surprising half; which input changed for the ones that did is `--explain-cache`'s question, and
    // answering it twice would put explain_miss's reasoning in two places
    for (const Parser::ModuleManifest *manifest_ptr : front.manifests()) {
        const Parser::ModuleManifest &manifest = *manifest_ptr;

        if (plan.cached.count(manifest.name) > 0) {
            Compiler::ProgressReporter::instance().row(
                Compiler::ProgressPhase::t_cached,
                manifest.name,
                "reused",
                Compiler::ProgressState::t_skipped
            );
        }
    }

    std::vector<Compiler::LinkRequirement> link;

    if (!collect_link_requirements(
        driver,
        diagnostics,
        front.manifests(),
        front.program->active_targets,
        front.target_facts(),
        link
    )) {
        return 1;
    }

    {
        Compiler::ScopedPhase phase("cc");
        CModuleBuilds c_builds;

        if (!build_c_modules(driver, diagnostics, front, /*for_jit=*/false, c_builds)) {
            return 1;
        }

        std::string runtime_error;
        if (!Compiler::profile_link_runtime(
            front.options,
            front.layout(),
            c_builds.objects,
            runtime_error
        )) {
            diagnostics.render_untyped("Profile Runtime Failed", runtime_error);
            return 1;
        }

        std::string link_error;

        if (!Compiler::merge_link_requirements(c_builds.objects, link, link_error)) {
            diagnostics.render_untyped("Invalid Link Requirement", link_error);
            return 1;
        }
    }

    try {
        Compiler::ScopedPhase phase("codegen");
        Compiler::ProgressStep step(
            Compiler::ProgressReporter::instance(),
            Compiler::ProgressPhase::t_codegen
        );

        compiler.compile_bundle(bundle, plan.cached);

        if (whole_program) {
            compiler.link_into_main();
        }

        if (front.options.coverage()) {
            std::string map_error;
            if (!Compiler::write_coverage_map(
                front.layout(),
                compiler.coverage_sites(),
                plan.cached,
                plan.objects,
                map_error
            )) {
                diagnostics.render_untyped("Coverage Map Failed", map_error);
                return 1;
            }
        }

        step.finish(true);
    } catch (Compiler::CompilerException &e) {
        return report_compiler_exception(diagnostics, e);
    }

    if (!merge_emitted_runtime_link(diagnostics, compiler, link)) {
        return 1;
    }

    optimize_if_asked(driver, compiler);

    if (driver.prints(Compiler::PrintKind::t_ir)) {
        compiler.printIR(false);
    }

    if (driver.prints(Compiler::PrintKind::t_ir_units)) {
        compiler.print_unit_ir();
    }

    if (front.layout().prepare_scratch_dir() != Compiler::BuildDirState::t_ready) {
        diagnostics.render_untyped("Cannot Build Here", fmt::format(
            "'{}' could not be created, and the objects on the way to '{}' have nowhere to go.",
            front.layout().scratch_dir().string(), output
        ));
        return 1;
    }

    {
        std::string runtime_error;
        if (!Compiler::alloc_link_runtime(
            front.options,
            front.layout().scratch_dir() / "alloc",
            front.layout().scratch_dir(),
            link,
            runtime_error
        )) {
            diagnostics.render_untyped("Allocation Cache Failed", runtime_error);
            return 1;
        }

        if (!Compiler::spawn_link_runtime(
            front.options,
            front.layout().scratch_dir() / "spawn",
            front.layout().scratch_dir(),
            link,
            runtime_error
        )) {
            diagnostics.render_untyped("Spawn Helper Failed", runtime_error);
            return 1;
        }

        if (!Compiler::coverage_link_runtime(
            front.options,
            front.layout(),
            link,
            runtime_error
        )) {
            diagnostics.render_untyped("Coverage Runtime Failed", runtime_error);
            return 1;
        }
    }

    // what store_module_records reads of the AST, taken before it goes
    std::map<std::string, std::vector<std::filesystem::path>> embedded_paths;
    for (const auto &module : bundle.modules) {
        embedded_paths[module->name] = module->embedded_paths;
    }

    // nothing from here on reads the AST: emission asks each unit's settled homes
    compiler.forget_ast();
    front.released_ast = std::make_unique<AstRelease>(
        bundle.modules.take_modules(),
        abandons_ast_at_exit(driver)
    );

    {
        Compiler::ScopedPhase phase("emit + link");
        Compiler::ProgressStep step(
            Compiler::ProgressReporter::instance(),
            Compiler::ProgressPhase::t_emit,
            std::filesystem::path(output).filename().string()
        );

        const bool linked = emit_and_link_modules(
            compiler,
            front.layout(),
            output,
            plan,
            link,
            front.cache_keys,
            reuse_record
        );
        step.finish(linked);

        if (!linked) {
            report_link_failure(diagnostics, link);
            return 1;
        }
    }

    if (!front.interface.empty()) {
        std::string error;

        if (!Compiler::write_framework_interface(front.interface, error)) {
            diagnostics.render_untyped("Interface Not Written", error);
            return 1;
        }
    }

    // only now, and only for what was actually emitted: a record written before the object exists would
    // describe a build that may still have failed
    if (!whole_program) {
        store_module_records(
            plan,
            front.warning_records,
            front.cache_keys,
            embedded_paths,
            front.layout(),
            front.manifests()
        );
    }

    return std::nullopt;
}

// **everything between a parsed bundle and a JIT that can be asked for an address.** `run` takes this
// path when it cannot exec a host binary (`--explain prune`, a foreign `--target-os`). `echoc test`
// links a runner instead.
//
// nullopt is success; anything else is the exit status the subcommand owes its caller
static std::optional<int> prepare_jit(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    FrontEnd &front,
    AST::Bundle &bundle,
    LLVMCompiler &compiler
)
{
    // the JIT is handed one module, so every unit is merged and there are no per-module objects to store or
    // load - the plan is reported as bypassed rather than not reported at all
    report_cache_plan(
        driver,
        front.manifests(),
        front.cache_keys,
        ModulePlan{},
        front.entry_module(),
        /*bypassed=*/true
    );

    // **before codegen**, because a C source that does not compile is a build that is going to fail either
    // way, and finding out after the whole Echo program has been lowered wastes the wait. It also puts the
    // `cc` phase where `-t` reads naturally: beside `parse`, not inside `jit`
    std::vector<Compiler::LinkRequirement> link;
    CModuleBuilds c_builds;

    if (!collect_link_requirements(
        driver,
        diagnostics,
        front.manifests(),
        front.program->active_targets,
        front.target_facts(),
        link
    )) {
        return 1;
    }

    {
        Compiler::ScopedPhase phase("cc");

        if (!build_c_modules(driver, diagnostics, front, /*for_jit=*/true, c_builds)) {
            return 1;
        }
    }

    compiler.set_entry(front.entry_module(), front.entry_file());

    try {
        Compiler::ScopedPhase phase("codegen");

        // **inside the try, deliberately.** Unwinding destroys it before the catch below runs, so the
        // failed row is committed ahead of the diagnostic that explains it - which is the order every
        // other step reaches by calling finish() and this one gets for nothing
        Compiler::ProgressStep step(
            Compiler::ProgressReporter::instance(),
            Compiler::ProgressPhase::t_codegen
        );

        compiler.compile_bundle(bundle);

        // the JIT can only be handed one module, so both of these paths always merge
        compiler.link_into_main();
        step.finish(true);
    } catch (Compiler::CompilerException &e) {
        return report_compiler_exception(diagnostics, e);
    }

    if (!merge_emitted_runtime_link(diagnostics, compiler, link)) {
        return 1;
    }

    if (!load_native_libraries(diagnostics, link, c_builds.libraries)) {
        return 1;
    }

    optimize_if_asked(driver, compiler);

    if (driver.prints(Compiler::PrintKind::t_ir)) {
        compiler.printIR(false);
    }

    return std::nullopt;
}

// skip tearing the AST down on the way out of `run`/`test`: that was ~8% of a warm run.
// a sanitizer still frees it. `build` owns one bundle per target and always destroys it
static void abandon_bundle_at_exit(std::unique_ptr<AST::Bundle> &bundle)
{
    if (!sanitizer_frees_at_exit()) {
        bundle.release();
    }
}

int main_run(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const char *const *environment
)
{
    // the one number the checklist's closing line reports, and the only clock in this function.
    // Deliberately not Compiler::PhaseTimings, which measures nothing unless `-t` asked it to
    const auto started = std::chrono::steady_clock::now();

    auto owned_bundle = std::make_unique<AST::Bundle>();
    AST::Bundle &bundle = *owned_bundle;

    Invocation invocation;
    if (!resolve_invocation(driver, diagnostics, invocation)) {
        return 1;
    }

    // resolve_programs already refused several, so this is the one it settled on
    const Program &program = invocation.programs.front();

    // settled before the front end, which plans the reused objects only for a run that links them
    const bool native_run = Compiler::runs_natively(driver, invocation.target_facts);

    FrontEnd front;
    if (!run_front_end(
        driver,
        diagnostics,
        invocation,
        program,
        bundle,
        front,
        native_run && !answered_by_the_front_end(driver)
    )) {
        return 1;
    }

    if (answered_by_the_front_end(driver)) {
        front.layout().discard_temporary_scratch();
        return 0;
    }

    const std::string &entry_module = front.entry_module();

    LLVMCompiler compiler(front.options);
    int status = 0;

    if (driver.options.profiling()) {
        if (const auto issue = Compiler::profile_refuse_native_run(native_run)) {
            diagnostics.render_untyped(issue->title, issue->message);
            return 1;
        }
    }

    if (native_run) {
        compiler.set_entry(entry_module, front.entry_file());

        const std::filesystem::path runner = Compiler::CodegenTarget{}.output_path(
            front.layout().scratch_dir() / "eco_run"
        );

        std::filesystem::path link_record = runner;
        link_record += ".link";

        if (const std::optional<int> failed = compile_and_link_program(
            driver,
            diagnostics,
            front,
            bundle,
            compiler,
            runner.string(),
            front.layout().scratch_is_temporary() ? nullptr : &link_record
        )) {
            return failed.value();
        }

        std::vector<std::string> argv = { program_name(driver, program) };
        argv.insert(argv.end(), driver.program_arguments.begin(), driver.program_arguments.end());

        Compiler::ProgressReporter::instance().close(
            fmt::format("compiled '{}'", entry_module),
            Compiler::progress_elapsed_ms(started)
        );

        std::vector<std::pair<std::string, std::string>> extra_env;
        std::filesystem::path profile_path;
        if (driver.options.profiling()) {
            Compiler::profile_prepare_run(
                front.layout(),
                std::filesystem::path(program_name(driver, program)).stem().string(),
                profile_path,
                extra_env
            );
        }

        status = Compiler::run_wait(runner.string(), argv, extra_env);
        (void)environment;

        if (driver.options.profiling()) {
            const Compiler::TerminalCapabilities answering = Compiler::TerminalCapabilities::resolve(
                driver.color,
                driver.format,
                Compiler::TerminalStream::t_stdout
            );
            if (const auto issue = Compiler::profile_report_run(
                profile_path,
                runner,
                std::cout,
                answering
            )) {
                diagnostics.render_untyped(issue->title, issue->message);
                if (status == 0) {
                    status = 1;
                }
            }
        }
    } else {
        if (const std::optional<int> failed = prepare_jit(
            driver,
            diagnostics,
            front,
            bundle,
            compiler
        )) {
            return failed.value();
        }

        // `argv[0]` is the program's own name, and under `run` the honest answer is the source file the
        // entry module was read from - not `echoc`, which is the process but not the program. So the tail
        // the driver split off a `--` is prepended with it rather than used as-is
        std::vector<std::string> argv = { program_name(driver, program) };
        argv.insert(argv.end(), driver.program_arguments.begin(), driver.program_arguments.end());

        // the JIT prunes the module to what the entry point reaches before it runs anything - see
        // Backend::prune_to_entry, which is where that has to live to be sound and is why `-p` above still
        // prints the whole of what codegen emitted
        // **the checklist ends here, and `jit` gets no row.** The compile is over the moment the program
        // starts: a row completing after the program's own output would put the compiler's summary inside
        // the program's conversation, which is the thing "stdout under run belongs to the program" exists to
        // prevent. The cost is that a slow finalizeObject shows nothing, and it is the right trade
        Compiler::ProgressReporter::instance().close(
            fmt::format("compiled '{}'", entry_module),
            Compiler::progress_elapsed_ms(started)
        );

        if (!compiler.prepare_execution()) {
            status = 1;
        } else {
            Compiler::ScopedPhase running("program");
            status = compiler.run_main(argv, environment);
        }
    }

    // after the program, because the prune happened inside the run - the same position `[timings]` takes,
    // and for the same reason
    if (driver.explains(Compiler::ExplainKind::t_prune)) {
        std::cout << compiler.prune_report();
    }

    std::cout << Compiler::PhaseTimings::instance().report();

    // after the program, because a C module's loadable library lives there and was open for the whole of it
    front.layout().discard_temporary_scratch();

    abandon_bundle_at_exit(owned_bundle);

    // the program's own status, so `echoc run` exits the way it did. a module-scope `die` on the
    // JIT path never comes back here (libc `exit` from inside the engine); a spawned runner
    // reports the child's code
    return status;
}

// **every test the bundle declared, in the order the modules were parsed.**
//
// only the modules whose tests were compiled have any, so this needs no filter of its own: the token filter
// already dropped every test block of every module the invocation did not point at, which is what makes
// `Module::tests` empty for the rest.
//
// the symbol is mangled here rather than carried on the record, because AST::mangle_function_name is the one
// thing that knows how - and a symbol stored at parse time would be stored before the mangler had run
static std::vector<Compiler::TestCase> collect_tests(const AST::Bundle &bundle)
{
    std::vector<Compiler::TestCase> tests;

    for (const auto &module_ptr : bundle.modules) {
        for (const AST::TestDeclaration &declared : module_ptr->tests) {
            if (declared.decl == nullptr) {
                continue;
            }

            const AST::File *file = declared.decl->declared_in.file;

            tests.push_back(Compiler::TestCase {
                module_ptr->name,
                file != nullptr ? file->get_path() : std::filesystem::path{},
                declared.group,
                declared.name,
                AST::mangle_function_name(declared.decl),
                declared.expects_death
            });
        }
    }

    return tests;
}

// what this invocation asked to run, from the command line and from any `#[target: test]` it selected.
//
// **both spellings build one selection**, which is what keeps a declared target a saved filter rather than a
// second engine: `--filter group:x` and `#[target: test { groups: ["x"] }]` become the same TestFilter, and a
// run naming both gets the union - the same way two `--filter` words do
static bool resolve_test_selection(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Invocation &invocation,
    Compiler::TestSelection &out
)
{
    for (const std::string &spelled : driver.filters) {
        Compiler::TestFilter filter;
        std::string error;

        if (!Compiler::parse_test_filter(spelled, filter, error)) {
            diagnostics.render_untyped("Invalid Test Filter", error);
            return false;
        }

        out.filters.push_back(filter);
    }

    for (const Parser::ModuleTarget &target : invocation.test_targets) {
        out.add_declared(target.groups, target.files);
    }

    return true;
}

// what a law is, as a status a tool reads. a proof that rests on an axiom says so
static const char *law_status(const Compiler::LawResult &law)
{
    switch (law.verdict) {
        case Compiler::LawVerdict::t_proven:
            return law.axioms.empty() ? "proven" : "proven-under-axioms";
        case Compiler::LawVerdict::t_assumed:
            return "assumed";
        case Compiler::LawVerdict::t_refuted:
            return "refuted";
        case Compiler::LawVerdict::t_waived:
            return "waived";
        case Compiler::LawVerdict::t_unapproved:
            return "unapproved";
        case Compiler::LawVerdict::t_rejected:
            return "rejected";
        case Compiler::LawVerdict::t_stale:
            return "stale";
        case Compiler::LawVerdict::t_no_kernel:
            return "unchecked";
        case Compiler::LawVerdict::t_unchecked:
        case Compiler::LawVerdict::t_unprovable:
            return "unprovable";
        case Compiler::LawVerdict::t_not_proven:
            break;
    }

    return "unproven";
}

// what a proven law about every type leaves out: the types in range that waived a law it assumed, and that no
// type is shown to keep them all. empty when there is nothing to say
static std::string law_exceptions(const Compiler::LawResult &law)
{
    std::vector<std::string> said;

    if (!law.waived_in_range.empty()) {
        said.push_back(fmt::format("not of {}", fmt::join(law.waived_in_range, "; ")));
    }

    if (law.kept_by_no_type) {
        said.push_back("no type here is shown to keep what it assumes");
    }

    return fmt::format("{}", fmt::join(said, "; "));
}

static std::string law_record(const Compiler::LawResult &law)
{
    return fmt::format(
        "{{\"module\":{},\"file\":{},\"law\":{},\"status\":{},\"detail\":{},\"statement\":{},"
        "\"counterexample\":{},\"vacuity\":{},\"specification\":{},\"verification\":{},\"axioms\":{},"
        "\"verifies\":{},\"assumes\":{}}}",
        Parser::json_quoted(law.module), Parser::json_quoted(law.file), Parser::json_quoted(law.name),
        Parser::json_quoted(law_status(law)), Parser::json_quoted(law.detail.empty() ? law_exceptions(law) : law.detail), Parser::json_quoted(law.statement),
        Parser::json_quoted(law.counterexample), Parser::json_quoted(Compiler::law_vacuity_text(law.vacuity)),
        Parser::json_quoted(law.specification), Parser::json_quoted(law.verification),
        Parser::json_quoted_list(law.axioms), Parser::json_quoted_list(law.targets),
        Parser::json_quoted_list(law.assumes)
    );
}

// `module/file::law`, how a report names one
static std::string law_label(const Compiler::LawResult &law)
{
    return fmt::format("{}/{}::{}", law.module, law.file, law.name);
}

// each law and what became of it, then the counts. a run where one failed lists the others too, so what
// did prove is not hidden behind the one that did not
static void print_law_listing(const std::vector<Compiler::LawResult> &laws)
{
    size_t proven = 0;
    size_t assumed = 0;
    size_t waived = 0;

    for (const Compiler::LawResult &law : laws) {
        switch (law.verdict) {
            case Compiler::LawVerdict::t_proven:
                proven++;
                std::cout << "proven  " << law_label(law);

                if (const std::string exceptions = law_exceptions(law); !exceptions.empty()) {
                    std::cout << "  (" << exceptions << ")";
                }

                break;
            case Compiler::LawVerdict::t_assumed:
                assumed++;
                std::cout << "assumed  " << law_label(law);
                break;
            case Compiler::LawVerdict::t_waived:
                waived++;
                std::cout << "waived  " << law_label(law) << "  (" << law.detail << ")";
                break;
            default:
                std::cout << law_status(law) << "  " << law_label(law);
                break;
        }

        std::cout << "\n";
    }

    if (laws.empty()) {
        std::cout << "no laws to prove\n";
        return;
    }

    std::cout << proven << (proven == 1 ? " law proven" : " laws proven");

    if (assumed != 0) {
        std::cout << ", " << assumed << " assumed";
    }

    if (waived != 0) {
        std::cout << ", " << waived << " waived";
    }

    const size_t failed = laws.size() - proven - assumed - waived;

    if (failed != 0) {
        std::cout << ", " << failed << " not proven";
    }

    std::cout << "\n";
}

// what the proven laws rest on: the axioms, which laws hold only under them, and what was waived
static void print_law_audit(const std::vector<Compiler::LawResult> &laws, const AST::Bundle &bundle)
{
    std::cout << "\naxioms\n";

    for (const auto &module : bundle.modules) {
        for (const AST::TypeDeclNode *type : module->nodes.of_type<AST::TypeDeclNode>()) {
            if (type->law_model.has_value()) {
                std::cout << "  " << type->namespaced_type_name() << AST::type_parameter_names(type->type_parameters()) << " is read as "
                          << type->law_model->interface.get_type_desciption() << "\n";
            }
        }
    }

    for (const Compiler::LawResult &law : laws) {
        if (law.verdict == Compiler::LawVerdict::t_assumed) {
            std::cout << "  " << law_label(law) << "\n";
        }
    }

    std::cout << "proven under axioms\n";

    for (const Compiler::LawResult &law : laws) {
        if (law.verdict == Compiler::LawVerdict::t_proven && !law.axioms.empty()) {
            std::cout << "  " << law_label(law) << "  (" << fmt::format("{}", fmt::join(law.axioms, ", ")) << ")\n";
        }
    }

    // what a law about every type takes for granted, and whether a type here is shown to keep it
    std::cout << "proven of every type that keeps\n";

    for (const Compiler::LawResult &law : laws) {
        if (law.verdict == Compiler::LawVerdict::t_proven && !law.assumes.empty()) {
            std::cout << "  " << law_label(law) << "  (" << fmt::format("{}", fmt::join(law.assumes, ", ")) << ")"
                      << (law.kept_by_no_type ? "  no type here is shown to" : "") << "\n";
        }
    }

    std::cout << "vacuous\n";

    for (const Compiler::LawResult &law : laws) {
        if (law.vacuity == Compiler::LawVacuity::t_vacuous) {
            std::cout << "  " << law_label(law) << "\n";
        }
    }

    // a law with premises that no value was found to satisfy may be vacuous or may not
    std::cout << "premises not shown satisfiable\n";

    for (const Compiler::LawResult &law : laws) {
        if (law.vacuity == Compiler::LawVacuity::t_unknown) {
            std::cout << "  " << law_label(law) << "\n";
        }
    }

    std::cout << "waived\n";

    for (const Compiler::LawResult &law : laws) {
        if (law.verdict == Compiler::LawVerdict::t_waived) {
            std::cout << "  " << law_label(law) << "  (" << law.detail << ")\n";
        }
    }

    std::cout << "specifications\n";

    for (const Compiler::LawResult &law : laws) {
        if (!law.specification.empty()) {
            std::cout << "  " << law.specification.substr(0, 16) << "  " << law_label(law);

            if (!law.targets.empty()) {
                std::cout << "  verifies " << fmt::format("{}", fmt::join(law.targets, ", "));
            }

            std::cout << "\n";
        }
    }
}

// the laws of a run's programs after the first, then the locks. false when any of it failed
static bool check_other_programs(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Invocation &invocation,
    LawSession &session
)
{
    bool checked = true;

    // the first program did not get as far as its laws
    session.complete = session.complete && session.programs == 1;

    for (size_t i = 1; i < invocation.programs.size(); i++) {
        AST::Bundle bundle;
        FrontEnd front;
        front.session = &session;

        if (!run_front_end(driver, diagnostics, invocation, invocation.programs[i], bundle, front, /*links_objects=*/false)) {
            session.complete = session.complete && session.programs == i + 1;
            checked = false;
        }
    }

    Compiler::trim_law_store(Compiler::law_store_directory());

    // a lock answers for every program of the run, so only a run that read them all has a word on it
    if (!session.complete) {
        return checked;
    }

    if (!session.certificates.empty()) {
        Compiler::prune_certificates(certificate_cache_of(invocation), session.certificates);
    }

    for (const std::string &problem : Compiler::settle_law_locks(session.ledger, driver.approve_specifications)) {
        diagnostics.render_untyped("Law Lock", problem);
        checked = false;
    }

    return checked;
}

// the front end and nothing after it: the laws were checked with the semantic passes, and a failure is
// a diagnostic like any other. what is left is to say what was proven
int main_prove(const Compiler::DriverOptions &driver, const AST::DiagnosticRenderer &diagnostics)
{
    auto owned_bundle = std::make_unique<AST::Bundle>();
    AST::Bundle &bundle = *owned_bundle;

    Invocation invocation;
    if (!resolve_invocation(driver, diagnostics, invocation)) {
        return 1;
    }

    const Program &program = invocation.programs.front();

    LawSession session;
    FrontEnd front;
    front.session = &session;
    bool checked = run_front_end(
        driver,
        diagnostics,
        invocation,
        program,
        bundle,
        front,
        /*links_objects=*/false
    );

    // first, so a dump alone does not read as a run whose laws were settled
    if (!answered_by_the_front_end(driver)) {
        checked = check_other_programs(driver, diagnostics, invocation, session) && checked;
    }

    invocation.layout.discard_temporary_scratch();

    if (checked && answered_by_the_front_end(driver)) {
        return 0;
    }

    // one record per law for a tool, a failed one included: what it states, what became of it and what
    // checking it read, by hash
    if (driver.format == Compiler::DiagnosticFormat::t_json && (checked || !session.laws.empty())) {
        for (const Compiler::LawResult &law : session.laws) {
            std::cout << law_record(law) << "\n";
        }

        abandon_bundle_at_exit(owned_bundle);
        return checked ? 0 : 1;
    }

    // a run that failed before any law was checked has nothing to list
    if (!checked) {
        if (!session.laws.empty()) {
            print_law_listing(session.laws);

            if (driver.audit) {
                print_law_audit(session.laws, bundle);
            }
        }

        return 1;
    }

    print_law_listing(session.laws);

    if (driver.audit) {
        print_law_audit(session.laws, bundle);
    }

    abandon_bundle_at_exit(owned_bundle);

    return 0;
}

// **compiles the module and runs its tests, each in a process of its own.**
//
// links a runner through compile_and_link_program - the same function `build` uses, including the
// per-module object cache - and spawns it once per test. Isolation is one process per test; the
// runner's `main` dispatches on ECO_INTERNAL_RUN_TEST. a runtime that cannot survive
// fork-without-exec initialises in the child
int main_test(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Compiler::TerminalCapabilities &capabilities,
    const char *const *environment
)
{
    const auto started = std::chrono::steady_clock::now();

    auto owned_bundle = std::make_unique<AST::Bundle>();
    AST::Bundle &bundle = *owned_bundle;

    Invocation invocation;
    if (!resolve_invocation(driver, diagnostics, invocation)) {
        return 1;
    }

    // resolve_programs pushes exactly one for a test run: a test run is one compile whatever it was
    // pointed at, the targets it selected being a selection rather than a program each
    const Program &program = invocation.programs.front();

    LawSession session;
    FrontEnd front;
    front.session = &session;
    if (!run_front_end(
        driver,
        diagnostics,
        invocation,
        program,
        bundle,
        front,
        !answered_by_the_front_end(driver)
    )) {
        return 1;
    }

    if (answered_by_the_front_end(driver)) {
        front.layout().discard_temporary_scratch();
        return 0;
    }

    if (driver.checks_laws && !check_other_programs(driver, diagnostics, invocation, session)) {
        return 1;
    }

    Compiler::TestSelection selection;
    if (!resolve_test_selection(driver, diagnostics, invocation, selection)) {
        return 1;
    }

    const std::vector<Compiler::TestCase> declared = collect_tests(bundle);
    const std::vector<Compiler::TestCase> selected = Compiler::select_tests(declared, selection);

    // **a filter that matched nothing is a refusal, and a module with no tests is not.** The two are
    // different news: one is a mistake in what was typed, where naming what there was to choose from is the
    // whole of the help - and the other is a project that has not written a test yet, which is a fact rather
    // than an error. A suite reporting success having run nothing is the failure mode this exists to prevent
    if (selected.empty()) {
        if (declared.empty()) {
            Compiler::ProgressReporter::instance().close(
                invocation.several_test_roots
                    ? std::string("none of these modules declares a test")
                    : fmt::format("'{}' declares no tests", front.entry_module()),
                Compiler::progress_elapsed_ms(started)
            );

            std::cout << Compiler::PhaseTimings::instance().report();
            front.layout().discard_temporary_scratch();
            abandon_bundle_at_exit(owned_bundle);

            return 0;
        }

        diagnostics.render_untyped("No Tests Selected", fmt::format(
            "nothing this run compiled matches those filters. It declares {} test{}: {}.",
            declared.size(), declared.size() == 1 ? "" : "s", test_name_list(declared)
        ));
        return 1;
    }

    LLVMCompiler compiler(front.options);

    std::vector<Compiler::LLVM::CodegenContext::RunnerTest> runner_tests;
    for (const Compiler::TestCase &test : selected) {
        runner_tests.push_back({ test.symbol, test.module });
    }

    compiler.set_runner_tests(std::move(runner_tests));

    (void)environment;

    // a linked runner through the same emit+link `build` uses, whose `main` dispatches on
    // ECO_INTERNAL_RUN_TEST. spawning it is a fresh process image, so a framework that
    // cannot survive fork-without-exec initialises in the child
    const std::string &entry_module = front.entry_module();

    compiler.set_entry(entry_module, front.entry_file());
    compiler.set_test_mode(true);
    compiler.set_native_test_runner(true);

    const std::filesystem::path runner =
        Compiler::CodegenTarget{}.output_path(front.layout().scratch_dir() / "eco_tests");

    if (const std::optional<int> failed = compile_and_link_program(
        driver,
        diagnostics,
        front,
        bundle,
        compiler,
        runner.string()
    )) {
        return failed.value();
    }

    std::ofstream report_file;
    std::optional<Compiler::TestReportWriter> json_report;
    if (!driver.report.empty()) {
        report_file.open(driver.report);
        if (!report_file) {
            diagnostics.render_untyped("Cannot Write Report", fmt::format(
                "could not open '{}'",
                driver.report.string()
            ));
            return 1;
        }
        json_report.emplace(report_file);
    }

    // **the facts main() settled, never a second resolve.** Two places deciding independently whether to
    // emit an escape sequence is how a redirected stream ends up with half of them in it - and these are
    // the same facts the diagnostics and the checklist were built from
    Compiler::TestReporter reporter(
        std::cout,
        Compiler::ProgressReporter::instance(),
        capabilities,
        driver.verbose ? Compiler::TestDetail::t_listing : Compiler::TestDetail::t_counter
    );

    reporter.begin(selected.size());
    if (json_report.has_value()) {
        json_report->begin(selected.size());
    }

    for (const Compiler::TestCase &test : selected) {
        std::vector<std::pair<std::string, std::string>> extra_env;
        if (driver.options.coverage()) {
            Compiler::coverage_prepare_test(front.layout(), test, extra_env);
        }

        const Compiler::TestResult result = Compiler::run_test_isolated(
            test,
            { runner.string() },
            driver.timeout_ms,
            extra_env
        );
        reporter.result(result);
        if (json_report.has_value()) {
            json_report->result(result);
        }
    }

    const bool passed = reporter.finish();
    if (json_report.has_value()) {
        json_report->finish();
    }

    if (driver.options.coverage()) {
        Compiler::coverage_report_run(front.layout(), std::cout);
    }

    std::cout << Compiler::PhaseTimings::instance().report();

    front.layout().discard_temporary_scratch();
    abandon_bundle_at_exit(owned_bundle);

    return passed ? 0 : 1;
}

// compiles and links **one** program: its own bundle, its own entry point, its own binary.
//
// a fresh AST::Bundle and a fresh LLVMCompiler per program, so nothing about building two of them is a
// question about re-entrancy - the whole-program merge, the one `@main` symbol and the single LLVMContext
// each stay exactly as true of one program as they ever were. What that costs is the shared code being
// parsed and lowered once per target; what it buys is that none of the invariants below had to move
static int build_one_program(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Invocation &invocation,
    const Program &program
)
{
    AST::Bundle bundle;

    FrontEnd front;
    if (!run_front_end(
        driver,
        diagnostics,
        invocation,
        program,
        bundle,
        front,
        !answered_by_the_front_end(driver)
    )) {
        return 1;
    }

    if (answered_by_the_front_end(driver)) {
        front.layout().discard_temporary_scratch();
        return 0;
    }

    const Compiler::CompilerOptions options = front.options;
    const std::string &entry_module = front.entry_module();

    const std::string output = program.output.string();

    LLVMCompiler compiler(options);
    compiler.set_entry(entry_module, front.entry_file());

    if (const std::optional<int> failed = compile_and_link_program(
        driver,
        diagnostics,
        front,
        bundle,
        compiler,
        output
    )) {
        return failed.value();
    }

    // **after the link succeeded, and only then.** A failed build is one somebody is about to look at, and
    // the objects it got as far as producing are part of what there is to look at
    front.layout().discard_temporary_scratch();

    return 0;
}

// every program the invocation resolved, built in order, false on the first that fails
//
// what `build` is, and the first half of what `install` is
// one loop, so the second cannot grow a different idea of what building several targets means
static bool build_programs(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Invocation &invocation
)
{
    const bool several = invocation.programs.size() > 1;

    for (const Program &program : invocation.programs) {
        // **only when there is more than one**, which no invocation that predates targets can be: the
        // e2e corpus byte-compares merged stdout and stderr for six hundred cases, so a line printed
        // unconditionally here would rewrite essentially all of them. It is what makes the `-p` dumps
        // below attributable when a build produces several programs
        if (several) {
            Compiler::ProgressReporter::instance().suspend();
            std::cout << "[target " << program.name << "]" << std::endl;
        }

        std::optional<Compiler::ProgramStampPlan> stamp;
        std::string stamp_error;

        if (!Compiler::plan_program_stamp(
            program_stamp_request(driver, invocation, program),
            stamp,
            stamp_error
        )) {
            diagnostics.render_untyped("Invalid Link Requirement", stamp_error);
            return false;
        }

        // nothing it is built from moved, so nothing is built. what a hook and `epm run` lean on
        if (stamp.has_value()
            && Compiler::program_stamp_is_current(stamp.value(), invocation.layout, invocation.c_headers)
            && Compiler::framework_interface_is_there(program.codegen, program.output, program.name)) {
            const std::string &shown = program.name.empty() ? program.entry_module : program.name;

            Compiler::ProgressReporter::instance().row(
                Compiler::ProgressPhase::t_cached,
                shown,
                "up to date",
                Compiler::ProgressState::t_skipped
            );

            if (driver.explains(Compiler::ExplainKind::t_cache)) {
                std::cout << "[cache]" << std::endl
                          << "  " << shown << "  up to date  (nothing it is built from changed)" << std::endl;
            }

            continue;
        }

        if (build_one_program(
            driver,
            diagnostics,
            invocation,
            program
        ) != 0) {
            // **the first failure stops the build.** run_semantic_passes renders one summary per program
            // and `--diagnostics json` promises diagnostics then *one* of them - and an error in code the
            // targets share would otherwise be reported once per target, which is the same mistake said
            // several times rather than more help
            return false;
        }

        if (stamp.has_value()) {
            Compiler::write_built_program_stamp(stamp.value(), invocation.layout, invocation.c_headers);
        }
    }

    return true;
}

int main_build(const Compiler::DriverOptions &driver, const AST::DiagnosticRenderer &diagnostics)
{
    // see main_run: the checklist's own clock, and the only one on this path when `-t` is off
    const auto started = std::chrono::steady_clock::now();

    Invocation invocation;
    if (!resolve_invocation(driver, diagnostics, invocation)) {
        return 1;
    }

    if (!build_programs(driver, diagnostics, invocation)) {
        return 1;
    }

    const bool several = invocation.programs.size() > 1;

    Compiler::ProgressReporter::instance().close(
        several
            ? fmt::format("built {} targets", invocation.programs.size())
            : fmt::format("built '{}'", std::filesystem::path(invocation.programs.front().output).filename().string()),
        Compiler::progress_elapsed_ms(started)
    );

    // once for the invocation rather than once per program: the tree is cumulative, so what it reports is
    // where the whole compile went - which is the question somebody timing a multi-target build has
    std::cout << Compiler::PhaseTimings::instance().report();

    return 0;
}

// `build`, then a copy of each binary into the install directory
//
// built where `build` would have put it, then copied
// the module cache and the build directory stay exactly what an `echoc build` leaves
// a link that fails halfway never touches the copy somebody is already running
int main_install(const Compiler::DriverOptions &driver, const AST::DiagnosticRenderer &diagnostics)
{
    const auto started = std::chrono::steady_clock::now();

    // where, before what: a directory that cannot be named is a refusal worth having
    // before the compile rather than after it
    std::filesystem::path directory;
    std::string reason;

    if (!Compiler::resolve_install_dir(driver.install_dir, directory, reason)) {
        diagnostics.render_untyped("No Install Directory", reason);
        return 1;
    }

    Invocation invocation;
    if (!resolve_invocation(driver, diagnostics, invocation)) {
        return 1;
    }

    const std::string refusal = Compiler::install_dir_refusal(directory, invocation.layout, invocation.manifests);

    if (!refusal.empty()) {
        diagnostics.render_untyped("Cannot Install Here", refusal);
        return 1;
    }

    if (!build_programs(driver, diagnostics, invocation)) {
        return 1;
    }

    std::vector<std::filesystem::path> installed;

    for (const Program &program : invocation.programs) {
        const std::filesystem::path file_name = program.output.filename();

        if (!Compiler::install_binary(program.output, directory, file_name, reason)) {
            Compiler::ProgressReporter::instance().suspend();
            diagnostics.render_untyped("Install Failed", reason);
            return 1;
        }

        installed.push_back(directory / file_name);
    }

    Compiler::ProgressReporter::instance().close(
        installed.size() > 1
            ? fmt::format("installed {} programs", installed.size())
            : fmt::format("installed '{}'", installed.front().filename().string()),
        Compiler::progress_elapsed_ms(started)
    );

    // always, and on stdout
    // the checklist is a terminal's, and somebody who just changed what a name on their PATH
    // runs is owed the path it now runs, whether they are looking at a terminal or not
    for (size_t i = 0; i < installed.size(); i++) {
        std::cout << "installed " << invocation.programs[i].name << " -> " << installed[i].string()
                  << std::endl;
    }

    if (!Compiler::directory_is_on_path(directory)) {
        const char *these = installed.size() > 1 ? "these" : "this";
#if defined(_WIN32)
        const std::string hint = fmt::format(
            "'{}' is not on your PATH. Add it to run {} by name.",
            directory.string(), these
        );
#else
        const std::string hint = fmt::format(
            "'{}' is not on your PATH. Add it to run {} by name:\n  export PATH=\"{}:$PATH\"",
            directory.string(), these, directory.string()
        );
#endif
        diagnostics.render_untyped("Not On PATH", hint, AST::IssueSeverity::Warning);
    }

    std::cout << Compiler::PhaseTimings::instance().report();

    return 0;
}

// what an older echoc left beside a manifest, which nothing reads any more.
//
// **named rather than removed.** It carries no marker, so nothing proves it is ours, and recognising it by
// its *shape* instead - "everything in it matches <name>-<hex>.o or <name>.inputs" - would be a second
// spelling of the layout living inside the one function that deletes a directory. A sentence costs nothing
// and tells the person why the directory is on their disk
static void note_legacy_directory(const Parser::ModuleManifest &manifest, std::vector<std::string> &out)
{
    const std::filesystem::path legacy = manifest.directory / ".echo";

    std::error_code ec;
    if (!std::filesystem::is_directory(legacy, ec)) {
        return;
    }

    out.push_back(fmt::format(
        "  note: '{}' is from an older echoc and is no longer read - delete it by hand.",
        legacy.string()
    ));
}

// removes what a build produced, so the next one starts from nothing.
//
// **it parses no source and runs no pass.** Resolving the manifest graph is the whole of what it needs -
// which module directories exist is a function of the manifests and the flags, and reading a single .eco
// file to answer it would make `clean` fail on a program that does not compile
int main_clean(const Compiler::DriverOptions &driver, const AST::DiagnosticRenderer &diagnostics)
{
    Compiler::TargetFacts facts;

    if (!resolve_target_facts(driver, diagnostics, facts)) {
        return 1;
    }

    std::vector<Parser::ModuleManifest> manifests;
    std::vector<std::filesystem::path> roots;

    // the standard library is resolved whether or not it is being removed: `--with-stdlib` needs its directory
    // to name it, and leaving it out would make the line saying it was kept impossible to write
    // the edges, never the files: a `#[sources:]` pattern that matches nothing yet still cleans
    if (!resolve_manifests(
        driver.modules,
        /*with_stdlib=*/true,
        /*allow_project_discovery=*/true,
        diagnostics,
        facts,
        driver.package_dir,
        manifests,
        roots,
        Parser::ManifestRead::t_dependencies
    )) {
        return 1;
    }

    const Compiler::BuildLayout layout = Compiler::BuildLayout::resolve(
        driver.build_dir,
        nullptr,
        roots,
        {}
    );

    const bool including_stdlib = driver.with_stdlib;
    const bool dry_run = driver.dry_run;

    // **the standard library is always in the graph and is never what was asked for.** So "is there
    // anything to clean" is a question about the rest of it - an empty list here means the invocation
    // pointed at nothing, not that the graph came back empty
    const bool project_present = std::any_of(manifests.begin(), manifests.end(), [](const Parser::ModuleManifest &manifest) {
        return !Compiler::is_compiler_supplied_module(manifest);
    });

    if (!project_present && !including_stdlib) {
        std::cerr << "Nothing to clean: no 'module.eco' in the working directory, and no -m was given."
                  << std::endl;
        return 0;
    }

    // padded to the widest of each, the way `--explain-cache` lines up its columns - a list of directories
    // is read down rather than across, and the outcome is what somebody is scanning for
    size_t name_width = 0;
    size_t path_width = 0;

    for (const Parser::ModuleManifest &manifest : manifests) {
        name_width = std::max(name_width, manifest.name.size());
        path_width = std::max(path_width, layout.module_dir(manifest).string().size());
    }

    std::vector<std::string> notes;
    size_t removed = 0;
    bool refused = false;

    std::cout << "[clean]" << std::endl;

    for (const Parser::ModuleManifest &manifest : manifests) {
        const std::filesystem::path directory = layout.module_dir(manifest);

        const std::string shown = directory.string();

        std::cout << "  " << manifest.name << std::string(name_width - manifest.name.size(), ' ')
                  << "  " << shown << std::string(path_width - shown.size(), ' ') << "  ";

        note_legacy_directory(manifest, notes);

        // **the toolchain's store is not this project's to empty.** It is shared by every project on the
        // machine and is the most expensive thing in any build to produce again, so removing it is asked
        // for by name rather than included in a project's tidy-up
        if (Compiler::is_compiler_supplied_module(manifest) && !including_stdlib) {
            std::cout << "kept (pass --with-stdlib to remove it)" << std::endl;
            continue;
        }

        if (dry_run) {
            std::error_code ec;
            std::cout << (std::filesystem::exists(directory, ec) ? "would remove" : "nothing to remove")
                      << std::endl;
            continue;
        }

        std::string reason;

        switch (layout.remove_module_dir(manifest, reason)) {
        case Compiler::BuildDirRemoval::t_removed:
            std::cout << "removed" << std::endl;
            removed++;
            break;

        case Compiler::BuildDirRemoval::t_absent:
            std::cout << "nothing to remove" << std::endl;
            break;

        // **a refusal is not a skip.** The person asked for a build that starts from nothing and did not
        // get one, so saying so and exiting non-zero is the only honest ending
        case Compiler::BuildDirRemoval::t_refused:
            std::cout << "refused" << std::endl;
            notes.push_back("  " + reason);
            refused = true;
            break;
        }
    }

    for (const std::string &note : notes) {
        std::cout << note << std::endl;
    }

    if (!dry_run) {
        std::cout << fmt::format("removed {} build director{}.", removed, removed == 1 ? "y" : "ies")
                  << std::endl;
    }

    return refused ? 1 : 0;
}

// `--print tools`: programs this project's direct dependencies offer. ToolConsumer is the read
// a hook makes, so `epm run` and `#[hook:]` cannot disagree about a name
static int main_print_tools(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics
)
{
    Compiler::TargetFacts facts;

    if (!resolve_target_facts(driver, diagnostics, facts)) {
        return 1;
    }

    const std::vector<std::filesystem::path> roots =
        Compiler::resolve_user_roots(driver.modules, true, Compiler::discovery_directory());

    if (roots.size() != 1) {
        diagnostics.render_untyped(
            "No Manifest",
            roots.empty()
                ? "'--print tools' needs a '-m' or a module.eco in the working directory."
                : "'--print tools' answers for one module - name one '-m'."
        );
        return 1;
    }

    Compiler::ToolConsumer consumer(facts);
    Compiler::PublicToolSet tools;

    if (!consumer.read(roots.front(), driver.package_dir) || !consumer.resolve_tools(driver.build_dir, tools)) {
        consumer.print_issues(diagnostics);
        return 1;
    }

    std::cout << Compiler::public_tools_as_json(tools, consumer.root_scratch.package_dir);
    return 0;
}

// `--print manifest` is an answer: read the named manifests and stop, without resolving the
// graph. epm uses this to parse a module.eco whose packages are not on disk yet
static int main_print_manifest(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics
)
{
    Compiler::TargetFacts facts;

    if (!resolve_target_facts(driver, diagnostics, facts)) {
        return 1;
    }

    std::vector<std::filesystem::path> named;

    for (const std::string &module : driver.modules) {
        named.push_back(module);
    }

    if (named.empty()) {
        std::error_code ec;
        const std::filesystem::path here = std::filesystem::current_path(ec);

        if (!ec) {
            if (const std::optional<std::filesystem::path> discovered =
                    Compiler::discover_project_manifest(here)) {
                named.push_back(discovered.value());
            }
        }
    }

    if (named.empty()) {
        diagnostics.render_untyped(
            "No Manifest",
            "'--print manifest' needs a '-m' or a module.eco in the working directory."
        );
        return 1;
    }

    Parser::ManifestScratch scratch(facts);
    std::optional<std::filesystem::path> missing;
    const std::optional<std::string> json = Parser::written_manifests_json(named, scratch, missing);

    if (!json.has_value()) {
        if (missing.has_value()) {
            diagnostics.render_untyped(
                "No Such Manifest",
                fmt::format("{}: no such manifest - expected a manifest file or a directory holding "
                    "a 'module.eco'.",
                    missing->string())
            );
        }
        else {
            scratch.bundle.collector.print_issues(diagnostics);
        }

        return 1;
    }

    std::cout << json.value();
    return 0;
}

// `--workspace` becomes the `-m`s it stands for: the module named or discovered, then every member
// its manifest lists. **here and nowhere later**, so the graph, the hooks and the build layout are
// asked about several roots the one way they already know
static bool settle_workspace_roots(
    Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics
)
{
    Compiler::TargetFacts facts;

    if (!resolve_target_facts(driver, diagnostics, facts)) {
        return false;
    }

    const std::vector<std::filesystem::path> roots =
        Compiler::resolve_user_roots(driver.modules, true, Compiler::discovery_directory());

    if (roots.size() != 1) {
        diagnostics.render_untyped(
            "No Workspace",
            roots.empty()
                ? "'--workspace' needs a '-m' or a module.eco in the working directory."
                : "'--workspace' starts from the one module that declares it - name one '-m'."
        );
        return false;
    }

    Parser::ManifestScratch scratch(facts);
    Parser::ModuleManifest root;

    if (!Parser::read_module_manifest(roots.front(), scratch, root, Parser::ManifestRead::t_written)) {
        if (scratch.bundle.collector.issues.empty()) {
            diagnostics.render_untyped(
                "No Such Manifest",
                fmt::format("{}: no such manifest - expected a manifest file or a directory holding "
                    "a 'module.eco'.",
                    roots.front().string())
            );
        }

        scratch.bundle.collector.print_issues(diagnostics);
        return false;
    }

    if (root.workspace_as_written.empty()) {
        diagnostics.render_untyped(
            "No Workspace",
            fmt::format(
                "'{}' declares no workspace - list its members with '#[workspace: [\"<directory>\", ...]]' "
                "in {}.",
                root.name, root.path.string()
            )
        );
        return false;
    }

    const Parser::WorkspaceMembers members = Parser::workspace_members(root);

    if (!members.unmatched.empty()) {
        diagnostics.render_untyped(
            "No Such Member",
            fmt::format(
                "the workspace pattern '{}' of '{}' matches no directory holding a 'module.eco'.",
                members.unmatched.front(), root.name
            )
        );
        return false;
    }

    driver.modules = { roots.front().string() };

    for (const std::filesystem::path &member : members.manifests) {
        driver.modules.push_back(member.string());
    }

    return true;
}

static int main_lsp(const Compiler::DriverOptions &driver)
{
    // stdout is the LSP stream; nothing else may write it. unitbuf so each frame
    // leaves before the next read, rather than sitting in a buffer the client is
    // waiting on
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::cout << std::unitbuf;
    Compiler::Lsp::Server server(std::cin, std::cout, driver);
    return server.run();
}

// `envp` is taken rather than reached for, and that is the whole reason `std::env` needs no platform
// conditionals: the environment block arrives as a parameter on every platform we target, whereas the
// `environ` symbol it would otherwise have to read is spelled `_NSGetEnviron()` on Darwin and is not
// portably addressable from IR anywhere. `run` forwards this to the JIT'd program; a `build`'s binary
// gets its own from the OS
static int main_profile(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics
)
{
    std::optional<Compiler::ProfileIssue> issue;
    const Compiler::TerminalCapabilities answering = Compiler::TerminalCapabilities::resolve(
        driver.color,
        driver.format,
        Compiler::TerminalStream::t_stdout
    );
    const int status = Compiler::run_profile_command(driver, std::cout, answering, issue);
    if (issue.has_value()) {
        diagnostics.render_untyped(issue->title, issue->message);
    }
    return status;
}

int main(int argc, char *argv[], char *envp[])
{
    // ahead of everything, so an exception escaping anything below says what it was
    Compiler::install_crash_reporting();

    // a C driver handed a linux cross link to this echoc as its ld.lld
    if (std::getenv(Compiler::k_elf_linker_env) != nullptr) {
        return Compiler::run_elf_linker(argc, argv);
    }

    // before any write: on Windows this sets the console to UTF-8 and turns on virtual-terminal
    // processing. A pipe is left alone; see Compiler::prepare_terminal
    Compiler::prepare_terminal();

#if defined(_WIN32)
    // echo of a string uses `_write` while integers go through `printf`. when stdout is a
    // pipe it is fully buffered, and `fflush(NULL)` from JIT'd code does not drain this
    // process's FILE*. unbuffer so the two writes stay in program order for `echoc run`
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
#endif

    // **parse, then answer, then resolve.** Compiler::parse_command_line owns every rule about what the
    // words mean, including the bare `--` split, so nothing here reaches into argv - and --help and
    // --version come back as answers rather than as an exit taken inside a library, which is what lets
    // the driver choose the stream each of them goes to
    Compiler::CommandLine cli;
    std::string cli_error;

    const bool parsed = Compiler::parse_command_line(argc, argv, cli, cli_error);

    // **the page is drawn with stdout's facts and the refusal with stderr's**, which is the one place in
    // this compiler those legitimately differ: a help page is an answer to a question and belongs on the
    // stream the asker redirected, where everything that reports belongs on the other
    const Compiler::TerminalCapabilities answering = Compiler::TerminalCapabilities::resolve(
        cli.color_choice(),
        cli.diagnostic_format(),
        Compiler::TerminalStream::t_stdout
    );

    const Compiler::CommandLineHelp help(std::cout, answering);

    if (parsed && cli.wants_version) {
        help.render_version();
        return 0;
    }

    if (parsed && cli.wants_help) {
        if (cli.help_topic != nullptr) {
            help.render_option_help(cli.subcommand, *cli.help_topic);
        }
        else {
            help.render_help(cli.subcommand);
        }

        return 0;
    }

    if (!parsed) {
        const Compiler::TerminalCapabilities reporting = Compiler::TerminalCapabilities::resolve(
            cli.color_choice(),
            cli.diagnostic_format(),
            Compiler::TerminalStream::t_stderr
        );

        Compiler::CommandLineHelp(std::cerr, reporting).render_error(cli_error, cli.subcommand);

        return 1;
    }

    // what the invocation *means*, with every implication applied once - see Compiler::DriverOptions.
    // It can still refuse, on a value whose acceptance another owner holds
    Compiler::DriverOptions driver;

    if (!Compiler::resolve_driver_options(cli, driver, cli_error)) {
        std::cerr << cli_error << std::endl;
        return 1;
    }

    // enabled here rather than inside each entry point, so the very first phase a subcommand enters is
    // already being timed
    if (driver.explains(Compiler::ExplainKind::t_time)) {
        Compiler::PhaseTimings::instance().enable();
    }

    // **one renderer, built here and passed down.** Everything that reports takes a reference to it, so
    // there is exactly one answer to what a diagnostic looks like - which is the whole point: this
    // replaced three printers that had each grown their own idea of it
    const Compiler::TerminalCapabilities capabilities
        = Compiler::TerminalCapabilities::resolve(driver.color, driver.format);

    // **stderr, whatever the format.** stdout under `run` belongs to the program being executed, so a
    // compiler writing into it is a compiler whose output cannot be piped - and an editor reading the
    // json form wants one stream that carries diagnostics and nothing else
    const AST::DiagnosticRenderer diagnostics(std::cerr, driver.format, capabilities);

    // **the same stream, and the gate that keeps them from fighting over it.** The checklist is drawn only
    // when stderr is a terminal that can be redrawn, `--silent` was not given, and the format is not the
    // machine-readable one - so a pipe, a CI log and the e2e corpus write nothing and need no
    // configuration, which is the rule `--diagnostics=auto` already follows for the same reason.
    //
    // enabled after the capabilities and not beside PhaseTimings above, because it needs them - and after
    // the renderer, because a row must never be the first thing on a stream a diagnostic is about to fail
    // onto
    if (capabilities.interactive
        && !driver.silent
        && !diagnostics.is_machine_readable()
        && driver.subcommand != Compiler::Subcommand::t_lsp) {
        Compiler::ProgressReporter::instance().enable(std::cerr, capabilities, true);
    }

    if (driver.prints(Compiler::PrintKind::t_manifest)) {
        return main_print_manifest(driver, diagnostics);
    }

    if (driver.workspace && !settle_workspace_roots(driver, diagnostics)) {
        return 1;
    }

    if (driver.prints(Compiler::PrintKind::t_tools)) {
        return main_print_tools(driver, diagnostics);
    }

    switch (driver.subcommand) {
    case Compiler::Subcommand::t_run:
        return main_run(driver, diagnostics, envp);

    case Compiler::Subcommand::t_profile:
        return main_profile(driver, diagnostics);

    case Compiler::Subcommand::t_clean:
        return main_clean(driver, diagnostics);

    case Compiler::Subcommand::t_build:
        return main_build(driver, diagnostics);

    case Compiler::Subcommand::t_install:
        return main_install(driver, diagnostics);

    case Compiler::Subcommand::t_test:
        return main_test(driver, diagnostics, capabilities, envp);

    case Compiler::Subcommand::t_prove:
        return main_prove(driver, diagnostics);

    case Compiler::Subcommand::t_abi:
        return Compiler::main_abi(driver, diagnostics);

    case Compiler::Subcommand::t_lsp:
        return main_lsp(driver);

    // unreachable: the parser refuses an invocation with no command, so this is here to make the switch
    // total rather than to be taken
    case Compiler::Subcommand::t_none:
        break;
    }

    return 1;
}
