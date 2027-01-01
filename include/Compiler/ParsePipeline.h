#ifndef PARSEPIPELINE_H
#define PARSEPIPELINE_H

#pragma once

#include "AST/ASTBundle.h"
#include "Compiler/CompilerOptions.h"
#include "AST/ASTDiagnostic.h"
#include "Parser/ManifestParser.h"
#include "Parser/ModuleParser.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace AST
{
    class Monomorphizer;
};

namespace Compiler
{
    // a tokenization or `#[if:]` filter refusal, with the **exact** title and message
    // `handle_parse` used to render. the path is extra for a language server that wants a
    // whole-file diagnostic at 0:0. `diagnostic` is the located form, minted while the
    // bundle still owns the File
    struct FrontEndFailure
    {
        std::string title;
        std::string message;
        std::optional<std::filesystem::path> path;
        std::optional<AST::Diagnostic> diagnostic;
    };

    // in-memory document overlay. a hit uses the `(path, content)` InputFile constructor;
    // a miss, or an empty function, reads the path from disk. the driver passes nothing
    typedef std::function<std::optional<std::string>(const std::filesystem::path &)> SourceOverride;

    // one root's own build by module name: what AST::RootProgram is before there are modules to
    // point at
    struct RootProgramPlan
    {
        std::string root;
        std::vector<std::string> modules;
    };

    // the inputs parse_front_end_bundle needs, so an eighth positional cannot drift from the
    // seventh. overlay empty means disk
    struct ParseRequest
    {
        const std::vector<const Parser::ModuleManifest *> &manifests;
        const std::vector<std::filesystem::path> &roots;
        const Parser::ActiveTargets &active_targets;
        const std::vector<std::filesystem::path> &loose_sources;
        bool with_stdlib = true;
        SourceOverride overlay;

        // each root's own program for a test run over several, by module name - see root_program_plans.
        // non-empty also asks for a `main` module with no sources, the unit the runner's entry lives in
        std::vector<RootProgramPlan> root_programs;
    };

    // the analysis pipeline between parsing and codegen. ConstantExpander, Monomorphizer,
    // PointerAdjuster, AccessPass, TypeChecker - in that order. `after_monomorphize` sits
    // between Monomorphizer and PointerAdjuster for the one caller that dumps instances
    // there; everyone else leaves it empty.
    //
    // `declarations_only` stops after ConstantExpander: what a declaration says (its name, type,
    // fields, docblock, tool attributes, constants) is settled by then, and the instances and the
    // passes after them are about bodies. TypeChecker::run_declarations then refuses a declaration
    // that is wrong on its own, so a dump is never answered from a broken signature. `-p decls` is
    // answered there
    void run_semantic_pipeline(
        AST::Bundle &bundle,
        const CompilerOptions &options,
        std::function<void(AST::Monomorphizer &)> after_monomorphize = nullptr,
        bool declarations_only = false
    );

    // the project `module.eco` in `directory`, when there is one. the driver asks with CWD;
    // the language server asks with the workspace root
    std::optional<std::filesystem::path> discover_project_manifest(
        const std::filesystem::path &directory
    );

    // where a project is discovered when no `-m` named one. empty discovers nothing
    std::filesystem::path discovery_directory();

    // the `-m`s, or the project in `discovery_dir`. never the stdlib. one owner: graph resolve,
    // hook runner, and `-p tools` all ask
    std::vector<std::filesystem::path> resolve_user_roots(
        const std::vector<std::string> &named_roots,
        bool allow_project_discovery,
        const std::filesystem::path &discovery_dir
    );

    // **where an invocation rooted at this manifest finds its packages.** `--package-dir` when given,
    // then the root's own `vendor/` - Parser::resolve_package_dir, unchanged - and, when the root has
    // none, the `vendor/` of the workspace that lists it as a member.
    //
    // a workspace is installed once, at its root, for every member; a member built from its own
    // directory, or by a hook's tool run there, is otherwise a module with no packages at all. its own
    // `vendor/` still wins, so a member that is installed for alone builds as it always has
    std::filesystem::path package_dir_for(
        const std::filesystem::path &root_manifest,
        const std::filesystem::path &package_dir_override,
        const TargetFacts &facts
    );

    // package dir and program dir onto `scratch`, from the first user root, once per invocation
    void settle_package_dir(
        const std::vector<std::filesystem::path> &user_roots,
        const std::filesystem::path &package_dir_override,
        Parser::ManifestScratch &scratch
    );

    // the manifests this invocation builds, in the order the modules have to be parsed.
    // refusals sit on `scratch.bundle.collector`; the caller renders them. `scratch` is
    // taken rather than built here so the tokens a refusal names still exist when they
    // are printed
    bool resolve_front_end_manifests(
        const std::vector<std::string> &named_roots,
        bool with_stdlib,
        bool allow_project_discovery,
        const std::filesystem::path &discovery_dir,
        const std::filesystem::path &package_dir_override,
        Parser::ManifestScratch &scratch,
        std::vector<Parser::ModuleManifest> &out,
        std::vector<std::filesystem::path> &out_roots,
        Parser::ManifestRead read = Parser::ManifestRead::t_full
    );

    // parse the stdlib (when embedded), the manifest modules, then the loose sources as
    // `main`. ProgressStep placement is the driver's, kept here so a lift cannot move a
    // row. a filter or tokenization refusal comes back as FrontEndFailure; success is
    // nullopt even when the collector already holds issues
    std::optional<FrontEndFailure> parse_front_end_bundle(
        const ParseRequest &request,
        AST::Bundle &bundle,
        Parser::ModuleParser &parser
    );

    // does any of these manifests already own the `main` module name, so loose sources
    // have nowhere to go. one predicate for the driver's cerr refusal and the server
    bool manifest_claims_main_module(const std::vector<const Parser::ModuleManifest *> &manifests);
    bool manifest_claims_main_module(const std::vector<Parser::ModuleManifest> &manifests);

    // the loaded manifest a root path names, null when it is not among them
    const Parser::ModuleManifest *manifest_at_root(
        const std::vector<Parser::ModuleManifest> &manifests,
        const std::filesystem::path &root
    );

    // is this manifest one of the roots the invocation named, as opposed to one pulled in
    // behind it. `resolve_front_end_manifests` already settled each root to the path a
    // manifest records as its own, so this is membership, not another `manifest_at`
    bool manifest_is_a_root(
        const Parser::ModuleManifest &manifest,
        const std::vector<std::filesystem::path> &roots
    );

    // does this manifest name a program of its own? Parser::is_buildable_target:
    // an exe or a lib. a `#[target: test]` produces no artifact. two readers -
    // resolve_programs and collect_shared_top_level_code
    bool module_declares_a_program(const Parser::ModuleManifest &manifest);

    // every `#[target:]` scope the project's roots declare, so a language server sees every
    // file the project can compile. a dependency's scopes stay shut, as `echoc test` leaves
    // them. not one program: the server has no Program, and `--target` is compiling-only.
    // `module_contribution_for` is still the owner of what those scopes contribute.
    // `all_targets_active` is per-manifest; the graph opens every root scope and a dependency's
    // lib scopes, this unions roots only
    Parser::ActiveTargets workspace_analysis_targets(
        const std::vector<Parser::ModuleManifest> &manifests,
        const std::vector<std::filesystem::path> &roots
    );

    // modules this program compiles, in resolve order: what the roots and the compiler's own modules reach
    // through file scope and the open scopes. a module only an unopened scope or a hook reaches is absent,
    // at any depth. driver and language server both ask; the server opens every root scope.
    // a root is always in: a dependency's unopened test scope can resolve to the same
    // path (epm run of a tool sitting at vendor/<name>), and that path must not drop the program
    std::vector<const Parser::ModuleManifest *> program_manifests(
        const std::vector<Parser::ModuleManifest> &manifests,
        const Parser::ActiveTargets &active,
        const std::vector<std::filesystem::path> &roots
    );

    // **what each root's own build would compile, in the order it would parse it**, for a run that
    // builds several roots as one program. `manifests` is the whole graph of that run and `active`
    // its open scopes; a root's own build opens only its own.
    //
    // Parser::order_loaded_graph of each root (compiler-supplied first), then compiled_of with
    // that root's own scopes. the order is part of what a build means, and here another root may
    // have pulled two unrelated modules the other way round
    std::vector<RootProgramPlan> root_program_plans(
        const std::vector<Parser::ModuleManifest> &manifests,
        const Parser::ActiveTargets &active,
        const std::vector<std::filesystem::path> &roots
    );
};

#endif
