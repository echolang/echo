#include "Parser/ManifestPackage.h"

#include "AST/ASTFrameworkAvailability.h"
#include "Compiler/SettledPath.h"

#include <cstdlib>
#include <fmt/core.h>

#include <filesystem>
#include <string_view>
#include <system_error>

bool Parser::package_name_is_usable(const std::string &name)
{
    if (name.empty() || name.find('\\') != std::string::npos) {
        return false;
    }

    int components = 0;
    size_t start = 0;

    while (start <= name.size()) {
        const size_t slash = name.find('/', start);
        const size_t end = slash == std::string::npos ? name.size() : slash;
        const std::string_view part(name.data() + start, end - start);

        if (part.empty() || part == "." || part == "..") {
            return false;
        }

        components += 1;

        if (components > k_max_package_name_depth) {
            return false;
        }

        if (slash == std::string::npos) {
            break;
        }

        start = slash + 1;
    }

    return components >= 1;
}

void Parser::read_manifest_requires(
    const AST::AttributeValue &written,
    AST::AttributeReader &reader,
    std::vector<Parser::ModuleRequirement> &out_requirements
)
{
    for (const AST::AttributeValue *entry : AST::AttributeReader::each(written)) {
        if (!entry->has_tag() || !entry->is(AST::AttributeValueKind::t_record)) {
            reader.refuse(entry->span, "a requirement is '\"name\" { version:, source: git \"...\" | repository \"...\", rev: }', where source is optional.");
            continue;
        }

        if (!reader.record(*entry)) {
            continue;
        }

        const std::string name = entry->tag();

        if (!package_name_is_usable(name)) {
            reader.refuse(entry->tag_span, fmt::format(
                "'{}' is not a usable package name - it becomes a directory under 'vendor/', so "
                "each component must be a real segment (not '.', '..', empty, or a backslash).",
                name));
            continue;
        }

        bool duplicate = false;

        for (const Parser::ModuleRequirement &existing : out_requirements) {
            if (existing.name != name) {
                continue;
            }

            reader.refuse(entry->tag_span, fmt::format(
                "'{}' is required twice - two versions of one package cannot coexist.", name));
            duplicate = true;
            break;
        }

        if (duplicate) {
            continue;
        }

        const AST::AttributeValue *version = reader.require_field(*entry, "version");
        const AST::AttributeValue *source = reader.field(*entry, "source");
        reader.reject_unknown_fields(*entry, { "version", "source", "rev", "spi" });

        if (reader.has_refusals() || version == nullptr) {
            continue;
        }

        Parser::ModuleRequirement requirement;
        requirement.name = name;
        requirement.span = entry->span;

        if (std::optional<std::string> value = reader.string(*version)) {
            requirement.version = value.value();
        }

        // no source is the package manager's to answer, through the root's repositories
        Parser::RequirementSourceKind kind = Parser::RequirementSourceKind::t_none;
        static const std::vector<std::pair<std::string, Parser::RequirementSourceKind>> kinds = {
            { "git", Parser::RequirementSourceKind::t_git },
            { "repository", Parser::RequirementSourceKind::t_repository }
        };

        // a framework's interface carries no address: the SDK is wherever this machine keeps it
        if (source != nullptr && source->is(AST::AttributeValueKind::t_name) && source->text == "sdk") {
            requirement.source_kind = Parser::RequirementSourceKind::t_sdk;

            // the oldest image this program runs on, so a range a package manager reads means nothing here
            if (!AST::parse_framework_version(requirement.version)) {
                reader.refuse(version->span, fmt::format(
                    "'{}' is not a framework version: an 'sdk' requirement names the oldest image it "
                    "runs on, as up to three dot-separated numbers like '0.3'.",
                    requirement.version
                ));
            }
        }
        else if (source != nullptr && reader.tag(*source, kinds, "source", "git, repository, sdk", kind)) {
            requirement.source_kind = kind;

            if (std::optional<std::string> value = reader.string(*source)) {
                requirement.source = value.value();
            }
        }

        if (const AST::AttributeValue *spi = reader.field(*entry, "spi")) {
            if (std::optional<bool> value = reader.boolean(*spi)) {
                requirement.spi = value.value();
            }

            if (requirement.source_kind != Parser::RequirementSourceKind::t_sdk) {
                reader.refuse(spi->span,
                    "'spi' asks for a framework's system interface, and only an 'sdk' requirement reaches a "
                    "framework.");
            }
        }

        if (const AST::AttributeValue *rev = reader.field(*entry, "rev")) {
            if (std::optional<std::string> value = reader.string(*rev)) {
                requirement.rev = value.value();
            }
        }

        if (reader.has_refusals()) {
            continue;
        }

        out_requirements.push_back(std::move(requirement));
    }
}

std::optional<std::filesystem::path> Parser::manifest_for_requirement(
    const Parser::ModuleRequirement &requirement,
    const std::filesystem::path &package_dir
)
{
    if (requirement.source_kind == Parser::RequirementSourceKind::t_sdk) {
        const char *sdk = std::getenv("ECHO_SDK");
        const std::filesystem::path root = sdk != nullptr && *sdk != '\0' ? std::filesystem::path(sdk) : package_dir;
        return Parser::manifest_at(root / (requirement.name + ".ecoi"));
    }

    return Parser::manifest_at(package_dir / requirement.name);
}

std::filesystem::path Parser::resolve_package_dir(
    const std::filesystem::path &entry_directory,
    const std::filesystem::path &override_dir
)
{
    if (!override_dir.empty()) {
        return Compiler::canonical_or_absolute(override_dir);
    }

    if (entry_directory.empty()) {
        return {};
    }

    std::error_code ec;

    // standing inside `vendor/<name>`: the package dir is the ancestor named vendor, so
    // `cd vendor/libcurl && echoc test` and `cd vendor/echolang/libcurl && echoc test`
    // both still see the project's other packages. the walk is bounded by the same
    // depth a package name may have, and it stops at another `module.eco` so a project
    // that happens to sit under a directory named vendor is not treated as a package
    std::filesystem::path here = entry_directory;

    for (int depth = 0; depth < k_max_package_name_depth; depth++) {
        const std::filesystem::path parent = here.parent_path();

        if (parent.empty() || parent == here) {
            break;
        }

        if (parent.filename() == "vendor" && std::filesystem::is_directory(parent, ec)) {
            return Compiler::canonical_or_absolute(parent);
        }

        here = parent;

        if (std::filesystem::is_regular_file(here / "module.eco", ec)) {
            break;
        }
    }

    return Compiler::canonical_or_absolute(entry_directory / "vendor");
}
