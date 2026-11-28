#ifndef ASTLAWMODEL_H
#define ASTLAWMODEL_H

#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace AST
{
    class ComplexType;
    class FunctionDeclNode;

    // what a law reads a container as. declared on the type with `#[echoc::model:]`, never derived from
    // its body: the body is pointer code, and the model is the value it keeps
    enum class ContainerModel : uint8_t
    {
        t_none,

        // owns its elements and may grow: `array<T>`
        t_sequence,

        // owns exactly its type's length of them: `fixed_array<T, N>`
        t_fixed_sequence,

        // borrows elements another value owns, and a law only reads through it: `slice<T>`
        t_window,

        // a window and how far along it a `foreach` has stepped: `slice_iterator<T>`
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

    std::optional<ContainerModel> container_model_named(std::string_view name);
    std::optional<ModelOperation> model_operation_named(std::string_view name);

    // **the one reader of `#[echoc::model:]`.** an instantiation answers through its template
    ContainerModel container_model_of(const ComplexType *type);
    ModelOperation model_operation_of(const FunctionDeclNode *decl);

    // does this operation change the container it is called on
    bool model_operation_writes(ModelOperation operation);
};

#endif
