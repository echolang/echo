#ifndef ASTFRAMEWORK_H
#define ASTFRAMEWORK_H

#pragma once

#include <vector>

namespace AST
{
    class Collector;
    class ComplexType;
    class FunctionDeclNode;
    class Module;
    class ValueType;

    // **layout a later framework may shuffle.** a class without `#[frozen]`, reached through typeinfo
    // from a linked image. the framework's own build and `run` still know the layout (provided_by_image)
    bool is_resilient_class(const ComplexType &type);

    // **a framework enum without `#[frozen]`**: payload-free over a declared integer, so a later version
    // may add a case. a `match` outside the framework owes it an `else`
    bool is_resilient_enum(const ComplexType &type);

    // **layout a program linking the image cannot bake in**: an unfrozen framework struct, or an enum
    // with a payload or no declared integer, held by value or as a type argument. null when there is none
    const ComplexType *unpromised_layout_in(const ValueType &type);

    // **a body a program compiles in**: a generic instance or `#[inline]`. it is part of the framework's
    // surface, so it may name only promised layouts, public calls, and fields a later version keeps
    bool body_is_shipped(const FunctionDeclNode &fn);

    // **the shipped bodies of `module` a build checks**: a program linking the image (`linked_from_image`)
    // every one it is about to compile in; the framework's own build its public templates and public
    // `#[inline]`s. check_framework_shipped_bodies and check_framework_availability both walk these
    std::vector<FunctionDeclNode *> shipped_bodies_to_check(Module &module, bool linked_from_image);

    // a shipped body names only promised layouts, public calls, and fields a later version keeps
    void check_framework_shipped_bodies(Module &module, Collector &collector, bool linked_from_image);

    // **what a later version of this framework still has to keep.** public classes stay opaque (private
    // fields, a constructor, no public static, no shipped body); public structs and generics are
    // `#[frozen]`; a public enum is frozen or payload-free over a declared integer
    void check_framework_surface(Module &module, Collector &collector);

    // `#[spi]` on the function or on its type: the framework's system interface. only code built from
    // the framework's source names it
    bool is_spi(const FunctionDeclNode &fn);
};

#endif
