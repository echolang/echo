#ifndef ASTREACH_H
#define ASTREACH_H

#pragma once

#include "Token.h"

#include <vector>

namespace AST
{
    class ComplexType;
    class FunctionDeclNode;
    class Module;
    class Symbol;
    class ValueType;

    // **which modules a lookup may answer from.** a declaration outside it is no candidate - filtered
    // before an overload set or a namespace walk decides anything, so a module the asker cannot reach
    // neither hides nor competes. that is what makes a module's object a function of the modules it
    // reaches and nothing else, which is what its cache key folds.
    //
    // a body reaches what its module reaches (AST::Module::reach). an instance reaches what its
    // template's module reaches **and** what each type argument's module reaches: a type brings its
    // own operations, so `map<lib::Key, V>` finds lib's `hash::of` and nobody else's. an `extension`
    // member is also seen by an instance whenever its extended type's module is
    class Reach
    {
    public:
        // every module: the language server, a law, a question nothing in the program asks
        static Reach everything();

        // what `module` reaches. a null module reaches everything
        static Reach of(const Module *module);

        // what the module of the file this token was read from reaches. a token the compiler minted
        // names no file and reaches everything - it is never what a name lookup is keyed on
        static Reach of_token(const TokenReference &token);

        // what a type's operations are found from: its own module and each type argument's, the way an
        // instance of it sees them. a type with no declaration (a primitive) reaches everything
        static Reach of_type(const ComplexType *type);

        // what a body reaches: a closure asks for its enclosing function's, an instance (or a body of an
        // instantiated type) for its template's and type arguments'. `fallback` answers for a null body,
        // which is a file root's code
        static Reach of_body(const FunctionDeclNode *body, const Module *fallback);

        // what this reach or `other` admits. a site that knows where it was written and which type it
        // asks about, but not its body, joins the two: Reach::of_body's answer for every shape it has
        Reach joined(const Reach &other) const;

        bool admits(const FunctionDeclNode &decl) const;
        bool admits(const Symbol &symbol) const;

        // a slot of an overload set: a null one is kept, as every lookup keeps it
        bool admits_candidate(const FunctionDeclNode *decl) const {
            return decl == nullptr || admits(*decl);
        }

        // a type's members as this reach sees them. its own are its module's, reachable wherever the
        // type is; what is dropped is an `extension` member from a module this reach does not admit
        std::vector<FunctionDeclNode *> members_seen(std::vector<FunctionDeclNode *> members) const;

        bool is_everything() const {
            return _everything;
        }

        // the reach of an instance (or of a type's operations), which also sees `extension` members
        bool is_instance() const {
            return _instance;
        }

    private:
        bool admits_module(const Module *declared) const;

        void add_type(const ValueType &type, int depth);
        void add_complex(const ComplexType &type, int depth);
        void add_module(const Module *module);

        bool _everything = false;
        bool _instance = false;

        // the asker's own module, inline so a plain module's reach allocates nothing, then what an
        // instance adds
        const Module *_home = nullptr;
        std::vector<const Module *> _extra;
    };

    // the module a type was declared in, through an instantiation's template. null for a layout the
    // compiler minted (a tagged optional) and for anything with no declaration
    const Module *module_of(const ComplexType *type);
};

#endif
