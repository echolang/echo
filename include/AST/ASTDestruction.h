#ifndef ASTDESTRUCTION_H
#define ASTDESTRUCTION_H

#pragma once

#include "AST/ASTValueType.h"

namespace AST
{
    class CoreTypes;
    class ExprNode;

    // does a value of this type have to be destroyed when its owner goes out of scope?
    // true if the type declares a destructor, or any property needs one. a class and a
    // `weak<T>` always answer true (a release / a weak-count drop). a pointer is not an
    // owner. a layout cycle answers false so this walk does not recurse while TypeChecker
    // still reports. not cached: `Box<Buffer>` and `Box<int32>` share one template
    bool needs_destruction(const ValueType &type);

    // a value two places may not both hold
    bool moves_an_owner(const ValueType &type);

    // may ending a value of this type run code the program wrote: a destructor of its own, however deep, or what
    // an object, a closure or an interface nobody can look into brings. such a value ends out of a local, after
    // the place it was in holds the new one
    bool end_may_run_written_code(const ValueType &type, const CoreTypes &core);

    // **does nobody end what this read hands over?** a computed owner: its reader takes it or ends it. false
    // where storage behind the read owns it, so keeping it is a copy. every form that reads an owner asks
    bool value_is_unowned(const ExprNode &expr);

    // does a value of this layout owe a teardown (a class handle owes a release and asks later)?
    // ensure_deinit is the one function that tears the value down
    bool needs_deinit(const ComplexType *type);

    // does that teardown have to reach inside, or is a declared destructor the whole of it?
    // reaching inside has to happen in a body the type owns: a `private` property refuses any other
    bool properties_need_destruction(const ComplexType *type);
};

#endif
