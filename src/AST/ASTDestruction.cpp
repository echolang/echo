#include "AST/ASTDestruction.h"

#include "AST/ASTCompleteness.h"
#include "AST/ASTCopy.h"
#include "AST/ASTCoreTypes.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTUnseenCode.h"
#include "AST/ExprNode.h"

#include <algorithm>
#include <vector>

namespace
{
    bool ends_in_written_code(const AST::ValueType &type, const AST::ComplexType *erased, std::vector<const AST::ComplexType *> &seen)
    {
        switch (type.get_kind()) {
            // a pointer owns nothing, and a weak handle the block alone
            case AST::ValueTypeKind::t_primitive:
            case AST::ValueTypeKind::t_simd:
            case AST::ValueTypeKind::t_const_value:
            case AST::ValueTypeKind::t_pointer:
            case AST::ValueTypeKind::t_c_function:
            case AST::ValueTypeKind::t_weak:
                return false;

            case AST::ValueTypeKind::t_inline_array:
                return ends_in_written_code(type.array_element(), erased, seen);

            case AST::ValueTypeKind::t_class:
            case AST::ValueTypeKind::t_struct:
            case AST::ValueTypeKind::t_enum:
                break;

            // what is behind one is not in its type
            case AST::ValueTypeKind::t_callable:
            case AST::ValueTypeKind::t_interface:
            case AST::ValueTypeKind::t_opaque:
            case AST::ValueTypeKind::t_unknown:
            case AST::ValueTypeKind::t_generic:
            case AST::ValueTypeKind::t_kind_class:
            case AST::ValueTypeKind::t_kind_extern_interface:
            case AST::ValueTypeKind::t_kind_plain:
                return true;
        }

        const AST::ComplexType *complex = type.get_complex_type();

        if (std::find(seen.begin(), seen.end(), complex) != seen.end()) {
            return false;
        }

        seen.push_back(complex);

        if (AST::is_unseen_type(*complex)) {
            return true;
        }

        // the library ends the elements it was made for, and `erased` an object it has no name of
        if (complex == erased || (AST::find_destructor(complex) != nullptr && !AST::RunningCode::is_supplied_type(*complex))) {
            return true;
        }

        for (const AST::ValueType &argument : complex->instantiation_args) {
            if (ends_in_written_code(argument, erased, seen)) {
                return true;
            }
        }

        for (size_t i = 0; i < complex->property_count(); i++) {
            if (ends_in_written_code(complex->get_property_type(i), erased, seen)) {
                return true;
            }
        }

        return false;
    }
}

bool AST::value_is_unowned(const AST::ExprNode &expr)
{
    // a cast the compiler wrote changes the type and never whose value it is
    const ExprNode *read = strip_implicit_casts(&expr);

    return read != nullptr
        && storage_of(*read) == StorageClass::t_materializable
        && !read_reaches_storage(*read)
        && needs_destruction(read->result_type());
}

namespace
{
    bool holds_an_owner(const AST::ComplexType &layout);

    // needs_destruction of a type whose layout is known to have no cycle, and so of all it stores by value
    bool owes_an_end(const AST::ValueType &type)
    {
        // a callable owes exactly one release: its captured environment. answered before the leaf below and
        // *without* looking at what it captured, for the same reason a class is - the signature is the type,
        // so two callables of one type may capture different things, and only the value knows which. a
        // non-capturing one carries a null environment and the release is a no-op on it
        if (type.is_callable()) {
            return true;
        }

        // a weak reference owes one weak release. it does **not** own its object - that is the whole point of
        // it - but it does own the block's readability, which is a real obligation with a real count behind it
        //
        // it has to be answered here, ahead of the leaf below: a weak has no ComplexType of its own, so it
        // would otherwise fall out as "owns nothing" and a `weak<T>` field would leak its block forever. and
        // it is answered *without* descending into the class it names, for the reason the class arm below
        // gives - which is also what keeps `class Node { weak<Node> $prev; }` from recursing
        if (type.is_weak()) {
            return true;
        }

        // `T[N]` owns whatever T owns, N times. asked ahead of the leaf: an inline array has no
        // ComplexType, so it would otherwise fall out as "owns nothing" and a `string[2]` field
        // would leak both strings
        if (type.is_inline_array()) {
            return type.bound_array_length() != uint64_t{0} && owes_an_end(type.array_element());
        }

        if (type.is_simd()) {
            return false;
        }

        // a primitive owns its own bytes and nothing else. a pointer and a borrow own nothing at all -
        // see the header, this is the leaf of the whole recursion
        if (!type.has_complex_type()) {
            return false;
        }

        // a reference always owes a release, whatever the payload turns out to hold. answered before the
        // property walk below, which is what stops a self-referential class recursing forever
        if (type.is_class()) {
            return true;
        }

        // an interface *value* is a retained class handle, so it owes a release for the same reason a
        // class does and without looking inside for the same reason: the type does not say which object
        // is behind it. beside the class arm rather than after the property walk, because an interface has
        // no properties at all - asking that walk would answer a confident, wrong "owns nothing"
        if (type.is_interface()) {
            return true;
        }

        const AST::ComplexType *ct = type.get_complex_type();

        // a struct that contains an owner is itself an owner
        return AST::find_destructor(ct) != nullptr || holds_an_owner(*ct);
    }

    bool holds_an_owner(const AST::ComplexType &layout)
    {
        // an indirect case owns a heap cell even when its fields are ints, and walking those fields
        // as inline storage would recurse through a recursive enum forever
        if (layout.has_indirect_case()) {
            return true;
        }

        for (size_t i = 0; i < layout.property_count(); i++) {
            if (owes_an_end(layout.get_property_type(i))) {
                return true;
            }
        }

        return false;
    }
}

bool AST::needs_destruction(const AST::ValueType &type)
{
    // a layout cycle has no size, so it has no teardown either. AST::layout_cycle_refusal is the
    // sentence; TypeChecker reports it. answering here without walking is what stops
    // `struct Node { Node? $next; }` recursing through the interned optional into Node again
    return !has_layout_cycle(type) && owes_an_end(type);
}

bool AST::moves_an_owner(const AST::ValueType &type)
{
    return AST::needs_destruction(type) || AST::classify_copy(type) != CopyKind::t_bytes;
}

bool AST::end_may_run_written_code(const AST::ValueType &type, const AST::CoreTypes &core)
{
    std::vector<const ComplexType *> seen;
    return ends_in_written_code(type, core.declared_template(CoreTypeKind::t_erased), seen);
}

bool AST::needs_deinit(const AST::ComplexType *ct)
{
    if (ct == nullptr) {
        return false;
    }

    return AST::find_destructor(ct) != nullptr || AST::properties_need_destruction(ct);
}

bool AST::properties_need_destruction(const AST::ComplexType *ct)
{
    if (ct == nullptr) {
        return false;
    }

    // asked of the *instantiation's* properties rather than the template's: `Box<Buffer>` needs
    // destruction where `Box<int32>` does not, and only the instantiation's layout has the substituted
    // property types. terminates on a class-typed property, which answers true without descending
    //
    // an indirect case owns a heap cell even when its fields are ints, and walking those fields
    // as inline storage would recurse through a recursive enum forever
    if (ct->has_indirect_case()) {
        return true;
    }

    for (size_t i = 0; i < ct->property_count(); i++) {
        if (AST::needs_destruction(ct->get_property_type(i))) {
            return true;
        }
    }

    return false;
}
