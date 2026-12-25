#ifndef ASTCOMPLETENESS_H
#define ASTCOMPLETENESS_H

#pragma once

#include "AST/ASTValueType.h"

#include <optional>
#include <string>
#include <unordered_set>

namespace AST
{
    // **does a value of this type have a known size, alignment and copy?**
    //
    // three answers rather than a bool, for const_fold's reason: a not-yet must not read as a
    // refusal. collapsing pending into incomplete made `size_of<T>()` in a template name the
    // parameter as a type that will never have a layout, instead of waiting until T is bound
    //
    // asked of a ValueType, not a ComplexType, so `ptr<Handle>` is complete (one word) while
    // `Handle` is not. a caller that cares about a pointee asks about the pointee
    //
    // the sole owner of the size question. "the target is not in yet" is a different one -
    // AST::builtin_foldability's `t_needs_layout`, which size_of still asks when the DataLayout
    // has not arrived. AST::read_peels_pointer is the auto-deref question, which asks this of
    // the pointee; TypeChecker, size_of, classify_copy and pointer arithmetic read this rather
    // than re-deriving "is this an opaque type" at the use
    enum class TypeCompleteness
    {
        // a value of this type has a known size, alignment and copy
        t_complete,

        // named, and never will - `extern struct`
        t_incomplete,

        // unsubstituted type parameter, or anything still unknown
        t_pending,
    };

    TypeCompleteness type_completeness(const ValueType &type);

    // **why may this type not appear on a declaration?** nullopt when it may.
    //
    // a `ptr<Handle>` is a value; a `Handle` is not; a `Handle&` is a borrow of storage
    // Echo does not account for. asked once by AST::TypeChecker of every declaration, the same
    // sweep `c_function_type_refusal` already is - a local, a parameter, a return and a property
    // refused by the same sentence
    std::optional<std::string> incomplete_use_refusal(const ValueType &type);

    // **why may this pointer not be offset or indexed?** nullopt when it may.
    //
    // asked of the pointer type, about its pointee. `$p:$ + 1` and `$p:$[i]` both need a stride,
    // and the sentence is the same one
    std::optional<std::string> incomplete_stride_refusal(const ValueType &pointer);

    // **why may this type not appear on a declaration, given its layout contains itself?**
    // nullopt when it may.
    //
    // a struct field is stored inline, so `Node? $next` on `struct Node` is a Node inside a Node
    // and has no size. a class handle, a `ptr<Node>`, and an `indirect` enum case are one word
    // and break the cycle. asked by AST::TypeChecker of each TypeDeclNode property — a cycle is
    // a fact about the type's layout, and uses inherit that one diagnostic. type_completeness
    // does not answer this: a cycle is a type that will never have a size, and the
    // incomplete-type sentence would tell the reader to write `ptr<Node?>`
    std::optional<std::string> layout_cycle_refusal(const ValueType &type);

    // is there such a sentence. one walk answers for every type stored by value inside this one
    bool has_layout_cycle(const ValueType &type);

    // **can a value of this enum ever be made?** nullopt when it can. an enum every case of which needs a
    // value of the enum itself, through any number of types, has no first value. asked by AST::TypeChecker of
    // each enum's declaration. an optional, a pointer, a handle and a container may hold none, so each ends
    // such a circle. a type parameter counts as having a value
    std::optional<std::string> no_value_refusal(const ValueType &type);

    // **the first `T[N]` anywhere in this type that counts half the address space or more**, null when none
    // does. elements of no size would take no room, and every count of a sequence is taken to be below half,
    // as `regrow` keeps an `array<T>`'s. `clean` keeps the types already walked
    std::optional<ValueType> oversized_array_in(const ValueType &type, std::unordered_set<const ComplexType *> &clean);
};

#endif
