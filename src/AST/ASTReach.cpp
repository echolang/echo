#include "AST/ASTReach.h"

#include "AST/ASTDeclarationOrigin.h"
#include "AST/ASTModule.h"
#include "AST/ASTSymbol.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"

#include <algorithm>

namespace
{
    // a type argument names types inside types (`map<string, array<lib::Row>>`), and every one of them
    // brings its operations. the bound keeps a self-referential layout from walking forever
    constexpr int k_type_depth_limit = 16;
}

const AST::Module *AST::module_of(const ComplexType *type)
{
    if (type == nullptr) {
        return nullptr;
    }

    return type->template_or_self()->declared_in.module;
}

AST::Reach AST::Reach::everything()
{
    Reach reach;
    reach._everything = true;
    return reach;
}

AST::Reach AST::Reach::of(const Module *module)
{
    // an empty Module::reach reaches every module, so filtering would only cost
    if (module == nullptr || module->reach.empty()) {
        return everything();
    }

    Reach reach;
    reach._home = module;
    return reach;
}

AST::Reach AST::Reach::of_token(const TokenReference &token)
{
    return of(origin_of(token).module);
}

AST::Reach AST::Reach::of_type(const ComplexType *type)
{
    const Module *home = module_of(type);

    if (home == nullptr) {
        return everything();
    }

    Reach reach = of(home);

    if (reach._everything) {
        return reach;
    }

    reach._instance = true;
    reach.add_complex(*type, 0);
    return reach;
}

AST::Reach AST::Reach::of_body(const FunctionDeclNode *body, const Module *fallback)
{
    // a closure written in a body is that body's, unless it was cloned into an instance - then it
    // carries the instance's arguments itself
    while (body != nullptr && body->is_closure && body->template_ref == nullptr
        && body->enclosing_function != nullptr) {
        body = body->enclosing_function;
    }

    if (body == nullptr) {
        return of(fallback);
    }

    const Module *home = body->declared_in.module != nullptr ? body->declared_in.module : fallback;
    const bool instantiated_owner = body->owner_type != nullptr && !body->owner_type->instantiation_args.empty();

    if (body->template_ref == nullptr && !instantiated_owner) {
        return of(home);
    }

    Reach reach = of(home);

    if (reach._everything) {
        return reach;
    }

    reach._instance = true;

    if (body->template_ref != nullptr) {
        reach.add_module(body->template_ref->declared_in.module);
    }

    for (const ValueType &argument : body->instantiation_args) {
        reach.add_type(argument, 0);
    }

    if (instantiated_owner) {
        reach.add_complex(*body->owner_type, 0);
    }

    return reach;
}

AST::Reach AST::Reach::joined(const Reach &other) const
{
    if (_everything || other._everything) {
        return everything();
    }

    Reach reach = *this;
    reach._instance = _instance || other._instance;
    reach.add_module(other._home);

    for (const Module *module : other._extra) {
        reach.add_module(module);
    }

    return reach;
}

void AST::Reach::add_module(const Module *module)
{
    if (module == nullptr || module == _home) {
        return;
    }

    if (_home == nullptr) {
        _home = module;
        return;
    }

    if (std::find(_extra.begin(), _extra.end(), module) == _extra.end()) {
        _extra.push_back(module);
    }
}

// a type brings its own module and every type argument's
void AST::Reach::add_complex(const ComplexType &type, int depth)
{
    add_module(module_of(&type));

    for (const ValueType &argument : type.instantiation_args) {
        add_type(argument, depth + 1);
    }
}

void AST::Reach::add_type(const ValueType &type, int depth)
{
    if (depth > k_type_depth_limit) {
        return;
    }

    if (type.is_pointer()) {
        add_type(type.pointee(), depth + 1);
        return;
    }

    if (type.is_weak()) {
        add_type(type.weak_target(), depth + 1);
        return;
    }

    if (type.is_inline_array()) {
        add_type(type.array_element(), depth + 1);
        return;
    }

    if (type.is_simd()) {
        add_type(type.simd_element(), depth + 1);
        return;
    }

    if (type.has_signature()) {
        add_type(type.signature().return_type, depth + 1);

        for (const ValueType &parameter : type.signature().parameter_types) {
            add_type(parameter, depth + 1);
        }

        return;
    }

    if (!type.has_complex_type()) {
        return;
    }

    if (type.is_wrapped_optional()) {
        add_type(type.optional_payload(), depth + 1);
        return;
    }

    add_complex(*type.get_complex_type(), depth);
}

bool AST::Reach::admits_module(const Module *declared) const
{
    if (_everything || declared == nullptr) {
        return true;
    }

    if (_home != nullptr && _home->reaches(*declared)) {
        return true;
    }

    return std::any_of(_extra.begin(), _extra.end(), [declared](const Module *from) {
        return from->reaches(*declared);
    });
}

bool AST::Reach::admits(const FunctionDeclNode &decl) const
{
    if (admits_module(decl.declared_in.module)) {
        return true;
    }

    // an extension supplies its type's operations to generic code wherever that type is seen
    return _instance && decl.extension_of != nullptr && admits_module(module_of(decl.extension_of));
}

bool AST::Reach::admits(const Symbol &symbol) const
{
    return admits_module(symbol.declaring_module());
}

std::vector<AST::FunctionDeclNode *> AST::Reach::members_seen(std::vector<FunctionDeclNode *> members) const
{
    if (_everything) {
        return members;
    }

    std::erase_if(members, [this](const FunctionDeclNode *decl) {
        return decl != nullptr && decl->extension_of != nullptr && !admits(*decl);
    });
    return members;
}
