#ifndef ASTZEROVALUE_H
#define ASTZEROVALUE_H

#pragma once

#include "AST/ASTValueType.h"

#include <optional>
#include <string>

namespace AST
{
    class ContainerModels;

    // **is zero-filled storage of this type one of its values?** nullopt when it is, else why not:
    // an enum with no case at 0, a `T&`, a class handle, a closure and a C function pointer that may not
    // be `null`, and whatever holds one by value. a declaration with no initializer, a
    // field a constructor leaves alone and a static with none all hold zeroes, so each asks this.
    // a type parameter is not decided yet, and a `ptr<T>`, a dead `weak<T>` and an absent `T?` are values
    std::optional<std::string> zero_value_refusal(const ValueType &type);

    // **does a static of this type stop the program where its own initializer uses it?** its storage is zeroes by
    // then: no value of the type, or one a written destructor would end though nobody ever made it
    bool static_stops_in_flight(const ValueType &type);

    // **is every byte pattern of this type's size one of its values?** nullopt when it is, else why not:
    // what zero_value_refusal says, an enum with no leftover, and a struct or container that promises
    // something of its fields. what a slot nothing filled holds, and what `mem::bit_cast` makes
    std::optional<std::string> raw_value_refusal(const ValueType &type, const ContainerModels &models);

    // **may any bytes be written over this storage, through an address of another type?** only where the
    // bytes are the whole of what the type says: an integer, a float, an inline array or a vector of
    // them, and a struct of them that owns nothing, declares no invariant and no `const` field, and is
    // not the standard library's own. an allow-list: whatever is not named here promises something
    bool storage_is_plain(const ValueType &type);

    // does a value of this type hold an address it can be followed through, at any depth: a pointer, a
    // borrow, a handle, a weak, a closure or a C function pointer. bytes read as one name any storage
    bool holds_an_address(const ValueType &type);
};

#endif
