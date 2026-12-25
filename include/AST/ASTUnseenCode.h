#ifndef ASTUNSEENCODE_H
#define ASTUNSEENCODE_H

#pragma once

#include <utility>
#include <vector>

namespace AST
{
    class Bundle;
    class ComplexType;
    class FunctionDeclNode;
    class Module;
    class ScopeNode;

    // **does a framework's image hold the definition of this function**, whatever text stands where its body
    // would. an interface cuts it to `;`, or `{}` for a constructor and a destructor, and source beside the
    // image is only what this version of it says. a template, an `#[inline]` and what the compiler writes
    // are compiled into the program, so their bodies are the ones that run
    bool body_is_the_images(const FunctionDeclNode &decl);

    // was this type declared in a module whose code the running prover may not read
    bool is_unseen_type(const ComplexType &type);

    // the modules a run of laws may not read the code of, and whether one of them could name an interface
    std::vector<const Module *> unseen_modules(const Bundle &bundle);
    bool may_name(const std::vector<const Module *> &unseen, const ComplexType &interface);

    // **while one stands, a function a framework's image defines has no body**, so whoever reads bodies has
    // unknown code there with no question of its own. over every framework no checked module belongs to: one
    // checked together with the program is spoken of as built together with it. gives the bodies back after
    class UnseenCode
    {
    public:
        explicit UnseenCode(Bundle &bundle);
        ~UnseenCode();

        UnseenCode(const UnseenCode &) = delete;
        UnseenCode &operator=(const UnseenCode &) = delete;

    private:
        std::vector<std::pair<FunctionDeclNode *, ScopeNode *>> _taken;
        std::vector<Module *> _modules;
    };
};

#endif
