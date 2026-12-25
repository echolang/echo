#include "AST/ASTCast.h"

#include "AST/ASTAccess.h"
#include "AST/ASTArgumentFit.h"
#include "AST/ASTConformance.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTNode.h"
#include "AST/ASTNullability.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"

#include <fmt/core.h>
#include <cassert>

namespace AST
{
    CastLookup cast_plan_for(const ExprNode &from_expr, const ValueType &to)
    {
        const ValueType from = from_expr.result_type();

        // a never-returning operand (`die`) is a legal value: the conversion is unreachable, the
        // same standing a match arm and a `??` fallback already have. asked before is_undetermined_type
        // so an unresolved call stays pending and `die() as T` is not a finished refusal
        if (expression_never_returns(from_expr)) {
            return CastLookup::ok(CastKind::t_identity);
        }

        // echo, and a settled `: void` call, produce no value a consumer can read - so they are
        // not a cast operand. identity for `as void` is the arm below, reached only by a void-typed
        // expression that is not one of those
        if (expression_produces_no_value(from_expr)) {
            return CastLookup::refused(fmt::format(
                "{}, so there is nothing to read as a '{}'",
                no_value_reason(from_expr), to.get_type_desciption()
            ));
        }

        // a match or foreach binding is `unknown&` until its subject has a type
        if (!type_is_determined_for_fit(from) || is_undetermined_type(to)) {
            return CastLookup::pending();
        }

        if (to.is_void()) {
            if (from.is_void()) {
                return CastLookup::ok(CastKind::t_identity);
            }

            return CastLookup::refused(fmt::format(
                "'{}' cannot be read as a '{}'",
                from.get_type_desciption(), to.get_type_desciption()
            ));
        }

        if (ValueType::make_mutable(from) == ValueType::make_mutable(to)) {
            return CastLookup::ok(CastKind::t_identity);
        }

        // any written pointer-to-pointer, including a different pointee and the T&($p:$) promotion.
        // the existing Type(...) form already accepts these; unsafe is narrowing_promotes_raw_storage
        if (from.is_pointer() && to.is_pointer()) {
            return CastLookup::ok(CastKind::t_pointer);
        }

        // any written pointer <-> C function pointer. any pointee, any signature: the
        // signature is the programmer's promise, the same way a ptr reinterpret is.
        // AST::function_pointer_promotes_raw_storage is the question; this is the kind
        if (function_pointer_promotes_raw_storage(from, to)) {
            return CastLookup::ok(CastKind::t_function_pointer);
        }

        // a borrow is a pointer, so `const uint32& as uint16` missed the primitive arm and
        // refused. value_result_type peels T& and leaves ptr<T> alone — the same peel an
        // argument uses. a `$p as uint16` of a `ptr<uint32>` stays a refusal
        const ValueType from_value = value_result_type(from_expr, from);

        if (from_value.is_primitive() && to.is_primitive() && !from_value.is_void() && !to.is_void()) {
            return CastLookup::ok(CastKind::t_numeric);
        }

        // recast before optional wrap: `$s as Other?` would otherwise wrap a conversion
        // coerce_value cannot do (interface → interface has no vtable at the site)
        const ValueType recast_dest = to.is_wrapped_optional()
            ? ValueType::make_non_nullable(to)
            : to;

        // from_value, so `const Layer& as Dense` is the recast `Layer as Dense` is.
        // a `ptr<Layer>` stays a pointer: value_result_type peels T& and leaves ptr<T>
        if (recast_dest.is_interface() && (from_value.is_interface() || from_value.is_class())) {
            const std::string why = from_value.is_interface()
                ? interface_storage_refusal(recast_dest)
                : interface_erasure_refusal(from_value, recast_dest);

            if (!why.empty()) {
                return CastLookup::refused(why);
            }

            // a class that conforms is a widening: the vtable is known here. `$x as I?` of
            // that is an optional wrap of the widening. a class that does not still recasts,
            // so `bind<T : A>` can write `$x as B` and instantiate for a T that is not B
            if (from_value.is_class() && conforms_to(from_value, recast_dest)) {
                return CastLookup::ok(
                    to.is_wrapped_optional() ? CastKind::t_optional_wrap : CastKind::t_interface
                );
            }

            return CastLookup::ok(CastKind::t_interface_recast);
        }

        if (from_value.is_interface() && recast_dest.is_class()) {
            return CastLookup::ok(CastKind::t_interface_recast);
        }

        // tagged T? and flag-nullable C? are one wrap. arrival_wraps_optional stays the
        // tagged-pair question argument_fit / coerce_value ask; a class handle has no pair.
        // from_value, so `const C& as C?` is the wrap `C as C?` is
        if (to.is_nullable() && !from_value.is_nullable()) {
            if (to.is_wrapped_optional()) {
                return CastLookup::ok(CastKind::t_optional_wrap);
            }

            const ValueType inner = ValueType::make_non_nullable(to);
            if (from_value == inner || is_implicitly_convertible(from_value, inner)) {
                return CastLookup::ok(CastKind::t_optional_wrap);
            }
        }

        // the same peel CallResolver uses at an argument. a second copy of it is the
        // recurring bug: `$cb as Window` on a const Buffer& has to agree with span($cb)
        if (FunctionDeclNode *decl = implicit_conversion_for(from, &from_expr, to)) {
            return CastLookup::ok(CastKind::t_declared, decl);
        }

        // the two operations that look like a cast and are not. named so the refusal points at the
        // spelling that actually unwraps / upgrades, rather than at a missing conversion
        if (!from.is_pointer() && from.is_nullable() && !to.is_nullable()) {
            return CastLookup::refused(fmt::format(
                "'{}' does not narrow through 'as' - unwrap it with guard, ?? or ?->",
                from.get_type_desciption()
            ));
        }

        if (from.is_weak() && !to.is_weak()) {
            return CastLookup::refused(fmt::format(
                "'{}' does not become a '{}' through 'as' - write 'strong(...)'",
                from.get_type_desciption(), to.get_type_desciption()
            ));
        }

        return CastLookup::refused(fmt::format(
            "'{}' cannot be read as a '{}'",
            from.get_type_desciption(), to.get_type_desciption()
        ));
    }

    ExprNode *emit_declared_conversion(
        NodeCollection &nodes,
        ExprNode *arg,
        FunctionDeclNode *conversion,
        const ValueType &destination,
        const TokenReference &at
    )
    {
        assert(conversion != nullptr && "emit_declared_conversion needs the declaration");
        assert(arg != nullptr && "emit_declared_conversion needs the operand");

        // inbound is a static of the destination: no receiver, one by-value argument.
        // implicit_conversion_for already peeled a T& source; the argument is a value
        // edge and PointerAdjuster inserts the deref. no second fit. an optional layout declares
        // no conversion, so one found for a tagged `T?` is the payload's; the caller wraps it
        if (!conversion->has_receiver()) {
            auto &conversion_call = nodes.emplace_back<FunctionCallExprNode>(
                at,
                std::vector<ExprNode *>{ arg }
            );

            const ValueType owner = destination.is_wrapped_optional()
                ? destination.optional_payload()
                : destination;

            conversion_call.decl = conversion;
            conversion_call.static_owner = implicit_conversion_target(owner);
            conversion_call.settlement = CallSettlement::t_settled;
            conversion_call.is_conversion = true;

            return &conversion_call;
        }

        // outbound: the conversion's `$this` is a borrow, so the receiver is addressed -
        // **unless the argument already is one**. AST::receiver_for_member_call owns that
        // rule for every synthesized member call
        auto &conversion_call = nodes.emplace_back<FunctionCallExprNode>(
            at,
            std::vector<ExprNode *>{ receiver_for_member_call(nodes, arg) }
        );

        conversion_call.decl = conversion;
        conversion_call.settlement = CallSettlement::t_settled;
        conversion_call.is_conversion = true;

        return &conversion_call;
    }
};
