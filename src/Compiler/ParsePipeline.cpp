#include "Compiler/ParsePipeline.h"

#include "eco.h"
#include "AST/ASTFrameworkAvailability.h"
#include "AST/ASTAccessPass.h"
#include "AST/ASTConstantExpander.h"
#include "AST/ASTDiagnostic.h"
#include "AST/ASTFile.h"
#include "AST/ASTFileRoot.h"
#include "AST/ASTIssue.h"
#include "AST/ASTMonomorphizer.h"
#include "AST/ASTPointerAdjuster.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTStorageAudit.h"
#include "AST/ASTTypeChecker.h"
#include "AST/TypeDeclNode.h"
#include "Compiler/ArtifactFile.h"
#include "Compiler/BuildLayout.h"
#include "Compiler/DependencyTrust.h"
#include "Compiler/PhaseTimings.h"
#include "Compiler/ProgressReporter.h"
#include "Compiler/SettledPath.h"
#include "Compiler/ViewLifetimes.h"

#include <fmt/core.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <unordered_set>
#include <utility>

namespace
{
    std::optional<Parser::ModuleParser::InputFile> input_file_for(
        const std::filesystem::path &path,
        const Compiler::SourceOverride &overlay
    )
    {
        if (overlay) {
            if (const std::optional<std::string> content = overlay(path)) {
                return Parser::ModuleParser::InputFile(path, content.value());
            }
        }

        if (Compiler::is_embedded_stdlib_path(path)) {
            if (const std::optional<std::string> content = Compiler::read_whole_file(path)) {
                return Parser::ModuleParser::InputFile(path, content.value());
            }

            return std::nullopt;
        }

        return Parser::ModuleParser::InputFile(path);
    }

    std::optional<Compiler::FrontEndFailure> missing_embedded_source(
        const std::filesystem::path &path
    )
    {
        return Compiler::FrontEndFailure{
            "Read Failed",
            fmt::format("{}: embedded stdlib source is missing", path.generic_string()),
            path
        };
    }

    std::optional<Compiler::FrontEndFailure> parse_one_input(
        Parser::ModuleParser &parser,
        Parser::ModuleParser::InputPayload &input
    )
    {
        // **caught whatever ECO_DONT_CATCH_EXCEPTIONS says.** that macro exists to let a *compiler
        // bug* crash with a stack trace, and a malformed `#[if: ...]` or a character the lexer has
        // no rule for is a mistake in the source being compiled. reporting either as a crash would
        // blame echoc for it.
        //
        // the banner names conditional compilation and covers a malformed `test` header too, that being
        // the other thing Parser::filter_conditional_tokens decides: a test block is a region compiled
        // under one condition, and the filter has to read its header to know where the region it is
        // dropping ends
        try {
            parser.parse_input(input);
        }
        catch (AST::Module::TokenFilterException &e) {
            Compiler::FrontEndFailure failure{
                "Conditional Compilation Failed", e.what(), std::nullopt };
            if (e.file != nullptr) {
                failure.path = e.file->get_path();
            }

            if (e.refusal.line != 0) {
                AST::Diagnostic diagnostic;
                diagnostic.severity = AST::IssueSeverity::Error;
                diagnostic.message = e.refusal.message;
                diagnostic.primary.file = e.file;
                diagnostic.primary.start = { e.refusal.line, e.refusal.column };
                diagnostic.primary.end = {
                    e.refusal.line,
                    e.refusal.column + (e.refusal.width == 0 ? 1 : e.refusal.width)
                };
                failure.diagnostic = std::move(diagnostic);
            }

            return failure;
        }
        catch (Parser::ModuleParser::TokenizationException &e) {
            Compiler::FrontEndFailure failure{ "Tokenization Failed", e.what(), std::nullopt };
            const uint32_t line = static_cast<uint32_t>(e.exception.get_line());
            uint32_t column = static_cast<uint32_t>(e.exception.get_char_offset());
            if (column == 0) {
                column = 1;
            }

            if (e.file != nullptr) {
                failure.path = e.file->get_path();
            }

            if (line != 0) {
                AST::Diagnostic diagnostic;
                diagnostic.severity = AST::IssueSeverity::Error;
                diagnostic.message = e.what();
                diagnostic.primary.file = e.file;
                diagnostic.primary.start = { line, column };
                diagnostic.primary.end = { line, column + 1 };
                failure.diagnostic = std::move(diagnostic);
            }

            return failure;
        }

        return std::nullopt;
    }

#if ECO_USE_EMBEDDED_STDLIB
    bool read_embedded_stdlib_manifest(
        Parser::ManifestScratch &scratch,
        Parser::ModuleManifest &out
    )
    {
        const std::filesystem::path manifest_path = Compiler::embedded_stdlib_path("module.eco");
        const std::optional<std::string> text = Compiler::embedded_stdlib_manifest_text();
        if (!text.has_value()) {
            scratch.report<AST::Issue::NoSuchManifest>(
                manifest_path.generic_string(),
                1,
                "embedded stdlib is missing module.eco"
            );
            return false;
        }

        scratch.virtual_source_pool = Compiler::embedded_stdlib_relative_paths();
        const bool ok = Parser::read_module_manifest(
            manifest_path,
            scratch,
            out,
            Parser::ManifestRead::t_full,
            text
        );
        scratch.virtual_source_pool.reset();

        if (ok) {
            out.path = manifest_path;
            out.directory = Compiler::k_embedded_stdlib_scheme;
        }

        return ok;
    }
#endif

    void collect_shared_top_level_code(const Parser::ModuleManifest &manifest, AST::Bundle &bundle)
    {
        if (!Compiler::module_declares_a_program(manifest)) {
            return;
        }

        AST::Module *module = bundle.modules.find_module_ptr(manifest.name);

        if (module == nullptr) {
            return;
        }

        for (AST::File &file : module->files()) {
            const bool is_an_entry = std::any_of(manifest.targets.begin(), manifest.targets.end(), [&file](const Parser::ModuleTarget &target) {
                return target.entry == file.get_path();
            });

            const bool is_scoped = !std::binary_search(
                manifest.sources.begin(),
                manifest.sources.end(),
                file.get_path()
            );

            if (is_an_entry || is_scoped || file.root == nullptr) {
                continue;
            }

            AST::Node *statement = AST::first_top_level_statement(*file.root);

            if (statement == nullptr) {
                continue;
            }

            const TokenReference *token = AST::source_token_of(*statement);

            if (token == nullptr) {
                continue;
            }

            bundle.collector.collect_issue<AST::Issue::TopLevelCodeOutsideEntry>(
                AST::CodeRef{ module, token->make_slice() },
                manifest.name,
                file.get_path().filename().string()
            );
        }
    }

    // a plan's names as the parsed modules they are by now; one not parsed yet is left out
    AST::RootProgram bind_root_program(const Compiler::RootProgramPlan &plan, AST::ModuleCollection &modules)
    {
        AST::RootProgram program;
        program.root = modules.find_module_ptr(plan.root);

        for (const std::string &name : plan.modules) {
            if (const AST::Module *module = modules.find_module_ptr(name)) {
                program.modules.push_back(module);
            }
        }

        return program;
    }

    std::optional<Compiler::FrontEndFailure> parse_manifest_modules(
        const std::vector<const Parser::ModuleManifest *> &manifests,
        const std::vector<std::filesystem::path> &roots,
        const Parser::ActiveTargets &active_targets,
        const Compiler::SourceOverride &overlay,
        AST::Bundle &bundle,
        Parser::ModuleParser &parser,
        bool with_stdlib
    )
    {
        // each manifest's module by path, and the standard library's modules, which every module reaches.
        // `manifests` is in dependency order, so a dependency's reach is complete before it is read
        std::map<std::filesystem::path, const AST::Module *> module_by_path;
        std::unordered_set<const AST::Module *> compiler_supplied;

        // oldest version of each framework a program built here runs on: the lowest an `sdk`
        // requirement names. keyed by the framework the requirement resolved to, which its members share
        std::map<std::string, AST::FrameworkVersion> framework_minimum;

        // the frameworks whose system interface the program asks for (`spi: true`)
        std::set<std::string> spi_allowed;
        std::map<std::filesystem::path, const Parser::ModuleManifest *> manifest_by_path;

        for (const Parser::ModuleManifest *entry : manifests) {
            manifest_by_path.emplace(entry->path, entry);
        }

        for (const Parser::ModuleManifest *entry : manifests) {
            for (const Parser::ModuleRequirement &requirement : entry->requirements) {
                const auto required = manifest_by_path.find(requirement.resolved);

                if (requirement.source_kind != Parser::RequirementSourceKind::t_sdk || required == manifest_by_path.end()
                    || required->second->framework.empty()) {
                    continue;
                }

                if (requirement.spi) {
                    spi_allowed.insert(required->second->framework);
                }

                // the manifest refused one that does not parse, so none is kept to shadow a lower one
                std::optional<AST::FrameworkVersion> wanted = AST::framework_version_of(requirement.version);

                if (!wanted) {
                    continue;
                }

                auto [held, inserted] = framework_minimum.emplace(required->second->framework, *wanted);

                if (!inserted && wanted->packed < held->second.packed) {
                    held->second = std::move(*wanted);
                }
            }
        }

        for (const Parser::ModuleManifest *entry : manifests) {
            const Parser::ModuleManifest &manifest = *entry;

            Compiler::ProgressStep step(
                Compiler::ProgressReporter::instance(),
                Compiler::ProgressPhase::t_parse,
                manifest.name
            );

            AST::module_handle_t handle = bundle.modules.add_module(manifest.name);
            auto &module = bundle.modules.get_module(handle);
            module.compiler_supplied = Compiler::is_compiler_supplied_module(manifest);
            module.writes_compiler_attributes = module.compiler_supplied || !with_stdlib;
            module.directory = manifest.directory;
            module.framework = manifest.framework;
            module.is_interface = manifest.is_interface;
            module.framework_private = manifest.framework_private;
            module.spi_allowed = spi_allowed.count(manifest.framework) != 0;

            if (const auto minimum = framework_minimum.find(manifest.framework); minimum != framework_minimum.end()) {
                module.framework_minimum = minimum->second;
            }

            if (!manifest.directory.empty() && !module.compiler_supplied) {
                module.proofs_directory = manifest.proofs_dir.empty() ? manifest.directory / "proofs" : manifest.proofs_dir;
            }

            auto input = Parser::ModuleParser::InputPayload {
                .files = {},
                .module = module,
                .collector = bundle.collector
            };

            const Parser::ModuleContribution contribution =
                Parser::module_contribution_for(manifest, active_targets);

            if (!Compiler::module_is_trusted(manifest, roots)) {
                if (const std::optional<std::string> refusal =
                        Compiler::dependency_contribution_refusal(manifest, contribution)) {
                    return Compiler::FrontEndFailure{
                        "Dependency Refused", refusal.value(), manifest.path };
                }
            }

            // before the parse, whose type-name sites already ask - see AST::Module::reach
            module.reach = compiler_supplied;
            module.reach.insert(&module);
            for (const std::filesystem::path &dependency : contribution.depends) {
                if (const auto found = module_by_path.find(dependency); found != module_by_path.end()) {
                    module.reach.insert(found->second->reach.begin(), found->second->reach.end());
                }
            }

            if (module.compiler_supplied) {
                compiler_supplied.insert(&module);
            }

            module_by_path.emplace(manifest.path, &module);

            for (const auto &source : contribution.sources) {
                if (auto file = input_file_for(source, overlay)) {
                    file->tests_only = std::find(
                        contribution.tests_only_sources.begin(),
                        contribution.tests_only_sources.end(),
                        source
                    ) != contribution.tests_only_sources.end();
                    input.files.push_back(std::move(*file));
                }
                else {
                    return missing_embedded_source(source);
                }
            }

            step.summary(fmt::format(
                "{} file{}",
                contribution.sources.size(), contribution.sources.size() == 1 ? "" : "s"
            ));

            if (Compiler::manifest_is_a_root(manifest, roots)) {
                step.detail(contribution.sources);
            }

            if (auto failure = parse_one_input(parser, input)) {
                return failure;
            }

            step.finish(true);
        }

        return std::nullopt;
    }
};

// a type each instance of which holds a larger one. asked once the parse is over, and again once all instances are made
static bool refuses_growing_types(AST::Bundle &bundle)
{
    if (!bundle.collector.type_registry.has_growing_type()) {
        return false;
    }

    for (auto &module : bundle.modules) {
        for (AST::TypeDeclNode *node : module->nodes.of_type<AST::TypeDeclNode>()) {
            const AST::ValueType type = node->value_type();

            if (type.has_complex_type() && bundle.collector.type_registry.grows_without_end(type.get_complex_type())) {
                const TokenReference &at = node->declaration_site_token();

                bundle.collector.collect_issue<AST::Issue::GenericError>(
                    AST::CodeRef{module.get(), at.make_slice()},
                    fmt::format("each '{}' holds a larger one, and that one a larger one again, so there is no last type.", type.get_type_desciption())
                );
            }
        }
    }

    return true;
}

namespace
{
    // the storage audit's estimate, for a run that checks laws and for the suite and the generators, which set the variable
    AST::StorageDoubt storage_doubt(const AST::Bundle &bundle)
    {
        const char *asked = std::getenv("ECO_STORAGE_AUDIT");

        if (asked != nullptr && std::strcmp(asked, "strict") == 0) {
            return AST::StorageDoubt::t_fault;
        }

        const bool is_checked = std::any_of(bundle.modules.begin(), bundle.modules.end(), [](const auto &module) { return module->checks_laws; });
        return is_checked ? AST::StorageDoubt::t_answered : AST::StorageDoubt::t_unasked;
    }
}

void Compiler::run_semantic_pipeline(
    AST::Bundle &bundle,
    const CompilerOptions &options,
    std::function<void(AST::Monomorphizer &)> after_monomorphize,
    bool declarations_only
)
{
    {
        Compiler::ScopedPhase phase("constants");
        Compiler::ProgressReporter::instance().tick("constants");
        AST::ConstantExpander(bundle).run();
    }

    if (refuses_growing_types(bundle)) {
        return;
    }

    if (declarations_only) {
        Compiler::ScopedPhase phase("types");
        Compiler::ProgressReporter::instance().tick("types");
        AST::TypeChecker(bundle, options).run_declarations();
        return;
    }

    AST::Monomorphizer monomorphizer(bundle);

    {
        Compiler::ScopedPhase phase("instances");
        Compiler::ProgressReporter::instance().tick("instances");
        monomorphizer.run();
    }

    if (refuses_growing_types(bundle)) {
        return;
    }

    if (after_monomorphize) {
        after_monomorphize(monomorphizer);
    }

    {
        Compiler::ScopedPhase phase("pointers");
        Compiler::ProgressReporter::instance().tick("pointers");
        AST::PointerAdjuster(bundle).run();
    }

    {
        Compiler::ScopedPhase phase("access");
        Compiler::ProgressReporter::instance().tick("access");
        AST::AccessPass(bundle).run();
    }

    {
        Compiler::ScopedPhase phase("types");
        Compiler::ProgressReporter::instance().tick("types");
        AST::TypeChecker(bundle, options).run();
    }

    if (!bundle.collector.has_critical_issues()) {
        Compiler::ScopedPhase phase("borrows");
        Compiler::ProgressReporter::instance().tick("borrows");
        Compiler::check_dangling_views(bundle);
    }

    if (!bundle.collector.has_critical_issues()) {
        Compiler::ScopedPhase phase("storage");
        Compiler::ProgressReporter::instance().tick("storage");
        bundle.collector.storage_doubts = AST::expect_sound_storage(bundle, storage_doubt(bundle));
    }
}

std::optional<std::filesystem::path> Compiler::discover_project_manifest(
    const std::filesystem::path &directory
)
{
    if (directory.empty()) {
        return std::nullopt;
    }

    return Parser::manifest_at(directory);
}

std::filesystem::path Compiler::discovery_directory()
{
    std::error_code ec;
    const std::filesystem::path here = std::filesystem::current_path(ec);

    return ec ? std::filesystem::path{} : here;
}

std::vector<std::filesystem::path> Compiler::resolve_user_roots(
    const std::vector<std::string> &named_roots,
    bool allow_project_discovery,
    const std::filesystem::path &discovery_dir
)
{
    std::vector<std::filesystem::path> named;

    for (const std::string &root : named_roots) {
        named.push_back(std::filesystem::path(root));
    }

    if (named.empty() && allow_project_discovery) {
        if (const std::optional<std::filesystem::path> discovered =
                discover_project_manifest(discovery_dir)) {
            named.push_back(discovered.value());
        }
    }

    std::vector<std::filesystem::path> out;

    for (const std::filesystem::path &root : named) {
        const std::optional<std::filesystem::path> resolved = Parser::manifest_at(root);

        out.push_back(resolved.has_value() ? Compiler::canonical_or_absolute(resolved.value()) : root);
    }

    return out;
}

std::filesystem::path Compiler::package_dir_for(
    const std::filesystem::path &root_manifest,
    const std::filesystem::path &package_dir_override,
    const Compiler::TargetFacts &facts
)
{
    const std::filesystem::path own = Parser::resolve_package_dir(
        root_manifest.parent_path(),
        package_dir_override
    );

    std::error_code ec;

    if (!package_dir_override.empty() || own.empty() || std::filesystem::is_directory(own, ec)) {
        return own;
    }

    // how far up a workspace root may sit. `modules/<a>/<b>` is three, and a manifest that lists a
    // member deeper than this can still be named with `--package-dir`
    constexpr int k_max_workspace_depth = 8;

    const std::filesystem::path member = Compiler::canonical_or_absolute(root_manifest);
    std::filesystem::path here = member.parent_path();

    for (int depth = 0; depth < k_max_workspace_depth; depth++) {
        const std::filesystem::path parent = here.parent_path();

        if (parent.empty() || parent == here) {
            break;
        }

        here = parent;

        const std::filesystem::path candidate = here / "module.eco";

        if (!std::filesystem::is_regular_file(candidate, ec)) {
            continue;
        }

        // a scratch of its own: a manifest further up that does not read is somebody else's, and its
        // refusals are not this build's to print
        Parser::ManifestScratch probe(facts);
        Parser::ModuleManifest above;

        if (!Parser::read_module_manifest(candidate, probe, above, Parser::ManifestRead::t_written)) {
            continue;
        }

        const std::vector<std::filesystem::path> members = Parser::workspace_members(above).manifests;

        if (std::find(members.begin(), members.end(), member) != members.end()) {
            return Parser::resolve_package_dir(here, {});
        }
    }

    return own;
}

void Compiler::settle_package_dir(
    const std::vector<std::filesystem::path> &user_roots,
    const std::filesystem::path &package_dir_override,
    Parser::ManifestScratch &scratch
)
{
    if (!user_roots.empty()) {
        scratch.entry_directory = Compiler::canonical_or_absolute(user_roots.front().parent_path());
        scratch.package_dir = package_dir_for(
            user_roots.front(),
            package_dir_override,
            scratch.parser.target_facts
        );
    }
    else if (!package_dir_override.empty()) {
        scratch.package_dir = Parser::resolve_package_dir({}, package_dir_override);
    }
}

bool Compiler::resolve_front_end_manifests(
    const std::vector<std::string> &named_roots,
    bool with_stdlib,
    bool allow_project_discovery,
    const std::filesystem::path &discovery_dir,
    const std::filesystem::path &package_dir_override,
    Parser::ManifestScratch &scratch,
    std::vector<Parser::ModuleManifest> &out,
    std::vector<std::filesystem::path> &out_roots,
    Parser::ManifestRead read
)
{
    std::vector<std::filesystem::path> roots;

#if !ECO_USE_EMBEDDED_STDLIB
    if (with_stdlib) {
        roots.push_back(std::filesystem::path(STDLIB_SOURCE_DIR) / "module.eco");
    }
#endif

    out_roots = resolve_user_roots(named_roots, allow_project_discovery, discovery_dir);
    roots.insert(roots.end(), out_roots.begin(), out_roots.end());

    settle_package_dir(out_roots, package_dir_override, scratch);

    bool ok = true;
    if (!roots.empty()) {
        ok = Parser::resolve_module_graph(roots, scratch, out, read);
    }

#if ECO_USE_EMBEDDED_STDLIB
    if (ok && with_stdlib) {
        Parser::ModuleManifest stdlib;
        if (!read_embedded_stdlib_manifest(scratch, stdlib)) {
            return false;
        }

        out.insert(out.begin(), std::move(stdlib));
    }
#else
    (void)with_stdlib;
#endif

    return ok;
}

std::optional<Compiler::FrontEndFailure> Compiler::parse_front_end_bundle(
    const ParseRequest &request,
    AST::Bundle &bundle,
    Parser::ModuleParser &parser
)
{
    if (auto failure = parse_manifest_modules(
        request.manifests,
        request.roots,
        request.active_targets,
        request.overlay,
        bundle,
        parser,
        request.with_stdlib
    )) {
        return failure;
    }

    for (const Parser::ModuleManifest *manifest : request.manifests) {
        collect_shared_top_level_code(*manifest, bundle);
    }

    for (const RootProgramPlan &plan : request.root_programs) {
        bundle.root_programs.push_back(bind_root_program(plan, bundle.modules));
    }

    // a several-roots test run has no sources and still needs a `main` unit for its runner
    if (request.loose_sources.empty() && request.root_programs.empty()) {
        return std::nullopt;
    }

    Compiler::ProgressStep step(
        Compiler::ProgressReporter::instance(),
        Compiler::ProgressPhase::t_parse,
        ECO_MAIN_MODULE_NAME
    );

    AST::module_handle_t module_handle = bundle.modules.add_module(ECO_MAIN_MODULE_NAME);
    auto &module = bundle.modules.get_module(module_handle);
    module.writes_compiler_attributes = !request.with_stdlib;

    auto input = Parser::ModuleParser::InputPayload {
        .files = {},
        .module = module,
        .collector = bundle.collector
    };

    for (const auto &source_file : request.loose_sources) {
        if (auto file = input_file_for(source_file, request.overlay)) {
            input.files.push_back(std::move(*file));
        }
        else {
            return missing_embedded_source(source_file);
        }
    }

    step.summary(fmt::format(
        "{} file{}",
        request.loose_sources.size(), request.loose_sources.size() == 1 ? "" : "s"
    ));
    step.detail(request.loose_sources);

    if (auto failure = parse_one_input(parser, input)) {
        return failure;
    }

    step.finish(true);
    return std::nullopt;
}

bool Compiler::module_declares_a_program(const Parser::ModuleManifest &manifest)
{
    return std::any_of(
        manifest.targets.begin(), manifest.targets.end(),
        [](const Parser::ModuleTarget &target) {
            return Parser::is_buildable_target(target.kind);
        }
    );
}

bool Compiler::manifest_claims_main_module(
    const std::vector<const Parser::ModuleManifest *> &manifests
)
{
    return std::any_of(
        manifests.begin(), manifests.end(),
        [](const Parser::ModuleManifest *manifest) {
            return manifest->name == ECO_MAIN_MODULE_NAME;
        }
    );
}

bool Compiler::manifest_claims_main_module(const std::vector<Parser::ModuleManifest> &manifests)
{
    return std::any_of(
        manifests.begin(), manifests.end(),
        [](const Parser::ModuleManifest &manifest) {
            return manifest.name == ECO_MAIN_MODULE_NAME;
        }
    );
}

const Parser::ModuleManifest *Compiler::manifest_at_root(
    const std::vector<Parser::ModuleManifest> &manifests,
    const std::filesystem::path &root
)
{
    const auto found = std::find_if(
        manifests.begin(),
        manifests.end(),
        [&root](const Parser::ModuleManifest &manifest) { return manifest.path == root; }
    );

    return found == manifests.end() ? nullptr : &*found;
}

bool Compiler::manifest_is_a_root(
    const Parser::ModuleManifest &manifest,
    const std::vector<std::filesystem::path> &roots
)
{
    return std::find(roots.begin(), roots.end(), manifest.path) != roots.end();
}

Parser::ActiveTargets Compiler::workspace_analysis_targets(
    const std::vector<Parser::ModuleManifest> &manifests,
    const std::vector<std::filesystem::path> &roots
)
{
    Parser::ActiveTargets active;
    for (const Parser::ModuleManifest &manifest : manifests) {
        // a dependency's target scopes belong to that project. opened here they would compile
        // beside every other dependency's extras and collide on their helper types
        if (!manifest_is_a_root(manifest, roots)) {
            continue;
        }

        Parser::ActiveTargets one = Parser::all_targets_active(manifest);
        for (auto &[module, names] : one) {
            active[module].insert(names.begin(), names.end());
        }
    }

    return active;
}

// modules this program is made of, dependency-first. a scoped `#[depends:]` is compiled only when
// that scope is open. seed is roots plus every module no target's scope declares, then close over
// what opened scopes name. a root is never conditional: a dependency's unopened test
// `#[requires:]` can resolve to the same path as the program when that program is the package
// sitting at vendor/<name>
namespace
{
    std::vector<const Parser::ModuleManifest *> compiled_of(
        const std::vector<const Parser::ModuleManifest *> &manifests,
        const Parser::ActiveTargets &active,
        const std::vector<std::filesystem::path> &roots
    )
    {
        std::set<std::filesystem::path> reached;

        for (const Parser::ModuleManifest *manifest : manifests) {
            for (const Parser::ModuleTarget &target : manifest->targets) {
                reached.insert(target.depends.begin(), target.depends.end());
            }

            // a hook's dependencies are its tool's. seeded as conditional, never activated: loaded, not compiled
            for (const Parser::ModuleHook &hook : manifest->hooks) {
                reached.insert(hook.depends.begin(), hook.depends.end());
            }
        }

        std::vector<const Parser::ModuleManifest *> out;

        // `reached` holds the conditional ones until here, where it becomes its complement plus whatever the
        // walk adds - which is the set this function is actually computing.
        //
        // no fast path for "nothing is conditional", deliberately: an empty `conditional` makes the
        // complement the whole list and the walk can only add what is already in it, so the general path
        // already answers that case with the same set in the same order - and a second path a reader has to
        // prove equivalent is the one that eventually stops being
        std::set<std::filesystem::path> conditional;
        conditional.swap(reached);

        for (const Parser::ModuleManifest *manifest : manifests) {
            if (Compiler::manifest_is_a_root(*manifest, roots)
                || conditional.find(manifest->path) == conditional.end()) {
                reached.insert(manifest->path);
            }
        }

        std::vector<std::filesystem::path> depends;

        for (auto manifest = manifests.rbegin();
                manifest != manifests.rend(); ++manifest) {
            if (reached.find((*manifest)->path) == reached.end()) {
                continue;
            }

            depends.clear();
            Parser::append_active_depends(**manifest, active, depends);
            reached.insert(depends.begin(), depends.end());
        }

        for (const Parser::ModuleManifest *manifest : manifests) {
            if (reached.find(manifest->path) != reached.end()) {
                out.push_back(manifest);
            }
        }

        return out;
    }
};

std::vector<const Parser::ModuleManifest *> Compiler::program_manifests(
    const std::vector<Parser::ModuleManifest> &manifests,
    const Parser::ActiveTargets &active,
    const std::vector<std::filesystem::path> &roots
)
{
    std::vector<const Parser::ModuleManifest *> all;
    all.reserve(manifests.size());

    for (const Parser::ModuleManifest &manifest : manifests) {
        all.push_back(&manifest);
    }

    return compiled_of(all, active, roots);
}

std::vector<Compiler::RootProgramPlan> Compiler::root_program_plans(
    const std::vector<Parser::ModuleManifest> &manifests,
    const Parser::ActiveTargets &active,
    const std::vector<std::filesystem::path> &roots
)
{
    std::map<std::filesystem::path, const Parser::ModuleManifest *> by_path;

    for (const Parser::ModuleManifest &manifest : manifests) {
        by_path.emplace(manifest.path, &manifest);
    }

    std::vector<RootProgramPlan> out;

    for (const std::filesystem::path &root_path : roots) {
        const auto found = by_path.find(root_path);

        if (found == by_path.end()) {
            continue;
        }

        const Parser::ModuleManifest &root = *found->second;

        // compiler-supplied first, then this root: the same roots resolve_module_graph would have
        // been handed for that root's own invocation
        std::vector<std::filesystem::path> own_roots;

        for (const Parser::ModuleManifest &manifest : manifests) {
            if (Compiler::is_compiler_supplied_module(manifest)) {
                own_roots.push_back(manifest.path);
            }
        }

        own_roots.push_back(root.path);

        std::vector<const Parser::ModuleManifest *> graph;
        Parser::order_loaded_graph(by_path, own_roots, graph);

        // only the root's own scopes are open in its own build. the others are roots here and
        // libraries there
        Parser::ActiveTargets own;
        const auto opened = active.find(root.name);

        if (opened != active.end()) {
            own.emplace(root.name, opened->second);
        }

        RootProgramPlan plan;
        plan.root = root.name;

        for (const Parser::ModuleManifest *manifest : compiled_of(graph, own, { root.path })) {
            plan.modules.push_back(manifest->name);
        }

        out.push_back(std::move(plan));
    }

    return out;
}
