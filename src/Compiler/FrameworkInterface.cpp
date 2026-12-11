#include "Compiler/FrameworkInterface.h"

#include "AST/ASTFile.h"
#include "AST/ASTModule.h"
#include "AST/ASTObjectPrivacy.h"
#include "AST/FunctionDeclNode.h"
#include "Compiler/ArtifactFile.h"
#include "Compiler/BuildLayout.h"
#include "Compiler/Install.h"
#include "Compiler/SettledPath.h"
#include "Parser/ManifestParser.h"
#include "Token.h"

#include <fmt/core.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>

namespace
{
    // one body left out: the bytes from `{` to `}`, and what stands there instead
    struct Elision
    {
        size_t begin;
        size_t end;
        bool needs_braces;
    };

    // `;` where a function's body was, `{}` for constructor / destructor / `init`. the newlines follow,
    // so nothing after the body moves
    std::string elide(const std::string &text, std::vector<Elision> elisions)
    {
        std::sort(elisions.begin(), elisions.end(), [](const Elision &a, const Elision &b) {
            return a.begin < b.begin;
        });

        std::string out;
        size_t at = 0;

        for (const Elision &elision : elisions) {
            // a body inside a body already left out
            if (elision.begin < at) {
                continue;
            }

            out.append(text, at, elision.begin - at);
            out += elision.needs_braces ? "{}" : ";";
            const size_t newlines = static_cast<size_t>(std::count(
                text.begin() + static_cast<std::ptrdiff_t>(elision.begin),
                text.begin() + static_cast<std::ptrdiff_t>(elision.end) + 1,
                '\n'
            ));
            out.append(newlines, '\n');
            at = elision.end + 1;
        }

        out.append(text, at, std::string::npos);
        return out;
    }

    // a `"` literal: `\{` keeps a `{$` in the value from opening a hole
    std::string quoted(const std::string &value)
    {
        std::string out = "\"";

        for (char c : value) {
            if (c == '"' || c == '\\' || c == '{') {
                out += '\\';
            }

            out += c;
        }

        return out + "\"";
    }
};

namespace
{
    // where a member's interface goes inside `<name>.ecoi/`: the root at the top, every other member
    // in a directory named for it
    std::filesystem::path placed_dir_of(const Parser::ModuleManifest &member, const Parser::ModuleManifest &root)
    {
        return member.name == root.name ? std::filesystem::path() : std::filesystem::path(member.name);
    }

    // one member's sources with object-private bodies left out, into `out`, paths as placed
    bool plan_member_sources(
        const AST::ObjectPrivacy &privacy,
        const Compiler::FrameworkInterfaceMember &member,
        const std::filesystem::path &placed_dir,
        const std::string &framework,
        Compiler::FrameworkInterface &out,
        std::vector<std::filesystem::path> &sources,
        std::string &error
    )
    {
        AST::Module &module = *member.module;
        std::map<const AST::File *, std::vector<Elision>> by_file;

        // the text this build parsed, so every token's position lands in it
        for (AST::File &each : module.files()) {
            if (!each.content.has_value()) {
                error = fmt::format("'{}' has no source to write the interface of '{}' from", each.get_path().string(), framework);
                return false;
            }

            by_file[&each];
        }

        for (const AST::PrivateBody &body : privacy.private_bodies(module)) {
            const AST::FunctionDeclNode *fn = body.fn;
            const std::optional<std::pair<size_t, size_t>> &span = body.span;

            if (fn->is_closure || !span.has_value()) {
                continue;
            }

            const TokenCollection &tokens = fn->body->token_brace->get_collection_ref();
            const Token &open = tokens.tokens[span->first];
            const Token &close = tokens.tokens[span->second];

            if (open.file == nullptr || open.file != close.file || by_file.count(open.file) == 0) {
                continue;
            }

            const std::optional<size_t> begin = open.file->offset_of(open.line, open.char_offset);
            const std::optional<size_t> end = open.file->offset_of(close.line, close.char_offset);
            const std::string &text = *open.file->content;

            if (!begin || !end || text[*begin] != '{' || text[*end] != '}') {
                error = fmt::format(
                    "a body of '{}' is not where its braces were parsed, so the interface of '{}' cannot be written",
                    open.file->get_path().string(), framework
                );
                return false;
            }

            by_file[open.file].push_back(Elision{ *begin, *end, fn->is_constructor() || fn->is_destructor() || fn->is_init() });
        }

        // by path, so identical sources write identical bytes whatever order the files were allocated in
        std::map<std::filesystem::path, std::string> by_path;

        for (const auto &[file, elisions] : by_file) {
            // a consumer refuses a dependency's source outside its own directory; the file would land
            // outside the interface
            if (!Compiler::path_is_inside(file->get_path(), member.manifest->directory)) {
                error = fmt::format(
                    "'{}' is outside '{}', the directory of '{}', so the interface of '{}' cannot ship it",
                    file->get_path().string(), member.manifest->directory.string(), module.name, framework
                );
                return false;
            }

            by_path.emplace(file->get_path().lexically_relative(member.manifest->directory), elide(*file->content, elisions));
        }

        for (auto &[relative, text] : by_path) {
            out.files.emplace_back(placed_dir / relative, std::move(text));
            sources.push_back(relative);
        }

        return true;
    }
};

std::filesystem::path Compiler::framework_interface_directory(const std::filesystem::path &image, const std::string &name)
{
    return image.parent_path() / (name + ".ecoi");
}

bool Compiler::framework_interface_is_written(const std::filesystem::path &image, const std::string &name)
{
    const std::filesystem::path directory = framework_interface_directory(image, name);
    std::error_code ec;
    return std::filesystem::is_regular_file(directory / "module.eco", ec)
        && std::filesystem::is_regular_file(directory / image.filename(), ec);
}

bool Compiler::plan_framework_interface(
    const AST::ObjectPrivacy &privacy,
    const Parser::ModuleManifest &root,
    const Parser::ModuleTarget &target,
    const std::filesystem::path &image,
    const std::vector<FrameworkInterfaceMember> &members,
    const std::vector<const Parser::ModuleManifest *> &manifests,
    FrameworkInterface &out,
    std::string &error
)
{
    out.directory = framework_interface_directory(image, target.name);
    out.image = image;
    out.files.clear();

    for (const FrameworkInterfaceMember &member : members) {
        const Parser::ModuleManifest &manifest = *member.manifest;
        const std::filesystem::path placed_dir = placed_dir_of(manifest, root);
        std::vector<std::filesystem::path> sources;

        if (!plan_member_sources(privacy, member, placed_dir, target.name, out, sources, error)) {
            return false;
        }

        std::string text = fmt::format(
            "// the interface of the framework '{}', written by its build. do not edit: build the framework again\n"
            "#[module: {}]\n",
            target.name, quoted(manifest.name)
        );

        if (!manifest.version.empty() || manifest.name == root.name) {
            text += fmt::format("#[version: {}]\n", quoted(manifest.version));
        }

        for (const std::filesystem::path &source : sources) {
            text += fmt::format("#[sources: {}]\n", quoted(source.generic_string()));
        }

        std::set<std::string> required;

        for (const Parser::ModuleManifest *dependency : member.dependencies) {
            if (Compiler::is_compiler_supplied_module(*dependency)) {
                continue;
            }

            // a member of another framework is that framework's to provide
            if (!dependency->framework.empty() && dependency->framework != root.name) {
                const auto provider = std::find_if(manifests.begin(), manifests.end(), [&](const Parser::ModuleManifest *each) {
                    return each->name == dependency->framework;
                });
                dependency = provider != manifests.end() ? *provider : dependency;
            }

            // one framework reaching another reaches it through the SDK, as a program does
            if (const Parser::ModuleTarget *other = Parser::framework_target_of(*dependency); other != nullptr && dependency->name != root.name) {
                if (required.insert(other->name).second) {
                    text += fmt::format(
                        "#[requires: {} {{ version: {}, source: sdk }}]\n", quoted(other->name), quoted(dependency->version)
                    );
                }
                continue;
            }

            if (dependency->framework != root.name) {
                error = fmt::format(
                    "'{}' depends on '{}', which is neither part of the framework '{}' nor a framework of its own",
                    manifest.name, dependency->name, target.name
                );
                return false;
            }

            const std::filesystem::path relative =
                (std::filesystem::path("/") / placed_dir_of(*dependency, root)).lexically_relative(std::filesystem::path("/") / placed_dir);
            text += fmt::format("#[depends: {}]\n", quoted(relative.generic_string()));
        }

        if (manifest.name == root.name) {
            text += fmt::format("#[target: framework {{ name: {}, abi: {}", quoted(target.name), target.abi);

            if (!target.install_dir.empty()) {
                text += fmt::format(", install_dir: {}", quoted(target.install_dir));
            }

            if (!target.private_members.empty()) {
                std::string listed;

                for (const std::string &hidden : target.private_members) {
                    listed += (listed.empty() ? "" : ", ") + quoted(hidden);
                }

                text += fmt::format(", private: [{}]", listed);
            }

            text += " }]\n";
            text += fmt::format("#[interface: {}]\n", quoted(image.filename().string()));
        }
        else {
            text += "#[interface: member]\n";
        }

        out.files.emplace_back(placed_dir / "module.eco", text);
    }

    return true;
}

bool Compiler::write_framework_interface(const FrameworkInterface &interface, std::string &error)
{
    std::error_code ec;

    for (const auto &[relative, text] : interface.files) {
        const std::filesystem::path path = interface.directory / relative;
        std::filesystem::create_directories(path.parent_path(), ec);

        if (!write_artifact_file(path, text)) {
            error = fmt::format("could not write '{}'", path.string());
            return false;
        }
    }

    // staged and renamed, so a program loading the image during a rebuild never reads half of one
    return install_binary(interface.image, interface.directory, interface.image.filename(), error);
}
