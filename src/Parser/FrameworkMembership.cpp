#include "Parser/ManifestParser.h"

#include "AST/ASTIssue.h"
#include "Compiler/BuildLayout.h"

#include <fmt/core.h>

#include <algorithm>
#include <map>
#include <set>

const Parser::ModuleTarget *Parser::framework_target_of(const ModuleManifest &manifest)
{
    for (const ModuleTarget &target : manifest.targets) {
        if (target.kind == TargetKind::t_framework) {
            return &target;
        }
    }

    return nullptr;
}

bool Parser::settle_framework_membership(std::vector<ModuleManifest> &manifests, ManifestScratch &scratch)
{
    std::map<std::filesystem::path, ModuleManifest *> by_path;

    for (ModuleManifest &manifest : manifests) {
        manifest.framework.clear();
        manifest.framework_members.clear();
        manifest.framework_private = false;
        by_path.emplace(manifest.path, &manifest);
    }

    // what each image's own build compiles, and the frameworks its walk stopped at
    std::map<std::string, std::vector<ModuleManifest *>> claims;
    std::map<std::string, std::set<std::string>> reaches;

    for (ModuleManifest &root : manifests) {
        const ModuleTarget *target = framework_target_of(root);

        if (target == nullptr) {
            continue;
        }

        for (const ModuleTarget &other : root.targets) {
            if (other.kind == TargetKind::t_framework && &other != target) {
                scratch.report_at_line<AST::Issue::GenericError>(
                    root.path,
                    other.line,
                    fmt::format(
                        "'{}' declares the frameworks '{}' and '{}', and a module is one image: a program "
                        "linking it could not say which one defines its functions.",
                        root.name, target->name, other.name
                    )
                );
                return false;
            }
        }

        root.framework = root.name;

        // the target's scope of the root, file scope of the rest
        const ActiveTargets active = { { root.name, { target->name } } };
        std::vector<std::filesystem::path> pending;
        Parser::append_active_depends(root, active, pending);

        std::vector<ModuleManifest *> &claimed = claims[root.name];
        std::set<std::string> &reached = reaches[root.name];

        while (!pending.empty()) {
            const std::filesystem::path next = pending.back();
            pending.pop_back();

            const auto found = by_path.find(next);

            if (found == by_path.end() || found->second == &root || Compiler::is_compiler_supplied_module(*found->second)) {
                continue;
            }

            ModuleManifest &member = *found->second;

            if (framework_target_of(member) != nullptr) {
                reached.insert(member.name);
                continue;
            }

            if (std::find(claimed.begin(), claimed.end(), &member) == claimed.end()) {
                claimed.push_back(&member);
                Parser::append_active_depends(member, {}, pending);
            }
        }
    }

    // every framework reached through another, so a module of a framework below is that framework's
    for (auto &[name, reached] : reaches) {
        std::vector<std::string> pending(reached.begin(), reached.end());

        while (!pending.empty()) {
            const auto below = reaches.find(pending.back());
            pending.pop_back();

            if (below == reaches.end()) {
                continue;
            }

            for (const std::string &further : below->second) {
                if (further != name && reached.insert(further).second) {
                    pending.push_back(further);
                }
            }
        }
    }

    for (ModuleManifest &root : manifests) {
        const auto claimed = claims.find(root.name);

        if (claimed == claims.end()) {
            continue;
        }

        const std::set<std::string> &below = reaches[root.name];

        for (ModuleManifest *member : claimed->second) {
            const bool owned_below = std::any_of(below.begin(), below.end(), [&](const std::string &other) {
                const auto found = claims.find(other);
                return found != claims.end()
                    && std::find(found->second.begin(), found->second.end(), member) != found->second.end();
            });

            if (owned_below) {
                continue;
            }

            if (!member->framework.empty()) {
                scratch.report_at_line<AST::Issue::GenericError>(
                    member->path,
                    1,
                    fmt::format(
                        "'{}' is compiled into both the framework '{}' and the framework '{}', and a module "
                        "is one image: a program linking both could not say which one its functions are. "
                        "Have one framework reach it through the other.",
                        member->name, member->framework, root.name
                    )
                );
                return false;
            }

            member->framework = root.name;
        }
    }

    std::map<std::string, ModuleManifest *> roots;

    for (ModuleManifest &manifest : manifests) {
        if (manifest.framework == manifest.name) {
            roots.emplace(manifest.name, &manifest);
        }
    }

    for (const ModuleManifest &manifest : manifests) {
        if (const auto root = roots.find(manifest.framework); root != roots.end()) {
            root->second->framework_members.push_back(manifest.name);
        }
    }

    // members only the framework names: each has to be a member. the root is what a program links
    for (auto &[name, root] : roots) {
        const ModuleTarget *target = framework_target_of(*root);

        for (const std::string &hidden : target->private_members) {
            ModuleManifest *member = nullptr;

            for (ModuleManifest &manifest : manifests) {
                if (manifest.name == hidden && manifest.framework == name) {
                    member = &manifest;
                }
            }

            if (member == nullptr || member == root) {
                scratch.report_at_line<AST::Issue::GenericError>(
                    root->path,
                    target->line,
                    member == root
                        ? fmt::format(
                            "'{}' lists itself as private, and the root of a framework is what a program "
                            "links and names it by.", name
                        )
                        : fmt::format(
                            "'{}' lists '{}' as private, and '{}' is not one of its member modules.",
                            name, hidden, hidden
                        )
                );
                return false;
            }

            member->framework_private = true;
        }
    }

    return true;
}
