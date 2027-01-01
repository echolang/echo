#ifndef ASTLAWMODEL_H
#define ASTLAWMODEL_H

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

namespace AST
{
    class Bundle;
    class ComplexType;
    class CoreTypes;
    class FunctionDeclNode;
    class TypeRegistry;
    class ValueType;

    // what a law reads a container as: the `law::` interface an `axiom` gives its type, never its pointer-code body
    enum class ContainerModel : uint8_t
    {
        t_none,

        // owns its elements and may grow: `axiom array<T> : law::sequence<T>`
        t_sequence,

        // owns exactly its type's length of them: `law::fixed_sequence<T>`
        t_fixed_sequence,

        // borrows elements another value owns, and a law only reads through it: `slice<T> : law::window<T>`
        t_window,

        // a window and how far along it a `foreach` has stepped: `slice_iterator<T> : law::cursor<T>`
        t_cursor,

        // bytes, read as a sequence of `uint8` whatever owns them: `string : law::owned_text`,
        // `string::view : law::text`, `str::text : law::text_builder`
        t_text,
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

        // text: two runs of bytes compared for equality and for order, the same bytes under the other
        // text type, two runs put together as a new value, and the same appended in place
        t_equals,
        t_less,
        t_identity,
        t_concat,
        t_append,

        // the whole value handed over, and nothing left behind
        t_take,

        // where a byte first stands at an offset or after it, the length where it does not
        t_first,

        // room for more elements: the same value, which is all a law reads
        t_reserve,
    };

    // **the one owner of what a container and a call of it are to a law.** an operation is a `law::` or
    // `contract::` slot, a fixed shape (element / append operator, no-parameter / copy constructor), or a
    // method whose one statement hands its parameters to an operation
    class ContainerModels
    {
    public:
        ContainerModels(const CoreTypes &core, TypeRegistry &types) : _core(&core), _types(&types) {};

        // what every modelled type of the program answers, found now. that reads the type registry, which only one
        // thread may: a copy made after this asks it nothing
        void settle(const Bundle &bundle) const;

        // an instantiation answers through its template
        ContainerModel model_of(const ComplexType *type) const;

        ModelOperation operation_of(const FunctionDeclNode *decl) const;

        // the modelled container this is a method, constructor or own operator of; null otherwise. an
        // operation of none on a non-null owner is one the model does not read
        const ComplexType *modelled_owner(const FunctionDeclNode &decl) const;

        // is this field of a modelled type its length: the `$size` of the view the string layout names
        bool is_length_field(const ComplexType *owner, const std::string &field) const;

        // is this the text that owns nothing, which the string layout names too
        bool is_text_view(const ComplexType *type) const;

    private:
        typedef std::unordered_map<const FunctionDeclNode *, ModelOperation> Operations;

        ModelOperation derive(const FunctionDeclNode &decl, const ComplexType &owner) const;
        const Operations &answered_slots(const ComplexType &owner) const;
        ModelOperation forwarded(const FunctionDeclNode &decl) const;

        const CoreTypes *_core;
        TypeRegistry *_types;

        // seeded with none before a derivation, so a forwarder that reaches itself ends
        mutable Operations _known;

        // keyed on the template: which requirement each of its methods answers
        mutable std::unordered_map<const ComplexType *, Operations> _slots;
    };

    // is this one of the `law::` interfaces an `axiom` may give a type
    bool is_container_model(const CoreTypes &core, const ValueType &interface);

    // does this operation change the container it is called on
    bool model_operation_writes(ModelOperation operation);
};

#endif
