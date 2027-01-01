#include "Compiler/ViewLifetimes.h"

#include "AST/ASTBorrowQuestions.h"
#include "AST/ASTBundle.h"
#include "AST/ASTDiagnosticRenderer.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTModule.h"
#include "AST/ASTRegion.h"
#include "AST/ASTSourceToken.h"
#include "AST/FunctionDeclNode.h"
#include "Compiler/JobCount.h"

#include <fmt/core.h>

#include <cstdlib>
#include <cstring>
#include <iostream>

namespace
{
    // a body somebody wrote and this run analysed, in a module that is checked
    bool is_read(const AST::FunctionDeclNode &fn, const AST::Module &module, bool supplied_too)
    {
        const AST::Module *owner = fn.declared_in.module != nullptr ? fn.declared_in.module : &module;

        return fn.body != nullptr && !fn.is_generic() && !fn.is_law_or_proof() && !AST::is_specification(&fn)
            && !fn.is_implicitly_generated && !AST::body_is_dormant(fn) && (!owner->compiler_supplied || supplied_too);
    }

    // what a walk is asked of: a function's body, or a file's own statements
    struct ReadBody
    {
        const AST::Module *module;
        const AST::FunctionDeclNode *function = nullptr;
        const AST::NodeReferenceList *statements = nullptr;
    };

    // so many bodies are worth a thread
    constexpr size_t k_bodies_a_share = 64;

    std::vector<ReadBody> read_bodies(const AST::Bundle &bundle, bool supplied_too)
    {
        std::vector<ReadBody> bodies;

        for (auto &module : bundle.modules) {
            for (const AST::FunctionDeclNode *fn : module->nodes.of_type<AST::FunctionDeclNode>()) {
                if (is_read(*fn, *module, supplied_too)) {
                    bodies.push_back({ .module = module.get(), .function = fn });
                }
            }

            if (module->compiler_supplied && !supplied_too) {
                continue;
            }

            for (const AST::File &file : module->files()) {
                if (file.root != nullptr) {
                    bodies.push_back({ .module = module.get(), .statements = &file.root->children });
                }
            }
        }

        return bodies;
    }
}

void Compiler::check_dangling_views(AST::Bundle &bundle)
{
    // the standard library's own are read where its authors ask for them
    const char *asked = std::getenv("ECO_VIEW_LIFETIMES");
    const bool supplied_too = asked != nullptr && std::strcmp(asked, "all") == 0;

    const std::vector<ReadBody> bodies = read_bodies(bundle, supplied_too);
    std::vector<std::optional<AST::BorrowConflict>> conflicts(bodies.size());

    const AST::ContainerModels settled(bundle.collector.core_types, bundle.collector.type_registry);
    settled.settle(bundle);

    // every body is read on its own and nothing is written to the tree, so the shares run side by side, each with
    // the callees it read. the reports keep the order of the bodies
    Compiler::run_shares(bodies.size(), Compiler::share_count(bodies.size(), k_bodies_a_share), [&](size_t, size_t first, size_t last) {
        const AST::ContainerModels models = settled;
        AST::BorrowQuestions questions(models);
        AST::LiveBorrows &borrows = questions.live_borrows(AST::BorrowReader::t_program);

        for (size_t i = first; i < last; i++) {
            conflicts[i] = bodies[i].function != nullptr
                ? borrows.dangling_view_in(*bodies[i].function)
                : borrows.dangling_view_in(*bodies[i].statements);
        }
    });

    for (size_t i = 0; i < bodies.size(); i++) {
        if (!conflicts[i].has_value()) {
            continue;
        }

        const AST::FunctionDeclNode *fn = bodies[i].function;
        const TokenReference *token = conflicts[i]->at != nullptr ? AST::source_token_of(*conflicts[i]->at) : nullptr;

        if (token == nullptr && fn != nullptr && fn->name_token.has_value()) {
            token = &fn->name_token.value();
        }

        if (token != nullptr) {
            bundle.collector.collect_issue<AST::Issue::DanglingView>(
                AST::CodeRef { bodies[i].module, token->make_slice() },
                conflicts[i]->what,
                conflicts[i]->of_temporary
            );
        }
    }
}

size_t Compiler::check_view_lifetimes(AST::Bundle &bundle, const AST::DiagnosticRenderer &renderer)
{
    const char *asked = std::getenv("ECO_VIEW_LIFETIMES");

    if (asked == nullptr || asked[0] == '\0') {
        return 0;
    }

    const bool supplied_too = std::strcmp(asked, "all") == 0;

    const AST::ContainerModels models(bundle.collector.core_types, bundle.collector.type_registry);
    AST::BorrowQuestions questions(models);
    AST::LiveBorrows &borrows = questions.live_borrows(AST::BorrowReader::t_program);
    size_t found = 0;

    for (auto &module : bundle.modules) {
        for (AST::FunctionDeclNode *fn : module->nodes.of_type<AST::FunctionDeclNode>()) {
            if (!is_read(*fn, *module, supplied_too)) {
                continue;
            }

            const std::optional<AST::BorrowConflict> conflict = borrows.lifetime_conflict_in(*fn);

            if (!conflict.has_value()) {
                continue;
            }

            const TokenReference *token = conflict->at != nullptr ? AST::source_token_of(*conflict->at) : nullptr;

            if (token == nullptr && fn->name_token.has_value()) {
                token = &fn->name_token.value();
            }

            if (token == nullptr) {
                continue;
            }

            const AST::Issue::ViewOutlivesStorage issue(
                AST::CodeRef { module.get(), token->make_slice() },
                fmt::format("{} in '{}'", conflict->what, fn->func_name())
            );

            renderer.render_issue(issue);
            found++;
        }
    }

    std::cerr << fmt::format("{} view lifetime finding{}\n", found, found == 1 ? "" : "s");
    return found;
}
