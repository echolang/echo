#ifndef ASTCFUNCTION_H
#define ASTCFUNCTION_H

#pragma once

#include "AST/ASTValueType.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace AST
{
    class Bundle;
    class CoreTypes;
    class ExprNode;
    class Collector;
    class FunctionDeclNode;
    class FunctionRefExprNode;
    class Reach;

    // **why may this signature not be a C function pointer?** nullopt when it may.
    //
    // asked once, by AST::TypeChecker, of every `extern function<R(P...)>` that appears on a
    // declaration - rather than at each of the several places a type is bound. one sweep is
    // what keeps a parameter, a return, a local and a property refused by the same sentence.
    //
    // primitives, `ptr<T>`, another C function pointer, and `void` as a return are allowed.
    // everything else is a shape echoc and clang would lower differently, or two words C has
    // no declaration for
    std::optional<std::string> c_function_signature_refusal(
        const CallableSignature &signature,
        const CoreTypes &core
    );

    // **why may this type not appear on a declaration, given it may hide an `extern function<...>`?**
    // nullopt when every C function pointer it contains is legal.
    //
    // asked of the type as a whole, including layout properties and statics, with a seen-set so a
    // recursive `S { S& $next }` does not loop. a walk that descended through pointers, weaks,
    // signatures and instantiation *arguments* and then stopped would miss a property of
    // `Handler<Point>` whose type was `extern function<Point(Point)>`.
    //
    // skips the types in `clean`. a walk that answers nullopt adds every type it reached, so one
    // caller asking of many declarations walks each type once
    std::optional<std::string> c_function_type_refusal(
        const ValueType &type,
        const CoreTypes &core,
        std::unordered_set<const ComplexType *> &clean
    );

    // **are these one C type?** Echo's `const` on a by-value parameter is a local write-protect
    // and is not part of C's convention, so `extern function<int32(const int32)>` and
    // `extern function<int32(int32)>` convert. the one comparison bind_function_ref_to and
    // is_implicitly_convertible both ask
    bool c_function_signatures_match(const CallableSignature &a, const CallableSignature &b);

    // Echo's `const` on a by-value parameter is a local write-protect, not C's.
    // two signatures that differ only by that bit (or by nullability on an
    // address) are one C type. the fingerprint and signatures_match both ask
    // this so they cannot disagree
    CallableSignature c_abi_erased(const CallableSignature &signature);

    // **why may this declaration's address not be taken?** nullopt when it may.
    //
    // reads implicit_arg_count(), is_generic() and function_emission_kind rather than
    // re-deriving any. asked once, by AST::TypeChecker of a FunctionRefExprNode - the parser
    // mints the node and binds a unique candidate, it does not report this
    std::optional<std::string> c_function_ref_refusal(const FunctionDeclNode &decl);

    // **why may this function not be exported?** nullopt when it may.
    //
    // composed from c_function_ref_refusal (receiver, closure, generic, builtin, intrinsic) and
    // c_function_signature_refusal over the written C signature, plus four of its own: a
    // static method (`is_static_method()`), an extern (that is imported), `#[inline]`
    // (would turn it into t_odr_shared), and a synthesized declaration. composed reasons
    // are wrapped as "cannot be exported because …"
    // so an export is not diagnosed as an address-of. asked once by AST::check_exports
    std::optional<std::string> export_refusal(const FunctionDeclNode &decl, const CoreTypes &core);

    // leftover `#[export]`, duplicate names, reserved C names. TypeChecker asks once.
    // `exports_abi_tables` is CodegenTarget::exports_abi_tables()
    void check_exports(
        Collector &collector,
        Bundle &bundle,
        std::span<const char *const> reserved_entry,
        std::span<const char *const> reserved_runtime,
        std::string_view reserved_runtime_prefix,
        std::span<const char *const> reserved_wasm_crt,
        bool exports_abi_tables
    );

    // the overload set `&name` denotes, re-derived from the node rather than stored - a stored
    // set goes stale the moment the tree is cloned for an instantiation, the same rule
    // CallResolver::candidates_for follows. `reach` is the body's that holds the `&`, as a call there
    // is resolved: in an instance that is the type arguments' modules too
    std::vector<FunctionDeclNode *> function_ref_candidates(
        const FunctionRefExprNode &node,
        Collector &collector,
        const Reach &reach
    );

    // **gives `&name` the destination's signature.** a C function pointer or an Echo
    // callable. a unique name is already resolved by the parser; a callable destination
    // still has to flip `as_callable` on that node, or `spawn(&answer)` stays a C pointer.
    // the only writer of `decl` that consults a destination - the parser's unique-candidate
    // bind is the other writer, and it does not look at types
    //
    // CallResolver is the only asker that can type a direct call's argument. the parser
    // asks where the destination is already known
    bool bind_function_ref_to(ExprNode *expr, const ValueType &destination, Collector &collector, const Reach &reach);

    // binds a unique candidate, or the one its destination picks, once every declaration is known. a unique
    // one even when it cannot be addressed: TypeChecker reports the refusal against a chosen name
    void settle_function_ref(FunctionRefExprNode &ref, Collector &collector, const Reach &reach);

    // **what `&name` is at this destination.** a C function pointer sitting at a
    // callable destination is the Echo callable of the same signature; otherwise
    // `from`. scoring and inference both ask this, so neither has to know about
    // FunctionRefExprNode
    inline ValueType function_ref_as(const ValueType &from, const ValueType &destination)
    {
        const ValueType wanted = ValueType::make_mutable(ValueType::make_non_nullable(destination));

        if (!wanted.is_callable() || !from.is_c_function()) {
            return from;
        }

        return ValueType::make_callable(
            from.signature().return_type,
            from.signature().parameter_types
        );
    }

    // the function ref this expression is, under implicit casts, or null
    FunctionRefExprNode *function_ref_of(ExprNode *expr);
    const FunctionRefExprNode *function_ref_of(const ExprNode *expr);
};

#endif
