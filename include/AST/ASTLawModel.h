#ifndef ASTLAWMODEL_H
#define ASTLAWMODEL_H

#pragma once

#include <cstdint>
#include <unordered_map>

namespace AST
{
    class ComplexType;
    class CoreTypes;
    class FunctionDeclNode;
    class TypeRegistry;

    // what a law reads a container as: the `law::` interface its type conforms to, never its pointer-code body
    enum class ContainerModel : uint8_t
    {
        t_none,

        // owns its elements and may grow: `array<T> : law::sequence<T>`
        t_sequence,

        // owns exactly its type's length of them: `fixed_array<T, N> : law::fixed_sequence`
        t_fixed_sequence,

        // borrows elements another value owns, and a law only reads through it: `slice<T> : law::window<T>`
        t_window,

        // a window and how far along it a `foreach` has stepped: `slice_iterator<T> : law::cursor`
        t_cursor,
    };

    // what a method or operator of a modelled container is, as a value operation
    enum class ModelOperation : uint8_t
    {
        t_none,
        t_new,
        t_copy,
        t_count,
        t_empty,
        t_get,
        t_push,
        t_pop,
        t_sub,
        t_clear,

        // a cursor at the start of a container, stepped one along, the element it stepped past, and where
        t_iterate,
        t_advance,
        t_current,
        t_key,
    };

    // **the one owner of what a container and a call of it are to a law.** an operation is a `law::` or
    // `contract::` slot, a fixed shape (element / append operator, no-parameter / copy constructor), or a
    // method whose one statement hands its parameters to an operation
    class ContainerModels
    {
    public:
        ContainerModels(const CoreTypes &core, TypeRegistry &types) : _core(&core), _types(&types) {};

        // an instantiation answers through its template
        ContainerModel model_of(const ComplexType *type) const;

        ModelOperation operation_of(const FunctionDeclNode *decl) const;

        // the modelled container this is a method, constructor or own operator of; null otherwise. an
        // operation of none on a non-null owner is one the model does not read
        const ComplexType *modelled_owner(const FunctionDeclNode &decl) const;

    private:
        typedef std::unordered_map<const FunctionDeclNode *, ModelOperation> Operations;

        ModelOperation derive(const FunctionDeclNode &decl, const ComplexType &owner) const;
        const Operations &answered_slots(const ComplexType &owner) const;
        ModelOperation forwarded(const FunctionDeclNode &decl) const;

        const CoreTypes *_core;
        TypeRegistry *_types;

        // seeded with none before a derivation, so a forwarder that reaches itself ends
        mutable Operations _known;

        // keyed on the template: which requirement each of its methods answers, and what it is a model of
        mutable std::unordered_map<const ComplexType *, Operations> _slots;
        mutable std::unordered_map<const ComplexType *, ContainerModel> _models;
    };

    // does this operation change the container it is called on
    bool model_operation_writes(ModelOperation operation);
};

#endif
