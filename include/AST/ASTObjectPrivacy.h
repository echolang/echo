#ifndef ASTOBJECTPRIVACY_H
#define ASTOBJECTPRIVACY_H

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

struct TokenCollection;

namespace AST
{
    class Bundle;
    class ComplexType;
    class File;
    class FunctionDeclNode;
    class Module;

    // an object-private function of a module, with its written body's brace span when it has one
    struct PrivateBody
    {
        FunctionDeclNode *fn;
        std::optional<std::pair<size_t, size_t>> span;
    };

    // **which bodies only their own module's object reads.** answered from tokens and declarations
    // alone, so it is known before any body is analysed - which is when both readers need it:
    // AST::mark_dormant_bodies (a reused module's private bodies are not walked) and
    // AST::interface_digest (a private body's tokens are not part of what a later module is keyed on).
    // the two must agree, which is why there is one owner, and every reader of the cut walks it through
    // private_bodies.
    //
    // built once per bundle, after the parse: the consumable set below is a fixpoint over every type
    class ObjectPrivacy
    {
    public:
        explicit ObjectPrivacy(const Bundle &bundle);

        // an allow-list. true only for a module-local symbol - no template, instance, synthesized or
        // `#[inline]` body, which another unit emits a copy of - with a written brace, whose body no
        // caller's analysis reads:
        //   - not a T& method: AST::borrow_result_of reads the callee, nor any other function answering a `T&`,
        //     which AST::hands_out_element reads
        //   - not `init { }`, nor a method of a type that has one: AST::derived_fields_of follows
        //     `$this->m()` from init into m, and the memberwise constructor is emitted by dependents
        //   - not a method of a consumable type: the caller reads receiver_consumed_paths
        //   - not a closure outside such a body: one in a parameter default is cloned into callers
        //   - not a body that may call `attr::of`: its table is the program's, defined by the entry
        //     unit from every call analysis met. any spelling needs an `of` token in the body, or in
        //     a `use` of the file that renamed it
        //   - not a body of a module that sees a shared body (a template, a default, `#[inline]`)
        //     that may: a call into it reaches `attr::of` through an instance only analysis mints
        // a new reader of a callee's body, or a new table a body asks the program for, owes an arm here
        bool body_is_object_private(const FunctionDeclNode &fn) const;

        // every object-private function of `module`, closures included. the one walk every reader of
        // the cut goes through
        std::vector<PrivateBody> private_bodies(const Module &module) const;

        // **may a method of this type leave `$this` partially moved**, which every caller then marks
        // moved (receiver_consumed_paths): a method of it spells `mv $this`. nothing else can - a move
        // a callee made reaches a caller only where the caller's receiver owns its value, so
        // `$this->bag->take()` and `$this->take()` inside a method are PartialMove refusals rather
        // than paths (OwnershipPass, the receiver_consumed_paths arm). the whole type rather than the
        // one method keeps a superset should that ever change for a sibling
        bool is_consumable(const ComplexType *type) const;

    private:
        // a body naming `attr::of` - by path, inside namespace `attr`, or through a `use` - the
        // seed of _sees_attr_in_shared_body. `hash::of` alone is not one
        bool may_call_attr_of(const FunctionDeclNode &fn) const;

        // written_body_span, memoized on the opening brace (tokens do not move once parsed)
        std::optional<std::pair<size_t, size_t>> span_of(const FunctionDeclNode &fn) const;

        mutable std::map<std::pair<const TokenCollection *, size_t>, std::optional<std::pair<size_t, size_t>>> _spans;

        std::unordered_set<const ComplexType *> _consumable;

        // files whose `use` statements mention `of`, so a body there may call `attr::of` by another name
        std::unordered_set<const File *> _files_importing_of;

        // files whose `use` or `namespace` statements mention `attr`
        std::unordered_set<const File *> _files_naming_attr;

        // modules reaching one that declares a shared body that may_call_attr_of. what a module
        // reaches is what its key folds, so the answer moves only with the key
        std::unordered_set<const Module *> _sees_attr_in_shared_body;
    };

    // the opening and closing brace of a written body, as indices into its token collection. empty
    // for a body with no written brace (an arrow body, a synthesized one)
    std::optional<std::pair<size_t, size_t>> written_body_span(const FunctionDeclNode &fn);

    // writes FunctionDeclNode::body_dormant on every object-private body of a module whose object the
    // driver reuses (Module::object_reused). called once, after the parse and before the semantic
    // passes, with the privacy the keys were digested under, so the two cannot disagree; a module not
    // reused keeps every body walked
    void mark_dormant_bodies(Bundle &bundle, const ObjectPrivacy &privacy);
};

#endif
