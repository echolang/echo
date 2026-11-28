#include "AST/ASTLawModel.h"

#include "AST/ASTAttributeValue.h"
#include "AST/ASTAttributes.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"
#include "AST/TypeDeclNode.h"

#include <string>
#include <utility>

namespace
{
    constexpr std::pair<std::string_view, AST::ContainerModel> k_container_models[] = {
        { "sequence", AST::ContainerModel::t_sequence },
        { "fixed_sequence", AST::ContainerModel::t_fixed_sequence },
        { "window", AST::ContainerModel::t_window },
        { "cursor", AST::ContainerModel::t_cursor },
    };

    constexpr std::pair<std::string_view, AST::ModelOperation> k_model_operations[] = {
        { "new", AST::ModelOperation::t_new },
        { "copy", AST::ModelOperation::t_copy },
        { "count", AST::ModelOperation::t_count },
        { "empty", AST::ModelOperation::t_empty },
        { "get", AST::ModelOperation::t_get },
        { "push", AST::ModelOperation::t_push },
        { "pop", AST::ModelOperation::t_pop },
        { "sub", AST::ModelOperation::t_sub },
        { "clear", AST::ModelOperation::t_clear },
        { "iterate", AST::ModelOperation::t_iterate },
        { "advance", AST::ModelOperation::t_advance },
        { "current", AST::ModelOperation::t_current },
        { "key", AST::ModelOperation::t_key },
    };
};

std::optional<AST::ContainerModel> AST::container_model_named(std::string_view name)
{
    for (const auto &[spelling, model] : k_container_models) {
        if (spelling == name) {
            return model;
        }
    }

    return std::nullopt;
}

std::optional<AST::ModelOperation> AST::model_operation_named(std::string_view name)
{
    for (const auto &[spelling, operation] : k_model_operations) {
        if (spelling == name) {
            return operation;
        }
    }

    return std::nullopt;
}

AST::ContainerModel AST::container_model_of(const AST::ComplexType *type)
{
    if (type == nullptr) {
        return ContainerModel::t_none;
    }

    const TypeDeclNode *declaration = type->template_or_self()->declaration;

    if (declaration == nullptr) {
        return ContainerModel::t_none;
    }

    const AttributeNode *written = declaration->attributes.get_first(std::string(compiler_attribute::model));

    if (written == nullptr || !written->value.has_value() || !written->value->is(AttributeValueKind::t_name)) {
        return ContainerModel::t_none;
    }

    return container_model_named(written->value->text).value_or(ContainerModel::t_none);
}

AST::ModelOperation AST::model_operation_of(const AST::FunctionDeclNode *decl)
{
    if (decl == nullptr) {
        return ModelOperation::t_none;
    }

    return decl->template_ref != nullptr ? decl->template_ref->model_operation : decl->model_operation;
}

bool AST::model_operation_writes(AST::ModelOperation operation)
{
    switch (operation) {
        case ModelOperation::t_push:
        case ModelOperation::t_pop:
        case ModelOperation::t_clear:
        case ModelOperation::t_advance:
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
            return false;
    }

    return false;
}
