#include "law_front_end.h"

#include <AST/ASTDiagnostic.h>
#include <AST/ASTLaw.h>
#include <Compiler/CodegenTarget.h>
#include <Compiler/ParsePipeline.h>
#include <Compiler/TargetFacts.h>
#include <Parser/ManifestParser.h>
#include <Parser/ModuleParser.h>
#include <eco.h>

#include <set>

bool EchoTests::LawFrontEnd::open(
    const std::vector<std::string> &named_roots,
    const std::vector<std::filesystem::path> &loose,
    bool with_stdlib,
    std::string &error
)
{
    Compiler::TargetFacts facts;
    Compiler::CodegenTarget codegen;

    if (!Compiler::TargetFacts::resolve("", "", {}, facts, error)
        || !Compiler::resolve_codegen_target(facts, false, codegen, error)) {
        return false;
    }

    Parser::ManifestScratch scratch(facts);
    std::vector<Parser::ModuleManifest> manifests;
    std::vector<std::filesystem::path> roots;

    if (!Compiler::resolve_front_end_manifests(
            named_roots,
            with_stdlib,
            false,
            Compiler::discovery_directory(),
            {},
            scratch,
            manifests,
            roots)) {
        error = "the manifests did not resolve";
        return false;
    }

    // the roots check their laws and open their test scopes, as `echoc prove` does
    std::set<std::string> checked;

    for (const std::filesystem::path &root : roots) {
        if (const Parser::ModuleManifest *manifest = Compiler::manifest_at_root(manifests, root)) {
            checked.insert(manifest->name);
        }
    }

    if (!loose.empty()) {
        checked.insert(ECO_MAIN_MODULE_NAME);
    }

    Parser::ActiveTargets active;

    for (const Parser::ModuleManifest &manifest : manifests) {
        if (checked.count(manifest.name) == 0) {
            continue;
        }

        for (const Parser::ModuleTarget &target : manifest.targets) {
            if (target.kind == Parser::TargetKind::t_test) {
                active[manifest.name].insert(target.name);
            }
        }
    }

    const std::vector<const Parser::ModuleManifest *> compiled = Compiler::program_manifests(manifests, active, roots);

    _options.facts = facts;
    _options.codegen = codegen;
    _pointer_size.emplace(codegen.pointer_size());
    _layout.emplace(_options);
    _bundle = std::make_unique<AST::Bundle>();

    Parser::ModuleParser parser(facts, {});
    const Compiler::ParseRequest request { compiled, roots, active, loose, with_stdlib, {} };

    if (const std::optional<Compiler::FrontEndFailure> failure = Compiler::parse_front_end_bundle(request, *_bundle, parser)) {
        error = failure->title + ": " + failure->message;
        return false;
    }

    AST::retire_laws(*_bundle, checked);
    Compiler::run_semantic_pipeline(*_bundle, _options);

    if (_bundle->collector.has_critical_issues()) {
        for (const auto &issue : _bundle->collector.issues) {
            const AST::Diagnostic diagnostic = AST::to_diagnostic(*issue);
            const size_t line = diagnostic.primary.file != nullptr ? diagnostic.primary.start.line : 0;

            error += "line " + std::to_string(line) + ": " + diagnostic.message + "\n";
        }

        return false;
    }

    return true;
}
