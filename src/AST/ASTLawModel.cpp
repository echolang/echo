#include "AST/ASTLawModel.h"

#include "AST/ASTBundle.h"
#include "AST/ASTConformance.h"
#include "AST/ASTCopy.h"
#include "AST/ASTCoreTypes.h"
#include "AST/ASTModule.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarRefNode.h"

#include <algorithm>
#include <array>
#include <span>

namespace
{
    typedef AST::ModelOperation Op;

    // each interface's requirements in declaration order, the slot order: no requirement name is in the compiler
    constexpr std::array k_sequence_slots {
        Op::t_count,
        Op::t_empty,
        Op::t_pop,
        Op::t_clear,
        Op::t_reserve,
        Op::t_get,
        Op::t_get,
        Op::t_get,
        Op::t_push,
    };
    constexpr std::array k_fixed_sequence_slots { Op::t_count, Op::t_empty, Op::t_get, Op::t_get, Op::t_get };
    constexpr std::array k_window_slots {
        Op::t_count,
        Op::t_empty,
        Op::t_sub,
        Op::t_sub,
        Op::t_get,
        Op::t_get,
        Op::t_get,
    };
    constexpr std::array k_iterable_slots { Op::t_iterate };
    constexpr std::array k_cursor_slots { Op::t_advance, Op::t_current, Op::t_key };
    constexpr std::array k_text_slots { Op::t_empty, Op::t_get, Op::t_sub, Op::t_equals, Op::t_less, Op::t_first };
    constexpr std::array k_owned_text_slots {
        Op::t_count,
        Op::t_empty,
        Op::t_get,
        Op::t_sub,
        Op::t_equals,
        Op::t_identity,
        Op::t_identity,
        Op::t_concat,
        Op::t_append,
        Op::t_push,
        Op::t_clear,
        Op::t_reserve,
    };

    constexpr std::array k_text_builder_slots {
        Op::t_count,
        Op::t_empty,
        Op::t_identity,
        Op::t_append,
        Op::t_append,
        Op::t_push,
        Op::t_clear,
        Op::t_reserve,
        Op::t_take,
    };

    // what each requirement of an interface is, in declaration order
    struct SlotTable
    {
        AST::CoreTypeKind kind;
        std::span<const Op> slots;
    };

    // a `law::` interface, which an axiom gives a type
    struct ModelTable
    {
        SlotTable answers;
        AST::ContainerModel model;
    };

    const std::array k_models {
        ModelTable { { AST::CoreTypeKind::t_law_sequence, k_sequence_slots }, AST::ContainerModel::t_sequence },
        ModelTable { { AST::CoreTypeKind::t_law_fixed_sequence, k_fixed_sequence_slots }, AST::ContainerModel::t_fixed_sequence },
        ModelTable { { AST::CoreTypeKind::t_law_window, k_window_slots }, AST::ContainerModel::t_window },
        ModelTable { { AST::CoreTypeKind::t_law_cursor, k_cursor_slots }, AST::ContainerModel::t_cursor },
        ModelTable { { AST::CoreTypeKind::t_law_text, k_text_slots }, AST::ContainerModel::t_text },
        ModelTable { { AST::CoreTypeKind::t_law_owned_text, k_owned_text_slots }, AST::ContainerModel::t_text },
        ModelTable { { AST::CoreTypeKind::t_law_text_builder, k_text_builder_slots }, AST::ContainerModel::t_text },
    };

    // a `contract::` interface a type conforms to, which only adds operations
    const std::array k_contracts {
        SlotTable { AST::CoreTypeKind::t_iterable, k_iterable_slots },
        SlotTable { AST::CoreTypeKind::t_const_iterable, k_iterable_slots },
    };

    // null when `interface` is no model
    const ModelTable *model_table(const AST::CoreTypes &core, const AST::ValueType &interface)
    {
        if (!interface.is_interface()) {
            return nullptr;
        }

        const AST::ComplexType *given = interface.get_complex_type()->template_or_self();
        const auto found = std::ranges::find_if(k_models, [&](const ModelTable &table) {
            return core.declared_template(table.answers.kind) == given;
        });

        return found != k_models.end() ? &*found : nullptr;
    }

    // the model an axiom gives this declared type, null without one
    const AST::ValueType *given_model(const AST::ComplexType &declared)
    {
        const AST::TypeDeclNode *node = declared.declaration;

        return node != nullptr && node->law_model.has_value() ? &node->law_model->interface : nullptr;
    }

    // under every wrapping that leaves the value alone: implicit cast, deref, address, move, copy, element operator
    const AST::ExprNode *forwarded_expression(const AST::ExprNode *expr)
    {
        while (expr != nullptr) {
            expr = AST::strip_implicit_casts(expr);

            switch (expr->get_node_type()) {
                case AST::NodeType::n_expr_deref:
                    expr = static_cast<const AST::DerefExprNode *>(expr)->operand;
                    continue;

                case AST::NodeType::n_expr_addrof:
                    expr = static_cast<const AST::AddrOfExprNode *>(expr)->operand;
                    continue;

                case AST::NodeType::n_expr_move:
                    expr = static_cast<const AST::MoveExprNode *>(expr)->operand;
                    continue;

                case AST::NodeType::n_expr_index: {
                    const auto *index = static_cast<const AST::IndexExprNode *>(expr);

                    if (index->element_call == nullptr) {
                        return expr;
                    }

                    return index->element_call;
                }

                case AST::NodeType::n_expr_call: {
                    const auto *call = static_cast<const AST::FunctionCallExprNode *>(expr);

                    if (call->arguments.size() != 1 || !AST::is_copy_function(call->decl)) {
                        return expr;
                    }

                    expr = call->arguments[0];
                    continue;
                }

                default:
                    return expr;
            }
        }

        return nullptr;
    }

    const AST::VarDeclNode *read_parameter(const AST::ExprNode *expr)
    {
        expr = forwarded_expression(expr);

        if (expr == nullptr || expr->get_node_type() != AST::NodeType::n_varref) {
            return nullptr;
        }

        const auto *read = static_cast<const AST::VarRefNode *>(expr);

        return read->is_var() ? &read->get_var().decl() : nullptr;
    }

    // the one statement of a forwarder's body: what it returns, or the call it makes
    const AST::ExprNode *sole_statement(const AST::FunctionDeclNode &decl)
    {
        if (decl.body == nullptr || decl.body->children.size() != 1) {
            return nullptr;
        }

        AST::Node *statement = decl.body->children.front().node();

        if (statement == nullptr) {
            return nullptr;
        }

        if (statement->get_node_type() == AST::NodeType::n_func_return) {
            const auto *returned = static_cast<const AST::ReturnNode *>(statement);
            return returned->unwind.empty() ? returned->expr : nullptr;
        }

        if (statement->get_node_type() == AST::NodeType::n_expr_call) {
            return static_cast<const AST::FunctionCallExprNode *>(statement);
        }

        return nullptr;
    }
};

void AST::ContainerModels::settle(const AST::Bundle &bundle) const
{
    for (const auto &module : bundle.modules) {
        for (const TypeDeclNode *type : module->nodes.of_type<TypeDeclNode>()) {
            if (model_of(&type->complex_type()) != ContainerModel::t_none) {
                static_cast<void>(answered_slots(type->complex_type()));
            }
        }
    }
}

AST::ContainerModel AST::ContainerModels::model_of(const AST::ComplexType *type) const
{
    if (type == nullptr) {
        return ContainerModel::t_none;
    }

    const ValueType *given = given_model(*type->template_or_self());
    const ModelTable *table = given != nullptr ? model_table(*_core, *given) : nullptr;

    return table != nullptr ? table->model : ContainerModel::t_none;
}

const AST::ComplexType *AST::ContainerModels::modelled_owner(const AST::FunctionDeclNode &decl) const
{
    // the receiver, what a constructor builds, or an operator's first operand
    ValueType about;

    if (decl.is_constructor()) {
        about = decl.get_return_type();
    }
    else if (decl.has_receiver() || decl.is_operator()) {
        about = value_type_of(decl.parameter_type(0));
    }

    if (!about.is_struct() || model_of(about.get_complex_type()) == ContainerModel::t_none) {
        return nullptr;
    }

    const ComplexType *owner = about.get_complex_type();

    if (!decl.is_operator()) {
        return owner;
    }

    // an operator another module declares over the container is read like any function
    return decl.declared_in.same_module(owner->template_or_self()->declared_in) ? owner : nullptr;
}

bool AST::ContainerModels::is_text_view(const AST::ComplexType *type) const
{
    const TypeDeclNode *view = _core->declaration(CoreTypeKind::t_string_view);

    return type != nullptr && model_of(type) == ContainerModel::t_text
        && view != nullptr && &view->complex_type() == type->template_or_self();
}

bool AST::ContainerModels::is_length_field(const AST::ComplexType *owner, const std::string &field) const
{
    if (!is_text_view(owner)) {
        return false;
    }

    std::string error;
    const std::optional<CoreStringLayout> layout = resolve_core_string_layout(*_core, error);
    const ComplexType::Property *property = owner->find_property(field);

    return layout.has_value() && property != nullptr && property->index == layout->size_index;
}

AST::ModelOperation AST::ContainerModels::operation_of(const AST::FunctionDeclNode *decl) const
{
    if (decl == nullptr) {
        return ModelOperation::t_none;
    }

    if (const auto known = _known.find(decl); known != _known.end()) {
        return known->second;
    }

    _known[decl] = ModelOperation::t_none;

    const ComplexType *owner = modelled_owner(*decl);

    if (owner == nullptr) {
        return ModelOperation::t_none;
    }

    const ModelOperation operation = derive(*decl, *owner);
    _known[decl] = operation;

    return operation;
}

AST::ModelOperation AST::ContainerModels::derive(const AST::FunctionDeclNode &decl, const AST::ComplexType &owner) const
{
    if (decl.is_constructor()) {
        if (decl.args.empty()) {
            return ModelOperation::t_new;
        }

        if (is_copy_function(&decl)) {
            return ModelOperation::t_copy;
        }

        // text built from the other text type is the same bytes
        if (decl.args.size() == 1 && decl.args[0] != nullptr && model_of(&owner) == ContainerModel::t_text) {
            const ValueType from = value_type_of(decl.args[0]->type());

            if (from.is_struct() && model_of(from.get_complex_type()) == ContainerModel::t_text) {
                return ModelOperation::t_identity;
            }
        }

        return ModelOperation::t_none;
    }

    if (decl.is_operator()) {
        // `$c[$i]` and `$c[] = $v`: one index and the borrow, no index and the value
        if (decl.func_name() == index_operator_name() && decl.args.size() == 2) {
            return ModelOperation::t_get;
        }

        if (decl.func_name() == index_write_operator_name() && decl.args.size() == 2) {
            return ModelOperation::t_push;
        }

        return forwarded(decl);
    }

    if (!decl.has_receiver()) {
        return ModelOperation::t_none;
    }

    const Operations &slots = answered_slots(owner);

    if (const auto slot = slots.find(decl.template_or_self()); slot != slots.end()) {
        return slot->second;
    }

    return forwarded(decl);
}

const AST::ContainerModels::Operations &AST::ContainerModels::answered_slots(const AST::ComplexType &owner) const
{
    // on the template, where a requirement's signature and the member answering it share one `T`
    const ComplexType *declared = owner.template_or_self();

    if (const auto known = _slots.find(declared); known != _slots.end()) {
        return known->second;
    }

    Operations &answered = _slots[declared];

    const auto add = [&](const ValueType &interface, std::span<const ModelOperation> slots) {
        const std::vector<FunctionDeclNode *> answers = interface_implementation_templates(declared, interface, *_types);

        // reordered or unanswered: no operation rather than the wrong one
        if (answers.size() != slots.size()) {
            return;
        }

        for (size_t slot = 0; slot < answers.size(); slot++) {
            answered.emplace(answers[slot], slots[slot]);
        }
    };

    if (const ValueType *given = given_model(*declared)) {
        if (const ModelTable *table = model_table(*_core, *given)) {
            add(*given, table->answers.slots);
        }
    }

    for (const SlotTable &contract : k_contracts) {
        const ComplexType *interface = _core->declared_template(contract.kind);
        const auto conformance = interface != nullptr
            ? conformance_matching_template(declared, interface)
            : std::nullopt;

        if (conformance.has_value()) {
            add(*conformance, contract.slots);
        }
    }

    return answered;
}

AST::ModelOperation AST::ContainerModels::forwarded(const AST::FunctionDeclNode &decl) const
{
    const ExprNode *handed = forwarded_expression(sole_statement(decl));

    if (handed == nullptr) {
        return ModelOperation::t_none;
    }

    // `return $this`, through whatever copy ownership made of it
    if (decl.args.size() == 1 && read_parameter(handed) == decl.args[0]) {
        return ModelOperation::t_copy;
    }

    if (handed->get_node_type() != NodeType::n_expr_call) {
        return ModelOperation::t_none;
    }

    const auto *call = static_cast<const FunctionCallExprNode *>(handed);

    if (call->arguments.size() != decl.args.size()) {
        return ModelOperation::t_none;
    }

    // every parameter, once and in order, and nothing else
    for (size_t i = 0; i < decl.args.size(); i++) {
        if (read_parameter(call->arguments[i]) != decl.args[i]) {
            return ModelOperation::t_none;
        }
    }

    return operation_of(call->decl);
}

bool AST::is_container_model(const AST::CoreTypes &core, const AST::ValueType &interface)
{
    return model_table(core, interface) != nullptr;
}

bool AST::model_operation_writes(AST::ModelOperation operation)
{
    switch (operation) {
        case ModelOperation::t_push:
        case ModelOperation::t_pop:
        case ModelOperation::t_clear:
        case ModelOperation::t_advance:
        case ModelOperation::t_append:
        case ModelOperation::t_reserve:
        case ModelOperation::t_take:
            return true;

        case ModelOperation::t_none:
        case ModelOperation::t_new:
        case ModelOperation::t_copy:
        case ModelOperation::t_count:
        case ModelOperation::t_empty:
        case ModelOperation::t_iterate:
        case ModelOperation::t_current:
        case ModelOperation::t_key:
        case ModelOperation::t_get:
        case ModelOperation::t_sub:
        case ModelOperation::t_equals:
        case ModelOperation::t_less:
        case ModelOperation::t_first:
        case ModelOperation::t_identity:
        case ModelOperation::t_concat:
            return false;
    }

    return false;
}
