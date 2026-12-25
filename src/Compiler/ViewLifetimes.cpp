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

#include <fmt/core.h>

#include <cstdlib>
#include <cstring>
#include <iostream>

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
            const AST::Module *owner = fn->declared_in.module != nullptr ? fn->declared_in.module : module.get();

            if (fn->body == nullptr || fn->is_generic() || fn->is_law_or_proof() || AST::is_specification(fn)
                || fn->is_implicitly_generated || AST::body_is_dormant(*fn) || (owner->compiler_supplied && !supplied_too)) {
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
