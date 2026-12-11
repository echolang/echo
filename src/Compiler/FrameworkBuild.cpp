#include "Compiler/FrameworkBuild.h"

#include "AST/ASTBundle.h"
#include "AST/ASTDiagnosticRenderer.h"
#include "AST/ASTFrameworkAvailability.h"
#include "AST/ASTObjectPrivacy.h"
#include "Compiler/AbiDiff.h"
#include "Compiler/BuildLayout.h"
#include "Compiler/CommandLineOption.h"
#include "Compiler/DriverOptions.h"
#include "Compiler/HostTool.h"
#include "Compiler/ParsePipeline.h"
#include "Compiler/ProgressReporter.h"
#include "Compiler/PublicTools.h"
#include "Compiler/TargetFacts.h"

#include <fmt/core.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

bool Compiler::refuse_unshared_image(
    const Compiler::DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const Compiler::CodegenTarget &row,
    const std::string &subject
)
{
    if (auto refusal = row.framework_refusal()) {
        diagnostics.render_untyped("Framework Needs ELF Or Mach-O", *refusal);
        return false;
    }

    if (driver.whole_program) {
        diagnostics.render_untyped("Framework Is Not Whole", fmt::format(
            "{}, and '--optimize whole' would merge the image and what it links into one. Build it with the "
            "default '--optimize module'.",
            subject
        ));
        return false;
    }

    if (driver.options.using_alloc_cache()) {
        diagnostics.render_untyped("Allocation Cache Unavailable", fmt::format(
            "{}, and '--alloc-cache' keeps a cache per image: a block one image allocates cannot go back to "
            "another's.",
            subject
        ));
        return false;
    }

    return true;
}

// framework images an enclosing build already built, one path per line. a child reaching one checks it
// is there, so a chain of frameworks is built once per framework
static constexpr const char *k_built_framework_images_env = "ECO_INTERNAL_FRAMEWORK_IMAGES";

static std::set<std::string> built_framework_images()
{
    std::set<std::string> out;
    const char *listed = std::getenv(k_built_framework_images_env);

    if (listed == nullptr) {
        return out;
    }

    std::istringstream lines(listed);

    for (std::string line; std::getline(lines, line);) {
        if (!line.empty()) {
            out.insert(line);
        }
    }

    return out;
}

// the child build of a framework image: that module as the root, its own target, and every flag that
// decides what the image's code is, so it defines what the program declared against. `--no-hooks`:
// its hooks are its author's
static std::vector<std::string> framework_build_argv(
    const Compiler::DriverOptions &driver,
    const Parser::ModuleManifest &manifest,
    const Parser::ModuleTarget &target,
    const std::filesystem::path &package_dir
)
{
    using Compiler::Opt;

    std::vector<std::string> argv = Compiler::child_build_argv(manifest.path, target.name, package_dir, driver.build_dir);

    const auto flag = [&argv](Opt id, bool on = true) {
        if (on) {
            argv.push_back(std::string("--") + Compiler::option_for(id).name);
        }
    };

    const auto pass = [&argv](Opt id, const std::string &value) {
        if (!value.empty()) {
            argv.push_back(std::string("--") + Compiler::option_for(id).name);
            argv.push_back(value);
        }
    };

    flag(driver.options.mode == Compiler::BuildMode::t_release ? Opt::t_release : Opt::t_debug);
    pass(Opt::t_target_os, driver.target_os);
    pass(Opt::t_target_arch, driver.target_arch);
    pass(Opt::t_sysroot, driver.sysroot.string());
    pass(Opt::t_target_cpu, driver.options.target_cpu);
    pass(Opt::t_target_features, driver.options.target_features);
    pass(Opt::t_target_libc, driver.target_libc);

    for (const std::string &define : driver.defines) {
        pass(Opt::t_define, define);
    }

    for (const std::string &link : driver.link) {
        pass(Opt::t_link, link);
    }

    // the settled mode: `-g` alone implies none here, and would not imply the same thing in a child
    // handed `-g` beside a `--profile` it was not
    const Compiler::OptimizeMode optimize = driver.optimize == Compiler::OptimizeMode::t_none
        ? Compiler::OptimizeMode::t_none : Compiler::OptimizeMode::t_module;
    const Compiler::OptionValue *optimize_word =
        Compiler::option_value_for_code(Compiler::option_for(Opt::t_optimize), static_cast<unsigned int>(optimize));
    pass(Opt::t_optimize, optimize_word->name);

    flag(Opt::t_ios_device, driver.ios_device);
    flag(Opt::t_no_stdlib, driver.no_stdlib);
    flag(Opt::t_no_tbaa, driver.options.no_tbaa);
    flag(Opt::t_check_refcounts, driver.options.check_refcounts);

    // one counter for the process, so both sides of it count or neither does
    flag(Opt::t_track_allocations, driver.options.track_allocations);
    flag(Opt::t_fixed_hash_seed, driver.options.fixed_hash_seed);
    flag(Opt::t_debug_symbols, driver.options.debug_info);

    return argv;
}

bool Compiler::link_framework_images(
    const DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    const ImageLinkingInvocation &invocation,
    const std::vector<ImageLinkingProgram> &programs
)
{
    const bool shipping = driver.subcommand == Compiler::Subcommand::t_build
        || driver.subcommand == Compiler::Subcommand::t_install;
    const bool jitting = (Compiler::bit_of(driver.subcommand) & Compiler::accepts::jitting) != 0;

    if (!shipping && !jitting) {
        return true;
    }

    struct Framework
    {
        const Parser::ModuleManifest *manifest;
        const Parser::ModuleTarget *target;
        Compiler::LinkedImage image;

        // some program links it, so one nothing reaches is not built
        bool linked = false;
    };

    std::vector<Framework> frameworks;

    // `run` in the compiler itself (the jit): it binds nothing to an image. identities a program
    // shares with one (Codegen/ProcessIdentity.h) are the loader's to bind
    const bool in_the_compiler = driver.subcommand == Compiler::Subcommand::t_run
        && !runs_natively(driver, invocation.target_facts);

    for (const Parser::ModuleManifest &manifest : invocation.manifests) {
        const Parser::ModuleTarget *found = Parser::framework_target_of(manifest);

        if (found == nullptr || (!shipping && manifest.interface_image.empty())) {
            continue;
        }

        if (in_the_compiler && !manifest.interface_image.empty()) {
            diagnostics.render_untyped("Framework Interface Not Compiled In", fmt::format(
                "the framework '{}' is an interface, and the bodies it declares are in its image '{}', which "
                "only a binary links. This 'echoc run' runs the program in the compiler instead ('--explain "
                "prune', or a '--target-os' this machine cannot run): build it.",
                manifest.name, manifest.interface_image.filename().string()
            ));
            return false;
        }

        // an interface ships with its image, so there is nothing to build. otherwise where the child
        // writes it: the framework is that build's root, and a root's `#[build_dir:]` is honoured
        const std::filesystem::path image = !manifest.interface_image.empty()
            ? manifest.interface_image
            : Compiler::BuildLayout::resolve(driver.build_dir, &manifest, { manifest.path }, {})
                .target_binary(manifest, invocation.codegen.framework_file_name(found->name, found->abi));

        frameworks.push_back(Framework{
            &manifest, found,
            Compiler::LinkedImage{
                manifest.name, manifest.framework_members, image,
                !shipping || found->install_dir.empty() ? image.parent_path().string() : found->install_dir } });
    }

    if (frameworks.empty()) {
        return true;
    }

    std::set<std::string> built_images = built_framework_images();

    // the packages this invocation resolved its graph from, so each child reads the same one
    const std::filesystem::path package_dir = invocation.roots.empty()
        ? driver.package_dir
        : Compiler::package_dir_for(invocation.roots.front(), driver.package_dir, invocation.target_facts);

    for (const ImageLinkingProgram &program : programs) {
        std::vector<Compiler::LinkedImage> images;

        // what this program is made of. a framework only another target's scope reaches is not this
        // program's to link
        const std::vector<const Parser::ModuleManifest *> compiled =
            Compiler::program_manifests(invocation.manifests, program.active_targets, invocation.roots);

        for (Framework &framework : frameworks) {
            const auto &members = framework.image.members;

            if (std::find(compiled.begin(), compiled.end(), framework.manifest) == compiled.end()) {
                continue;
            }

            // a program of one of the framework's own modules compiles the framework in
            if (std::find(members.begin(), members.end(), program.entry_module) == members.end()) {
                images.push_back(framework.image);
                framework.linked = true;
            }
        }

        if (images.empty()) {
            continue;
        }

        const std::string subject = fmt::format(
            "'{}' links the framework '{}'",
            program.output.filename().string(),
            images.front().module
        );

        if (!refuse_unshared_image(driver, diagnostics, program.codegen, subject)) {
            return false;
        }

        // the image is built without the frame pointers the sampler walks, and allocates past its hooks
        if (driver.options.profiling()) {
            diagnostics.render_untyped("Profile Unavailable", fmt::format(
                "{}, and profiling a program that links a framework image is not supported yet: the image "
                "has none of the frame pointers and hooks the profiler reads.",
                subject
            ));
            return false;
        }

        program.codegen = program.codegen.linking_images(std::move(images));
    }

    for (const Framework &framework : frameworks) {
        if (!framework.linked) {
            continue;
        }

        const bool is_interface = !framework.manifest->interface_image.empty();
        const std::string image = framework.image.image.lexically_normal().string();
        std::error_code ec;

        // an interface ships with its image, and one the enclosing build already made is there
        if (is_interface || built_images.count(image) != 0) {
            if (std::filesystem::is_regular_file(framework.image.image, ec)) {
                continue;
            }

            if (is_interface) {
                diagnostics.render_untyped("Framework Image Missing", fmt::format(
                    "the interface of '{}' names the image '{}', and it is not there.",
                    framework.manifest->name, framework.image.image.string()
                ));
            }
            else {
                diagnostics.render_untyped("Framework Did Not Build", fmt::format(
                    "the framework '{}' of module '{}' was built, and '{}' is not there.",
                    framework.target->name, framework.manifest->name, image
                ));
            }

            return false;
        }

        Compiler::ProgressStep step(
            Compiler::ProgressReporter::instance(),
            Compiler::ProgressPhase::t_framework,
            framework.manifest->name
        );

        std::string listed;

        for (const std::string &each : built_images) {
            listed += each + "\n";
        }

        // dependencies first, so each child finds every framework below it already built
        const Compiler::CapturedProcess built = Compiler::run_captured(
            framework_build_argv(driver, *framework.manifest, *framework.target, package_dir),
            0,
            {},
            { { k_built_framework_images_env, listed } }
        );
        const bool written = built.exit_code == 0 && std::filesystem::is_regular_file(framework.image.image, ec);
        step.finish(written);

        if (!written) {
            diagnostics.render_untyped("Framework Did Not Build", fmt::format(
                "the framework '{}' of module '{}' did not build into '{}'.\n{}",
                framework.target->name, framework.manifest->name, framework.image.image.string(), built.output
            ));
            return false;
        }

        built_images.insert(image);
    }

    return true;
}

void Compiler::settle_framework_row(
    const std::string &entry_module,
    const std::vector<const Parser::ModuleManifest *> &manifests,
    Compiler::CodegenTarget &row
)
{
    // a framework this program compiles in, its own included, answers `available()` with its own version
    std::vector<std::pair<std::string, uint64_t>> compiled;
    const Parser::ModuleManifest *entry = nullptr;

    for (const Parser::ModuleManifest *manifest : manifests) {
        if (manifest->name == entry_module) {
            entry = manifest;
        }

        if (manifest->framework != manifest->name || row.provided_by_image(manifest->name)) {
            continue;
        }

        compiled.emplace_back(manifest->name, AST::parse_framework_version(manifest->version).value_or(0));
    }

    row = row.with_compiled_frameworks(std::move(compiled));

    if (row.is_framework() && entry != nullptr) {
        row = row.with_framework_members(entry->framework_members);
    }
}

bool Compiler::plan_framework_build_interface(
    const DriverOptions &driver,
    const AST::DiagnosticRenderer &diagnostics,
    AST::Bundle &bundle,
    std::optional<AST::ObjectPrivacy> &privacy,
    const CodegenTarget &row,
    const std::vector<const Parser::ModuleManifest *> &manifests,
    const std::string &entry_module,
    const Parser::ActiveTargets &active_targets,
    const std::filesystem::path &output,
    FrameworkInterface &out
)
{
    if (!row.is_framework()
        || (driver.subcommand != Compiler::Subcommand::t_build && driver.subcommand != Compiler::Subcommand::t_install)) {
        return true;
    }

    const Parser::ModuleManifest *manifest = nullptr;
    std::map<std::filesystem::path, const Parser::ModuleManifest *> by_path;

    for (const Parser::ModuleManifest *candidate : manifests) {
        by_path.emplace(candidate->path, candidate);

        if (candidate->name == entry_module) {
            manifest = candidate;
        }
    }

    if (manifest == nullptr) {
        return true;
    }

    // a framework row's program is its manifest's one framework target
    const Parser::ModuleTarget *target = Parser::framework_target_of(*manifest);

    if (target == nullptr) {
        return true;
    }

    std::vector<Compiler::FrameworkInterfaceMember> members;

    for (const Parser::ModuleManifest *candidate : manifests) {
        if (candidate->framework != manifest->name) {
            continue;
        }

        Compiler::FrameworkInterfaceMember member{ bundle.modules.find_module_ptr(candidate->name), candidate, {} };

        for (const std::filesystem::path &dependency : Parser::module_contribution_for(*candidate, active_targets).depends) {
            if (const auto found = by_path.find(dependency); found != by_path.end()) {
                member.dependencies.push_back(found->second);
            }
        }

        if (member.module != nullptr) {
            members.push_back(std::move(member));
        }
    }

    if (!privacy.has_value()) {
        privacy.emplace(bundle);
    }

    std::string error;

    if (!Compiler::plan_framework_interface(
        *privacy,
        *manifest,
        *target,
        output,
        members,
        manifests,
        out,
        error
    )) {
        diagnostics.render_untyped("Interface Not Written", error);
        return false;
    }

    return true;
}

bool Compiler::framework_interface_is_there(const CodegenTarget &row, const std::filesystem::path &output, const std::string &name)
{
    if (!row.is_framework()) {
        return true;
    }

    return Compiler::framework_interface_is_written(output, name);
}

int Compiler::main_abi(const DriverOptions &driver, const AST::DiagnosticRenderer &diagnostics)
{
    if (driver.sources.size() != 3 || driver.sources[0] != "diff") {
        diagnostics.render_untyped("Usage", "'abi' compares two interfaces of a framework: echoc abi diff <old.ecoi> <new.ecoi>");
        return 1;
    }

    std::string error;
    std::optional<Compiler::FrameworkInterfaceText> was = Compiler::read_framework_interface(driver.sources[1], error);
    std::optional<Compiler::FrameworkInterfaceText> now =
        was.has_value() ? Compiler::read_framework_interface(driver.sources[2], error) : std::nullopt;
    std::vector<Compiler::AbiChange> changes;

    if (!now.has_value() || !Compiler::diff_framework_interfaces(*was, *now, changes, error)) {
        diagnostics.render_untyped("Not An Interface", error);
        return 1;
    }

    bool breaks = false;

    for (const Compiler::AbiChange &change : changes) {
        std::cout << (change.breaking ? "break   " : "change  ") << change.message << '\n';
        breaks = breaks || change.breaking;
    }

    if (changes.empty()) {
        std::cout << "no change a program can see\n";
    }

    return breaks ? 1 : 0;
}
