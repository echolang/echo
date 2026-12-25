#include "AST/ASTHeldAddress.h"

#include "AST/ASTDestruction.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTRunningCode.h"
#include "AST/TypeDeclNode.h"

#include <algorithm>
#include <optional>
#include <vector>

namespace
{
    class HeldAddressWalk
    {
    public:
        HeldAddressWalk(const AST::HeldAddressReading &reading, const AST::ContainerModels *models, const AST::HeldAddressSink &sink) :
            _reading(reading), _models(models), _sink(sink) {};

        // false once the sink has heard enough
        bool walk(const AST::ValueType &type, size_t depth)
        {
            if (_reading.deepest != 0 && depth > _reading.deepest) {
                return report(AST::k_held_too_deep, AST::ValueType::make_unknown(), depth);
            }

            if (type.is_unknown() || type.is_type_param()) {
                return report(AST::k_held_unsettled, AST::ValueType::make_unknown(), depth);
            }

            if (type.is_inline_array()) {
                return walk(type.array_element(), depth + 1);
            }

            if (const std::optional<AST::HeldAddress> kind = kind_of(type); kind.has_value()) {
                const bool is_entered = *kind == AST::k_held_class && _reading.enters_class;

                if (!is_entered) {
                    return report(*kind, *kind == AST::k_held_pointer ? type.pointee() : type, depth);
                }
            }

            const AST::ComplexType *complex = type.has_complex_type() ? type.get_complex_type() : nullptr;

            if (complex == nullptr || (_reading.skips_identity && complex->is_identity) || !is_new(complex)) {
                return true;
            }

            switch (_models != nullptr ? _models->model_of(complex) : AST::ContainerModel::t_none) {
                case AST::ContainerModel::t_window:
                case AST::ContainerModel::t_cursor:
                    return window(*complex, depth);

                case AST::ContainerModel::t_text:
                    return !_models->is_text_view(complex) || window(*complex, depth);

                case AST::ContainerModel::t_sequence:
                case AST::ContainerModel::t_fixed_sequence:
                    return arguments(*complex, depth);

                case AST::ContainerModel::t_none:
                    break;
            }

            const bool owns = owns_its_words(type, *complex);

            if ((owns || _reading.reads_every_argument) && !arguments(*complex, depth)) {
                return false;
            }

            for (size_t i = 0; i < complex->property_count(); i++) {
                const AST::ValueType property = complex->get_property_type(i);

                if ((!owns || !is_own_word(*complex, property)) && !walk(property, depth + 1)) {
                    return false;
                }
            }

            return true;
        }

    private:
        // a value holds few types, so the ones seen are looked through
        bool is_new(const AST::ComplexType *complex)
        {
            if (std::find(_seen.begin(), _seen.end(), complex) != _seen.end()) {
                return false;
            }

            _seen.push_back(complex);
            return true;
        }

        static std::optional<AST::HeldAddress> kind_of(const AST::ValueType &type)
        {
            if (type.is_pointer()) {
                return AST::k_held_pointer;
            }

            if (type.is_class()) {
                return AST::k_held_class;
            }

            if (type.is_weak()) {
                return AST::k_held_weak;
            }

            if (type.is_interface()) {
                return AST::k_held_interface;
            }

            if (type.is_callable()) {
                return AST::k_held_callable;
            }

            if (type.is_c_function()) {
                return AST::k_held_c_function;
            }

            return std::nullopt;
        }

        bool report(AST::HeldAddress kind, const AST::ValueType &named, size_t depth)
        {
            if ((_reading.counted & kind) == 0) {
                return true;
            }

            switch (_sink(kind, named)) {
                case AST::HeldStep::t_stop:
                    return false;

                case AST::HeldStep::t_known:
                    return true;

                case AST::HeldStep::t_go_on:
                    break;
            }

            const bool is_followed = _reading.follows_pointee && (kind == AST::k_held_pointer || kind == AST::k_held_window);
            return !is_followed || walk(named, depth + 1);
        }

        // a window names its elements, and one of text, which has no argument, its bytes
        bool window(const AST::ComplexType &complex, size_t depth)
        {
            if (complex.instantiation_args.empty()) {
                return report(AST::k_held_window, AST::ValueType(AST::ValueTypePrimitive::t_uint8), depth);
            }

            for (const AST::ValueType &element : complex.instantiation_args) {
                if (!report(AST::k_held_window, element, depth)) {
                    return false;
                }
            }

            return true;
        }

        bool arguments(const AST::ComplexType &complex, size_t depth)
        {
            for (const AST::ValueType &argument : complex.instantiation_args) {
                if (!argument.is_const_value() && !walk(argument, depth + 1)) {
                    return false;
                }
            }

            return true;
        }

        bool owns_its_words(const AST::ValueType &type, const AST::ComplexType &complex) const
        {
            const auto is_supplied = [&]() { return AST::RunningCode::is_supplied_type(complex); };
            const auto has_destructor = [&]() { return AST::find_destructor(&complex) != nullptr; };

            switch (_reading.owned) {
                case AST::OwnedWords::t_nobodys:
                    return false;

                case AST::OwnedWords::t_supplied:
                    return is_supplied();

                case AST::OwnedWords::t_supplied_ended:
                    return is_supplied() && AST::needs_destruction(type);

                case AST::OwnedWords::t_supplied_destructor:
                    return is_supplied() && has_destructor();

                case AST::OwnedWords::t_destructor:
                    return has_destructor();

                case AST::OwnedWords::t_ended:
                    return has_destructor() || (is_supplied() && AST::needs_destruction(type));
            }

            return false;
        }

        bool is_own_word(const AST::ComplexType &owner, const AST::ValueType &property) const
        {
            if (property.is_pointer()) {
                return property.is_nullable() || _reading.owns_every_address;
            }

            if (property.is_weak()) {
                return _reading.owns_every_address;
            }

            return _reading.owns_nested_window && is_nested_window(owner, property);
        }

        // `string` looks at its bytes through the view it declares
        static bool is_nested_window(const AST::ComplexType &owner, const AST::ValueType &property)
        {
            const AST::ComplexType *held = property.has_complex_type() ? property.get_complex_type() : nullptr;

            if (held == nullptr || !AST::RunningCode::is_supplied_type(owner) || !held->name.has_value()) {
                return false;
            }

            const AST::TypeDeclNode *nested = owner.template_or_self()->find_member_type_decl(*held->name);
            return nested != nullptr && &nested->complex_type() == held;
        }

        const AST::HeldAddressReading &_reading;
        const AST::ContainerModels *_models;
        const AST::HeldAddressSink &_sink;
        std::vector<const AST::ComplexType *> _seen;
    };
};

void AST::visit_held_addresses(
    const AST::ValueType &type,
    const AST::HeldAddressReading &reading,
    const AST::ContainerModels *models,
    const AST::HeldAddressSink &sink
)
{
    HeldAddressWalk(reading, models, sink).walk(type, 0);
}

bool AST::holds_any_address(const AST::ValueType &type, const AST::HeldAddressReading &reading, const AST::ContainerModels *models)
{
    bool found = false;

    visit_held_addresses(type, reading, models, [&](HeldAddress, const ValueType &) {
        found = true;
        return HeldStep::t_stop;
    });

    return found;
}
