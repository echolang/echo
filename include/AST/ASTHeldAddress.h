#ifndef ASTHELDADDRESS_H
#define ASTHELDADDRESS_H

#pragma once

#include "AST/ASTValueType.h"

#include <cstddef>
#include <cstdint>
#include <functional>

namespace AST
{
    class ContainerModels;

    // what a value holds that names storage outside its own bytes
    enum HeldAddress : uint16_t
    {
        // a `ptr<T>` or a `T&`
        k_held_pointer = 1 << 0,
        k_held_class = 1 << 1,
        k_held_weak = 1 << 2,
        k_held_interface = 1 << 3,
        k_held_callable = 1 << 4,
        k_held_c_function = 1 << 5,

        // a container that shows storage another value owns. asked only with the models at hand
        k_held_window = 1 << 6,

        // a type nobody can say this of yet: a type parameter, or one nothing decided
        k_held_unsettled = 1 << 7,

        // nested deeper than the reading follows
        k_held_too_deep = 1 << 8,
    };

    // whose raw words name storage the value owns, and so nothing outside it
    enum class OwnedWords
    {
        t_nobodys,

        // the standard library's
        t_supplied,

        // the standard library's, where the value has an end
        t_supplied_ended,

        // the standard library's, where the type has a destructor of its own
        t_supplied_destructor,

        // any type's with a destructor of its own
        t_destructor,

        // the last, or the standard library's where the value has an end
        t_ended,
    };

    // one question about what a value holds, as the ways the questions differ
    struct HeldAddressReading
    {
        // the HeldAddress kinds that are an answer
        unsigned counted = 0;

        OwnedWords owned = OwnedWords::t_nobodys;

        // an object's fields are read as the value's
        bool enters_class = false;

        // what a counted address names is read as well
        bool follows_pointee = false;

        // a `type_id` names nothing
        bool skips_identity = false;

        // the owner's `T&` and weak fields are its words too, and not its raw pointers alone
        bool owns_every_address = false;

        // the type the library declares inside an owner to look at its bytes is one of its words
        bool owns_nested_window = false;

        // the type arguments are read of every type, and not only where the fields say too little
        bool reads_every_argument = false;

        // how many steps are followed before the answer is `k_held_too_deep`, or zero for all
        size_t deepest = 0;
    };

    // **the questions, side by side.** what sets two of them apart is meant: change one here, and not where it is asked

    // AST::holds_an_address: bytes read as one name any storage
    inline constexpr HeldAddressReading k_reads_any_address {
        .counted = k_held_pointer | k_held_class | k_held_weak | k_held_interface | k_held_callable | k_held_c_function,
    };

    // AST::may_hold_an_address: may it name storage it does not own, an object's fields included
    inline constexpr HeldAddressReading k_reads_foreign_address {
        .counted = k_held_pointer | k_held_weak | k_held_interface | k_held_callable,
        .owned = OwnedWords::t_supplied_ended,
        .enters_class = true,
        .skips_identity = true,
        .owns_nested_window = true,
    };

    // AST::named_types: what those addresses name, a handle's object left out
    inline constexpr HeldAddressReading k_reads_named_types {
        .counted = k_held_pointer | k_held_unsettled,
        .owned = OwnedWords::t_ended,
        .follows_pointee = true,
        .skips_identity = true,
        .owns_nested_window = true,
    };

    // ArgumentStorage::held_types: the same with a program type's raw addresses among them
    inline constexpr HeldAddressReading k_reads_held_types {
        .counted = k_held_pointer | k_held_window | k_held_too_deep,
        .owned = OwnedWords::t_supplied_destructor,
        .follows_pointee = true,
        .reads_every_argument = true,
        .deepest = 8,
    };

    // ArgumentStorage::borrowed_types: and without those of a type with a destructor, which are how it owns them
    inline constexpr HeldAddressReading k_reads_borrowed_types {
        .counted = k_held_pointer | k_held_window | k_held_too_deep,
        .owned = OwnedWords::t_destructor,
        .follows_pointee = true,
        .reads_every_argument = true,
        .deepest = 8,
    };

    // AST::invariant_borrow: what an invariant may not read through
    inline constexpr HeldAddressReading k_reads_invariant_borrow {
        .counted = k_held_pointer | k_held_class | k_held_weak | k_held_interface | k_held_callable | k_held_c_function
            | k_held_window,
    };

    // a value a law reads as what it named where it was made
    inline constexpr HeldAddressReading k_reads_law_borrow {
        .counted = k_held_pointer | k_held_weak | k_held_window,
        .enters_class = true,
    };

    // the same to a program, which asks a weak handle whether its object is alive before it reads it
    inline constexpr HeldAddressReading k_reads_program_borrow {
        .counted = k_held_pointer | k_held_window,
        .owned = OwnedWords::t_supplied,
        .enters_class = true,
        .owns_every_address = true,
    };

    enum class HeldStep
    {
        t_go_on,

        // this one was seen: what it names is not read again
        t_known,
        t_stop,
    };

    typedef std::function<HeldStep(HeldAddress, const ValueType &named)> HeldAddressSink;

    // **what does a value of this type hold, at any depth, that names storage?** the one walk over it, field
    // by field and element by element. `models` says which container is a window; none reads each by its fields
    void visit_held_addresses(
        const ValueType &type,
        const HeldAddressReading &reading,
        const ContainerModels *models,
        const HeldAddressSink &sink
    );

    // is there one at all
    bool holds_any_address(const ValueType &type, const HeldAddressReading &reading, const ContainerModels *models = nullptr);
};

#endif
