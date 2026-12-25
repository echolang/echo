#include "AST/ASTUnseenCode.h"

#include "AST/ASTBundle.h"
#include "AST/ASTFunctionEmission.h"
#include "AST/ASTModule.h"
#include "AST/ASTReach.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"

#include <algorithm>
#include <set>
#include <string>

bool AST::body_is_the_images(const AST::FunctionDeclNode &decl)
{
    const Module *module = decl.declared_in.module;

    // a closure is part of the body it is written in
    return module != nullptr && module->in_framework() && !decl.is_closure
        && function_emission_kind(&decl) == FunctionEmission::t_module_local;
}

bool AST::is_unseen_type(const AST::ComplexType &type)
{
    const Module *module = AST::module_of(&type);
    return module != nullptr && module->code_unseen;
}

std::vector<const AST::Module *> AST::unseen_modules(const AST::Bundle &bundle)
{
    std::vector<const Module *> found;

    for (const auto &module : bundle.modules) {
        if (module->code_unseen) {
            found.push_back(module.get());
        }
    }

    return found;
}

bool AST::may_name(const std::vector<const AST::Module *> &unseen, const AST::ComplexType &interface)
{
    const Module *home = AST::module_of(&interface);

    return std::any_of(unseen.begin(), unseen.end(), [&](const Module *module) {
        return home == nullptr || module->reaches(*home);
    });
}

AST::UnseenCode::UnseenCode(AST::Bundle &bundle)
{
    std::set<std::string> checked;

    for (const auto &module : bundle.modules) {
        if (module->checks_laws) {
            checked.insert(module->framework);
        }
    }

    for (const auto &module : bundle.modules) {
        if (!module->in_framework() || checked.contains(module->framework)) {
            continue;
        }

        module->code_unseen = true;
        _modules.push_back(module.get());
    }

    // an instance's node may sit in another module than its declaration
    for (const auto &module : bundle.modules) {
        for (FunctionDeclNode *decl : module->nodes.of_type<FunctionDeclNode>()) {
            if (decl != nullptr && body_is_the_images(*decl) && decl->declared_in.module->code_unseen) {
                _taken.emplace_back(decl, decl->body);
                decl->body = nullptr;
                decl->body_unseen = true;
            }
        }
    }
}

AST::UnseenCode::~UnseenCode()
{
    for (const auto &[decl, body] : _taken) {
        decl->body = body;
        decl->body_unseen = false;
    }

    for (Module *module : _modules) {
        module->code_unseen = false;
    }
}
