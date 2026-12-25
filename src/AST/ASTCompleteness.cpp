#include "AST/ASTCompleteness.h"

#include <fmt/format.h>

#include <algorithm>
#include <unordered_map>
#include <vector>

namespace AST
{
    TypeCompleteness type_completeness(const ValueType &type)
    {
        // a tagged optional is complete exactly when its payload is: you cannot lay out
        // `{ __has, __value }` over a type that has no size
        if (type.is_wrapped_optional()) {
            return type_completeness(type.optional_payload());
        }

        // `T[N]` is complete exactly when T is. asked before the pointer arm so a
        // `Handle[4]` is incomplete rather than "an array, therefore a value"
        if (type.is_inline_array()) {
            return type_completeness(type.array_element());
        }

        // a vector is complete exactly when N is bound and T is. a pending N is the
        // template; an unbound T is too
        if (type.is_simd()) {
            if (!type.bound_simd_length().has_value()) {
                return TypeCompleteness::t_pending;
            }

            return type_completeness(type.simd_element());
        }

        // a pointer (and a borrow) is one word, whatever it names. the pointee's completeness
        // is a different question, asked of the pointee
        if (type.is_pointer() || type.is_weak() || type.is_c_function() || type.is_callable()) {
            return TypeCompleteness::t_complete;
        }

        if (type.is_unknown() || type.is_type_param() || contains_type_param(type)) {
            return TypeCompleteness::t_pending;
        }

        if (type.is_opaque()) {
            return TypeCompleteness::t_incomplete;
        }

        return TypeCompleteness::t_complete;
    }

    std::optional<std::string> incomplete_use_refusal(const ValueType &type)
    {
        // a nullable pointer is a value of one word even when the pointee is incomplete -
        // that is the whole of `ptr<Handle>`. a borrow is not: `T&` is Echo-accounted
        // storage, and an incomplete type has none
        if (type.is_pointer()) {
            if (!type.is_nullable()
                && type_completeness(type.pointee()) == TypeCompleteness::t_incomplete) {
                const ValueType &pointee = type.pointee();
                return fmt::format(
                    "'{}' is an incomplete type, so it cannot be borrowed - a borrow names "
                    "storage Echo accounts for, and an incomplete type has none. Write "
                    "'ptr<{}>' for a C handle.",
                    pointee.get_type_desciption(), pointee.get_type_desciption()
                );
            }

            return std::nullopt;
        }

        if (type.is_inline_array()) {
            return incomplete_use_refusal(type.array_element());
        }

        if (type.is_simd()) {
            return incomplete_use_refusal(type.simd_element());
        }

        if (type.is_wrapped_optional()) {
            return incomplete_use_refusal(type.optional_payload());
        }

        if (type_completeness(type) != TypeCompleteness::t_incomplete) {
            return std::nullopt;
        }

        return fmt::format(
            "'{}' is an incomplete type, so a value of it cannot exist - name it only as "
            "'ptr<{}>'.",
            type.get_type_desciption(), type.get_type_desciption()
        );
    }

    std::optional<std::string> incomplete_stride_refusal(const ValueType &pointer)
    {
        if (!pointer.is_pointer()) {
            return std::nullopt;
        }

        if (type_completeness(pointer.pointee()) != TypeCompleteness::t_incomplete) {
            return std::nullopt;
        }

        return fmt::format(
            "cannot offset a pointer to incomplete type '{}' - the element size is not known",
            pointer.pointee().get_type_desciption()
        );
    }
};

namespace
{
    bool path_holds(const std::vector<AST::ValueType> &path, const AST::ComplexType *ct)
    {
        for (const AST::ValueType &step : path) {
            if (step.has_complex_type() && step.get_complex_type() == ct) {
                return true;
            }
        }

        return false;
    }

    const AST::ComplexType *layout_complex(const AST::ValueType &type)
    {
        if (type.is_inline_array()) {
            return layout_complex(type.array_element());
        }

        if (type.is_wrapped_optional()) {
            return layout_complex(type.optional_payload());
        }

        if (type.has_complex_type()) {
            return type.get_complex_type();
        }

        return nullptr;
    }

    AST::ValueType peel_wrappers(const AST::ValueType &type)
    {
        if (type.is_wrapped_optional()) {
            return peel_wrappers(type.optional_payload());
        }

        if (type.is_inline_array()) {
            return peel_wrappers(type.array_element());
        }

        return type;
    }

    std::string cycle_sentence(
        const std::vector<AST::ValueType> &path,
        const AST::ValueType &closing
    )
    {
        AST::ValueType named = peel_wrappers(closing);

        for (const AST::ValueType &step : path) {
            if (step.is_struct() || step.is_enum()) {
                named = step;
                break;
            }
        }

        if (named.is_enum()) {
            return fmt::format(
                "'{}' contains itself through '{}' - a case payload is stored inline, so a cycle "
                "has no size. Write 'indirect case' for a heap payload.",
                named.get_type_desciption(),
                closing.get_type_desciption()
            );
        }

        return fmt::format(
            "'{}' contains itself through '{}' - a struct field is stored inline, so a cycle "
            "has no size. Use a class, or 'ptr<{}>'.",
            named.get_type_desciption(),
            closing.get_type_desciption(),
            named.get_type_desciption()
        );
    }

    std::optional<std::string> walk_layout(
        const AST::ValueType &type,
        std::vector<AST::ValueType> &path
    )
    {
        // T itself has no layout until it is bound. Rec<T> is a named layout and is walked
        if (type.is_unknown() || type.is_type_param()) {
            return std::nullopt;
        }

        // peel wrappers the same way type_completeness does. if the payload is already on the
        // path, the wrapper is what closed the cycle (`Node?`, `Node[2]`)
        if (type.is_inline_array() || type.is_wrapped_optional()) {
            const AST::ValueType &inner =
                type.is_inline_array() ? type.array_element() : type.optional_payload();
            if (const AST::ComplexType *ct = layout_complex(inner);
                ct != nullptr && path_holds(path, ct)) {
                return cycle_sentence(path, type);
            }

            return walk_layout(inner, path);
        }

        // one word, or no by-value layout to walk. a class handle is the linked-list spelling
        if (type.is_pointer() || type.is_class() || type.is_weak() || type.is_c_function()
            || type.is_callable() || type.is_interface() || type.is_opaque()
            || type.is_simd() || type.is_primitive() || type.is_void()) {
            return std::nullopt;
        }

        if (!type.has_property_layout()) {
            return std::nullopt;
        }

        AST::ComplexType *ct = type.get_complex_type();
        if (ct == nullptr) {
            return std::nullopt;
        }

        if (path_holds(path, ct)) {
            return cycle_sentence(path, type);
        }

        path.push_back(type);
        std::optional<std::string> refusal;
        for (size_t i = 0; i < ct->property_count(); i++) {
            if (ct->property_is_heap_payload(i)) {
                continue;
            }

            refusal = walk_layout(ct->get_property_type(i), path);
            if (refusal.has_value()) {
                break;
            }
        }
        path.pop_back();
        return refusal;
    }
};

namespace
{
    // the layouts a walk is inside of, innermost first
    struct LayoutStep
    {
        const AST::ComplexType *layout = nullptr;
        const LayoutStep *outer = nullptr;
    };

    bool is_inside(const LayoutStep *inside, const AST::ComplexType *layout)
    {
        for (; inside != nullptr; inside = inside->outer) {
            if (inside->layout == layout) {
                return true;
            }
        }

        return false;
    }

    // walk_layout without the sentence, and without an allocation: nearly every type asked about has no cycle
    bool walks_into_itself(const AST::ValueType &type, const LayoutStep *inside)
    {
        if (type.is_inline_array()) {
            return walks_into_itself(type.array_element(), inside);
        }

        if (type.is_wrapped_optional()) {
            return walks_into_itself(type.optional_payload(), inside);
        }

        if (!type.has_complex_type() || type.is_class() || type.is_interface() || !type.has_property_layout()) {
            return false;
        }

        const AST::ComplexType *layout = type.get_complex_type();

        if (layout == nullptr || layout->is_known_finite()) {
            return false;
        }

        if (is_inside(inside, layout)) {
            return true;
        }

        const LayoutStep step { layout, inside };

        for (size_t i = 0; i < layout->property_count(); i++) {
            if (!layout->property_is_heap_payload(i) && walks_into_itself(layout->get_property_type(i), &step)) {
                return true;
            }
        }

        layout->note_finite();
        return false;
    }
};

bool AST::has_layout_cycle(const ValueType &type)
{
    return walks_into_itself(type, nullptr);
}

std::optional<std::string> AST::layout_cycle_refusal(const ValueType &type)
{
    if (!has_layout_cycle(type)) {
        return std::nullopt;
    }

    std::vector<ValueType> path;

    return walk_layout(type, path);
}

namespace
{
    // types past this many are a family that grows without end, which nothing here decides
    constexpr size_t k_needed_types = 4096;

    // the layout a value of this type cannot be made without a value of. null for one that may hold none
    const AST::ComplexType *needed_layout(const AST::ValueType &type)
    {
        if (type.is_unknown() || type.is_type_param() || type.is_nullable() || type.is_wrapped_optional()) {
            return nullptr;
        }

        if (type.is_inline_array()) {
            return type.bound_array_length().value_or(0) == 0 ? nullptr : needed_layout(type.array_element());
        }

        return type.is_struct() || type.is_enum() ? type.get_complex_type() : nullptr;
    }

    // what each way to make a value of this layout needs: one way for a struct, one for each case of an enum
    std::vector<std::vector<const AST::ComplexType *>> ways_to_make(const AST::ComplexType &layout)
    {
        std::vector<std::vector<const AST::ComplexType *>> ways;

        const auto add_way = [&](size_t first, size_t count) {
            std::vector<const AST::ComplexType *> needs;

            for (size_t i = first; i < first + count; i++) {
                if (const AST::ComplexType *needed = needed_layout(layout.get_property_type(i))) {
                    needs.push_back(needed);
                }
            }

            ways.push_back(std::move(needs));
        };

        if (layout.kind != AST::ComplexTypeKind::t_enum) {
            add_way(0, layout.property_count());
            return ways;
        }

        for (const AST::ComplexType::EnumCase &entry : layout.enum_cases()) {
            add_way(entry.first_payload_property, entry.payload_field_count);
        }

        // one with no case is a name for something else, never a circle
        if (ways.empty()) {
            ways.emplace_back();
        }

        return ways;
    }
};

std::optional<std::string> AST::no_value_refusal(const ValueType &type)
{
    if (!type.is_enum()) {
        return std::nullopt;
    }

    const ComplexType *asked = type.get_complex_type();
    std::vector<const ComplexType *> reached { asked };
    std::unordered_map<const ComplexType *, std::vector<std::vector<const ComplexType *>>> ways;
    bool comes_back = false;

    for (size_t i = 0; i < reached.size(); i++) {
        if (reached.size() > k_needed_types) {
            return std::nullopt;
        }

        const auto &made = ways[reached[i]] = ways_to_make(*reached[i]);

        // most enums have a case that needs nothing
        if (i == 0 && std::ranges::any_of(made, [](const auto &way) { return way.empty(); })) {
            return std::nullopt;
        }

        for (const auto &way : made) {
            for (const ComplexType *needed : way) {
                // inside a template it is named at its own parameters, a type of its own
                comes_back = comes_back || needed->template_or_self() == asked->template_or_self();

                if (std::ranges::find(reached, needed) == reached.end()) {
                    reached.push_back(needed);
                }
            }
        }
    }

    // a type can be made once one way to make it needs only types that can
    std::unordered_set<const ComplexType *> made;

    for (bool found = true; found;) {
        found = false;

        for (const ComplexType *layout : reached) {
            if (made.contains(layout)) {
                continue;
            }

            const bool possible = std::ranges::any_of(ways.at(layout), [&](const auto &way) {
                return std::ranges::all_of(way, [&](const ComplexType *needed) { return made.contains(needed); });
            });

            if (possible) {
                made.insert(layout);
                found = true;
            }
        }
    }

    // one that only holds such a type is not the one to change
    if (made.contains(asked) || !comes_back) {
        return std::nullopt;
    }

    return fmt::format(
        "no value of '{0}' can exist: every case of it needs a value of '{0}' first. Add a case that needs "
        "none, or hold a '{0}?'.",
        type.get_type_desciption()
    );
}

std::optional<AST::ValueType> AST::oversized_array_in(const AST::ValueType &type, std::unordered_set<const AST::ComplexType *> &clean)
{
    if (type.is_pointer()) {
        return oversized_array_in(type.pointee(), clean);
    }

    if (type.is_weak()) {
        return oversized_array_in(type.weak_target(), clean);
    }

    if (type.is_inline_array()) {
        const std::optional<uint64_t> length = type.bound_array_length();
        const uint64_t half = uint64_t(1) << (get_integer_size(ValueTypePrimitive::t_usize).bit_width() - 1);

        return length.has_value() && *length >= half ? std::optional(type) : oversized_array_in(type.array_element(), clean);
    }

    const ComplexType *complex = type.has_complex_type() ? type.get_complex_type() : nullptr;

    if (complex == nullptr || !clean.insert(complex).second) {
        return std::nullopt;
    }

    std::optional<ValueType> found;

    for (size_t i = 0; i < complex->instantiation_args.size() && !found.has_value(); i++) {
        found = oversized_array_in(complex->instantiation_args[i], clean);
    }

    for (size_t i = 0; i < complex->property_count() && !found.has_value(); i++) {
        found = oversized_array_in(complex->get_property_type(i), clean);
    }

    return found;
}
