#ifndef ASTNAMESPACE_H
#define ASTNAMESPACE_H

#pragma once

#include "AST/ASTDeclarationSite.h"
#include "AST/ASTReach.h"
#include "AST/ASTSymbol.h"

#include <string>
#include <unordered_map>
#include <memory>
#include <vector>

#define ECO_NAMESPACE_SEPARATOR "::"

namespace AST
{
    class ComplexType;

    // a namespace, and for a lexical one the declaration scope of a `{ }` block.
    // `{ function helper() {} }` and `{ struct P {} }` land in the same place. unspellable:
    // keyed on the opening brace in `_lexical_children`, so `namespace x;` cannot merge into it
    class Namespace
    {
        friend class NamespaceManager;

    public:

        Namespace(const std::string &name) : _name(name), _display_name(name) {};
        ~Namespace() {};

        // disallow copy and move
        Namespace(const Namespace &) = delete;
        Namespace(Namespace &&) = delete;

        bool is_root() const {
            return _parent == nullptr;
        }

        // a block's declaration scope rather than something the user wrote
        bool is_lexical() const {
            return _is_lexical;
        }

        // a module's private test namespace - see NamespaceManager::retrieve_hidden. an outward walk
        // searches it as the frame just inside the root
        bool is_hidden() const {
            return _is_hidden;
        }

        // the unique name - the one a symbol is built from. `display_name()` is what a human reads;
        // the two differ only for a lexical namespace, so every reader has to say which it means
        std::string name() const {
            return _name;
        }

        std::string display_name() const {
            return _display_name;
        }

        // path segments from the root down, excluding the root itself. the segments a human reads, so
        // a lexical block contributes the enclosing function's name and a diagnostic says
        // `outer::helper(int32)`. deliberately *not* the mangling path - see mangling_segments
        std::vector<std::string> path_segments() const;

        // the segments a symbol name is built from. identical to path_segments for everything the user
        // wrote, and unique per block for a lexical namespace - two sibling blocks both display as
        // `outer` but must not mangle alike, or two helper bodies land in one llvm::Function
        std::vector<std::string> mangling_segments() const;

        // fully qualified path, root first ("a::b"), empty for the root namespace
        std::string full_name() const;

        const Namespace *parent() const {
            return _parent;
        }

        // the nearest namespace the user could have written - itself, unless it is lexical. a question
        // *about* a namespace, and not where a declaration goes: everything a block declares belongs to
        // the block, so nothing in the parser asks this on its way to publishing a name
        const Namespace *declaring_namespace() const;
        Namespace *declaring_namespace();

        void push_symbol(std::unique_ptr<Symbol> symbol);

        // the named child namespaces, sorted by name. a lexical (block-local) namespace lives in
        // `_lexical_children` and has no spelling. the language server's `ns::` completion is the reader
        std::vector<const Namespace *> named_children() const;

        // the types and constants declared directly here, sorted by name. functions live in
        // FunctionRegistry, keyed by namespace and name
        std::vector<const Symbol *> symbols() const;

        std::string debug_dump_symbols() const;

    private:
        // the one walk both segment views are: root-exclusive, parent-first, reversed. `display` picks
        // `_display_name` over `_name` *and* drops an empty one, which is the only difference between
        // the two and exactly where they are allowed to differ
        std::vector<std::string> segments(bool display) const;

        Namespace *_parent = nullptr;

        // `_name` is unique among its siblings and is what a symbol name is built from;
        // `_display_name` is what a human reads. the two differ only for a lexical namespace, whose
        // name carries a discriminator its display name does not
        std::string _name;
        std::string _display_name;
        bool _is_lexical = false;
        bool _is_hidden = false;

        std::unordered_map<std::string, std::unique_ptr<Namespace>> _children;

        // keyed by the block's opening brace, not by a name - which is what makes these unreachable
        // from any namespace path a user can write
        std::unordered_map<DeclarationSite, std::unique_ptr<Namespace>, DeclarationSiteHash> _lexical_children;

        // keyed by a name no source can spell - see NamespaceManager::retrieve_hidden
        std::unordered_map<std::string, std::unique_ptr<Namespace>> _hidden_children;

        std::unordered_map<std::string, std::unique_ptr<Symbol>> _symbols;
    };

    class NamespaceManager
    {
    public:
        NamespaceManager() : _root("") {};
        ~NamespaceManager() {};

        // returns the namespace for the given name, creating it if it doesn't exist
        Namespace &retrieve(const std::string &name);
        Namespace &retrieve(const std::vector<std::string> &parts);

        // **the one child-creation site**, which the two path forms above loop over. taking a parent
        // rather than a path from the root is what lets a *lexical* namespace have a child: a lexical
        // one is on no path from the root, so a member surface named by a path could not land under it -
        // it would silently create a writable namespace beside it instead
        Namespace &retrieve(Namespace &parent, const std::string &name);

        // the path form of the same, starting at `parent`. empty `parts` is `parent` itself, which is
        // what a bare `namespace;` asks for
        Namespace &retrieve(Namespace &parent, const std::vector<std::string> &parts);

        // the lexical namespace of the block whose opening brace is `site`, created on first ask.
        // create-or-reuse rather than create, because the declaration pass and the body pass both walk
        // the same braces and have to land on one object - the declaration site is what makes that
        // exact, the same way it reconciles a function declaration across those passes
        //
        // `display_name` is the enclosing function's name, which is what a diagnostic renders; the
        // namespace's own name gets a discriminator so two blocks of one function still mangle apart
        // `discriminator` is what keeps two blocks of one function apart in a mangled symbol, and it is
        // supplied rather than generated here because only the caller knows the *position* it is derived
        // from - see AST::Context::site_discriminator, which is the one producer
        Namespace &retrieve_lexical(
            Namespace &parent,
            const DeclarationSite &site,
            const std::string &display_name,
            const std::string &discriminator
        );

        // **a namespace the user did not write and cannot name, which is nonetheless not a block's.**
        // create-or-reuse by `name`, which is what a symbol is built from and must therefore be unique
        // among the parent's children of every kind; it displays as nothing, so a diagnostic names what
        // is declared in it exactly as if it sat in the parent.
        //
        // not lexical, deliberately: a lexical namespace *is* "inside a body", and a `namespace a;`
        // statement or an operator declaration is refused there. this one holds file-scope declarations
        Namespace &retrieve_hidden(Namespace &parent, const std::string &name);

        // returns the namespace for the given name, or nullptr if it doesn't exist
        const Namespace *get(const std::string &name) const;
        const Namespace *get(const std::vector<std::string> &parts) const;
        Namespace *get(const std::string &name);
        Namespace *get(const std::vector<std::string> &parts);

        // one child of `parent`, or null. does not mint - an imported prefix walks remaining
        // segments through this so `use std::math` then `math::nope` cannot create `math::nope`
        const Namespace *get(const Namespace &parent, const std::string &name) const;
        Namespace *get(Namespace &parent, const std::string &name);

        bool exists(const std::string &name) const;
        bool exists(const std::vector<std::string> &parts) const;

        // **the exact-namespace lookup**: `ns`'s own symbols and nothing else. what a *declaration*
        // site asks - "is this name already taken here" - and what an explicitly qualified
        // `geometry::Point` asks, where walking outward would silently answer with the root's `Point`
        Symbol *find_symbol(const std::string &fullname) const;
        Symbol *find_symbol(const std::string &symbol_name, const std::string &ns) const;
        Symbol *find_symbol(const std::string &symbol_name, const Namespace &ns) const;

        // the same slot, as an asker sees it: null when the module that declared it is out of `reach`.
        // what a qualified *use* asks; a declaration site asks the one above
        Symbol *find_symbol(const std::string &symbol_name, const Namespace &ns, const Reach &reach) const;

        // **the scoped lookup**: `from` outward to the root, innermost wins. what a *use* site asks,
        // and the exact mirror of FunctionRegistry::overloads - a name written unqualified means the
        // nearest declaration of it, and an inner namespace hides an outer one rather than extending
        // it. types had only the exact lookup above, so a `namespace app;` file could not name a
        // root type at all, and a nested type's body - which parses inside a namespace named after
        // its owner - could name no declared type whatsoever
        //
        // `private_root` is the asking file's private test namespace (AST::private_namespace_of), or
        // null. it is the frame just inside the root, as is a hidden namespace the walk passes.
        // a symbol out of `reach` is skipped before a frame answers, so it hides nothing
        Symbol *find_symbol_in_scope(
            const std::string &symbol_name,
            const Namespace &from,
            const Reach &reach,
            const Namespace *private_root = nullptr
        ) const;

        Namespace &root() { return _root; }

    private:
        Namespace _root;
    };

    // **the one owner of "which namespace holds a type's member surface"**: a child of the owner's own
    // namespace, named after the owner, created on first ask. Null for an anonymous owner - a closure
    // environment is the only one, and it has nothing to publish.
    //
    // a child of that *object* and never a path from the root, which is what lets a block-local type have
    // a surface at all: its namespace is lexical, so it is on no path a user can write.
    //
    // two things live in there and they have to live in the *same* place: a nested type's constructors and
    // methods, so `A::Inner(1)` resolves through the ordinary namespace path, and a struct's compile-time
    // constants, so `buffer::MAX` does too. That is what buys struct-level constants for no new expression
    // grammar at all - and it is why this is a function rather than the same three lines written twice
    Namespace *member_surface_namespace(NamespaceManager &namespaces, const ComplexType &owner);
};

#endif
