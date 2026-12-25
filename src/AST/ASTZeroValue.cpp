#include "AST/ASTZeroValue.h"

#include "AST/ASTCompleteness.h"
#include "AST/ASTCopy.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTHeldAddress.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/FunctionDeclNode.h"

#include <fmt/format.h>

#include <algorithm>
#include <vector>

namespace
{
    typedef std::vector<const AST::ComplexType *> Holding;

    std::optional<std::string> refusal_of(const AST::ValueType &type, Holding &holding);

    std::optional<std::string> refusal_of_enum(const AST::ValueType &type, const AST::ComplexType &ct, Holding &holding)
    {
        const std::vector<AST::ComplexType::EnumCase> &cases = ct.enum_cases();
        const auto zero = std::ranges::find_if(cases, [](const AST::ComplexType::EnumCase &entry) {
            return !entry.is_open_remainder && entry.discriminant == 0;
        });

        if (zero == cases.end()) {
            // the leftover of an open enum is whatever integer no case names
            if (ct.is_open_enum()) {
                return std::nullopt;
            }

            return fmt::format("no case of '{}' is 0", type.get_type_desciption());
        }

        if (zero->payload_field_count == 0) {
            return std::nullopt;
        }

        if (zero->is_indirect) {
            return fmt::format(
                "case '{}' of '{}' keeps its payload in a cell of its own, and zeroes hold none",
                zero->name, type.get_type_desciption()
            );
        }

        for (size_t i = 0; i < zero->payload_field_count; i++) {
            const size_t property = zero->first_payload_property + i;

            if (auto refusal = refusal_of(ct.get_property_type(property), holding)) {
                return refusal;
            }
        }

        return std::nullopt;
    }

    std::optional<std::string> refusal_of(const AST::ValueType &type, Holding &holding)
    {
        if (type.is_nullable() || type.is_wrapped_optional() || type.is_unknown() || type.is_type_param()) {
            return std::nullopt;
        }

        if (type.is_inline_array()) {
            return type.bound_array_length() == 0 ? std::nullopt : refusal_of(type.array_element(), holding);
        }

        // one still being inferred names nothing yet
        if (type.is_pointer() && type.pointee().is_unknown()) {
            return std::nullopt;
        }

        if (type.is_pointer()) {
            return fmt::format("a '{}' always names a value, and zeroes name none", type.get_type_desciption());
        }

        if (type.is_class() || type.is_interface()) {
            return fmt::format("a '{}' always holds an object, and zeroes hold none", type.get_type_desciption());
        }

        if (type.is_callable() || type.is_c_function()) {
            return fmt::format("a '{}' always has code to call, and zeroes have none", type.get_type_desciption());
        }

        if (!type.has_complex_type()) {
            return std::nullopt;
        }

        const AST::ComplexType *ct = type.get_complex_type();

        // a layout that holds itself is refused where it is declared
        if (ct == nullptr || std::ranges::find(holding, ct) != holding.end()) {
            return std::nullopt;
        }

        holding.push_back(ct);
        std::optional<std::string> refusal;

        if (ct->kind == AST::ComplexTypeKind::t_enum) {
            refusal = refusal_of_enum(type, *ct, holding);
        }
        else if (ct->kind == AST::ComplexTypeKind::t_struct) {
            for (size_t i = 0; i < ct->property_count() && !refusal.has_value(); i++) {
                refusal = refusal_of(ct->get_property_type(i), holding);
            }
        }

        holding.pop_back();

        return refusal;
    }
}

std::optional<std::string> AST::zero_value_refusal(const AST::ValueType &type)
{
    Holding holding;

    return refusal_of(type, holding);
}

namespace
{
    bool zeroes_run_a_destructor(const AST::ValueType &type, Holding &holding)
    {
        if (type.is_nullable() || type.is_wrapped_optional()) {
            return false;
        }

        if (type.is_inline_array()) {
            return zeroes_run_a_destructor(type.array_element(), holding);
        }

        const AST::ComplexType *ct = type.has_complex_type() && !type.is_class() ? type.get_complex_type() : nullptr;

        if (ct == nullptr || std::ranges::find(holding, ct) != holding.end()) {
            return false;
        }

        if (AST::find_destructor(ct) != nullptr && !AST::RunningCode::is_supplied_type(*ct)) {
            return true;
        }

        holding.push_back(ct);
        bool found = false;

        // a payload that is not there is no end either, and asking for it stops a program too many
        for (size_t i = 0; i < ct->property_count() && !found; i++) {
            found = zeroes_run_a_destructor(ct->get_property_type(i), holding);
        }

        holding.pop_back();
        return found;
    }
}

bool AST::static_stops_in_flight(const AST::ValueType &type)
{
    Holding holding;

    return zero_value_refusal(type).has_value() || zeroes_run_a_destructor(type, holding);
}

std::optional<std::string> AST::plain_refusal(const AST::ValueType &type)
{
    if (type.is_unknown() || type.is_type_param()) {
        return std::nullopt;
    }

    if (holds_an_address(type)) {
        return fmt::format("a '{}' holds the address of storage", type.get_type_desciption());
    }

    if (type.is_nullable() || type.is_wrapped_optional()) {
        return fmt::format("a '{}' says whether it holds a value", type.get_type_desciption());
    }

    if (type.is_inline_array()) {
        return type.bound_array_length() == 0 ? std::nullopt : plain_refusal(type.array_element());
    }

    if (type.is_simd()) {
        return plain_refusal(type.simd_element());
    }

    if (type.is_primitive()) {
        if (type.is_integer_type() || type.is_floating_type()) {
            return std::nullopt;
        }

        // a `bool` is loaded as one bit, which is defined only for a byte that was stored as one
        return fmt::format("a '{}' is one of its own values and nothing else", type.get_type_desciption());
    }

    const ComplexType *ct = type.has_complex_type() ? type.get_complex_type() : nullptr;

    if (ct != nullptr && ct->kind == ComplexTypeKind::t_enum) {
        if (ct->template_or_self()->is_open_enum() && !ct->template_or_self()->has_payload_case()) {
            return std::nullopt;
        }

        return fmt::format("'{}' is one of its cases and nothing else", type.get_type_desciption());
    }

    // a law's carrier stands for every type, those that are not plain included
    if (ct == nullptr || ct->kind != ComplexTypeKind::t_struct || ct->law_carrier_of != nullptr) {
        return fmt::format("a '{}' is more than its bytes", type.get_type_desciption());
    }

    // a layout that holds itself is refused where it is declared, and has no end to walk
    if (layout_cycle_refusal(type).has_value()) {
        return std::nullopt;
    }

    if (needs_destruction(type) || classify_copy(type) != CopyKind::t_bytes) {
        return fmt::format("a '{}' owns something", type.get_type_desciption());
    }

    for (size_t i = 0; i < ct->property_count(); i++) {
        if (auto refusal = plain_refusal(ct->get_property_type(i))) {
            return refusal;
        }
    }

    return std::nullopt;
}

const AST::FunctionDeclNode *AST::invariant_any_bytes_break(const AST::ValueType &type)
{
    if (type.is_inline_array()) {
        return invariant_any_bytes_break(type.array_element());
    }

    if (!type.is_struct() || type.get_complex_type() == nullptr || layout_cycle_refusal(type).has_value()) {
        return nullptr;
    }

    const ComplexType *ct = type.get_complex_type();

    // a template's invariant holds at each of its types, minted there or not
    if (const std::vector<FunctionDeclNode *> laws = type_invariants(*ct->template_or_self()); !laws.empty()) {
        return laws.front();
    }

    for (size_t i = 0; i < ct->property_count(); i++) {
        if (const FunctionDeclNode *law = invariant_any_bytes_break(ct->get_property_type(i))) {
            return law;
        }
    }

    return nullptr;
}

bool AST::storage_is_plain(const AST::ValueType &type)
{
    if (type.is_nullable() || type.is_const()) {
        return false;
    }

    if (type.is_inline_array()) {
        return storage_is_plain(type.array_element());
    }

    if (type.is_simd()) {
        return storage_is_plain(type.simd_element());
    }

    if (type.is_primitive()) {
        return type.is_integer_type() || type.is_floating_type();
    }

    if (!type.is_struct() || type.get_complex_type() == nullptr) {
        return false;
    }

    const ComplexType *ct = type.get_complex_type();
    const ComplexType *declared = ct->template_or_self();

    // a law's carrier has no field to say what it promises: it stands for every type
    if (ct->kind != ComplexTypeKind::t_struct || ct->is_optional || ct->law_carrier_of != nullptr) {
        return false;
    }

    // a template's invariant holds at each of its types, minted there or not
    if (!type_invariants(*declared).empty() || RunningCode::is_supplied_type(*ct)) {
        return false;
    }

    // a layout that holds itself is refused where it is declared, and has no end to walk
    if (needs_destruction(type) || layout_cycle_refusal(type).has_value() || classify_copy(type) != CopyKind::t_bytes) {
        return false;
    }

    for (size_t i = 0; i < ct->property_count(); i++) {
        if (!storage_is_plain(ct->get_property_type(i))) {
            return false;
        }
    }

    return true;
}

bool AST::holds_an_address(const AST::ValueType &type)
{
    return holds_any_address(type, k_reads_any_address);
}
