#ifndef ASTZEROVALUE_H
#define ASTZEROVALUE_H

#pragma once

#include "AST/ASTValueType.h"

#include <optional>
#include <string>

namespace AST
{
    class FunctionDeclNode;

    // **is zero-filled storage of this type one of its values?** nullopt when it is, else why not:
    // an enum with no case at 0, a `T&`, a class handle, a closure and a C function pointer that may not
    // be `null`, and whatever holds one by value. a declaration with no initializer, a
    // field a constructor leaves alone and a static with none all hold zeroes, so each asks this.
    // a type parameter is not decided yet, and a `ptr<T>`, a dead `weak<T>` and an absent `T?` are values
    std::optional<std::string> zero_value_refusal(const ValueType &type);

    // **does a static of this type stop the program where its own initializer uses it?** its storage is zeroes by
    // then: no value of the type, or one a written destructor would end though nobody ever made it
    bool static_stops_in_flight(const ValueType &type);

    // **are any bytes of this type's size one of its values?** nullopt when they are, else why not. what the
    // constraint `plain` asks: integers, floats, an open enum with no payload, and the inline arrays, vectors
    // and structs of those that own nothing. an allow-list. a `bool` is none, being only ever written as 0 or 1
    // where the compiler reads it. a struct's invariant is no part of it: AST::invariant_any_bytes_break
    std::optional<std::string> plain_refusal(const ValueType &type);

    // the first invariant a plain type keeps at any depth, which bytes nobody checked may break. null for none
    const FunctionDeclNode *invariant_any_bytes_break(const ValueType &type);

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
