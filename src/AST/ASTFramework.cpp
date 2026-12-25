#include "AST/ASTFramework.h"

#include "AST/ASTCollector.h"
#include "AST/ASTConstness.h"
#include "AST/ASTFunctionEmission.h"
#include "AST/ASTIssue.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTReach.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRegion.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <string>
#include <vector>

namespace
{
    // a framework type without `#[frozen]`: a later version may reshape it
    bool unfrozen_in_framework(const AST::ComplexType &type)
    {
        const AST::Module *module = AST::module_of(&type);
        return !type.template_or_self()->is_frozen && module != nullptr && module->in_framework();
    }

    // an enum whose size its cases decide: a payload, or no declared integer
    bool cases_decide_size(const AST::ComplexType &type)
    {
        return type.has_payload_case() || !type.enum_backing.has_value();
    }
};

bool AST::is_resilient_class(const ComplexType &type)
{
    return type.template_or_self()->is_class_kind() && unfrozen_in_framework(type);
}

bool AST::is_resilient_enum(const ComplexType &type)
{
    return type.template_or_self()->is_enum_kind() && unfrozen_in_framework(type);
}

const AST::ComplexType *AST::unpromised_layout_in(const ValueType &type)
{
    if (type.is_inline_array()) {
        return unpromised_layout_in(type.array_element());
    }

    if (type.is_wrapped_optional()) {
        return unpromised_layout_in(type.optional_payload());
    }

    if (!type.has_complex_type()) {
        return nullptr;
    }

    const ComplexType *complex = type.get_complex_type();
    const ComplexType &declared = *complex->template_or_self();

    if (unfrozen_in_framework(declared)) {
        const bool unsized_enum = declared.is_enum_kind() && cases_decide_size(declared);

        if (declared.kind == ComplexTypeKind::t_struct || unsized_enum) {
            return complex;
        }
    }

    for (const ValueType &argument : complex->instantiation_args) {
        if (const ComplexType *found = unpromised_layout_in(argument)) {
            return found;
        }
    }

    return nullptr;
}

bool AST::body_is_shipped(const FunctionDeclNode &fn)
{
    return (fn.is_instantiated() || fn.is_inline) && !fn.has_synthesized_body() && !fn.is_closure;
}

namespace
{
    std::string name_of(const AST::FunctionDeclNode &fn)
    {
        return fn.name_token.has_value() ? fn.name_token->value() : std::string("?");
    }

    std::string name_of(const AST::ComplexType &type)
    {
        return type.template_or_self()->name.value_or("?");
    }

    // could a program linking the framework name this function: public, of a public type, and not `#[spi]`
    bool offered_to_programs(const AST::FunctionDeclNode &fn)
    {
        return fn.visibility == AST::Visibility::t_public
            && (AST::enclosing_type_of(fn) == nullptr
                || AST::enclosing_type_of(fn)->template_or_self()->visibility == AST::Visibility::t_public)
            && !AST::is_spi(fn);
    }

    // a framework body a program compiles in. `syntactic` for a template: calls settle only in instances,
    // so this walk has the written types alone
    class ShippedBodyWalk : public AST::RecursiveVisitor
    {
    public:
        ShippedBodyWalk(AST::Module &module, AST::Collector &collector, const AST::FunctionDeclNode &fn, bool syntactic) :
            _module(module),
            _collector(collector),
            _fn(fn),
            _syntactic(syntactic)
        {}

        void walk()
        {
            for (size_t i = _fn.written_implicit_arg_count(); i < _fn.args.size(); ++i) {
                if (_fn.args[i] != nullptr) {
                    visitVarDecl(*_fn.args[i]);
                }
            }

            if (_fn.name_token.has_value()) {
                check_type(_fn.get_return_type(), *_fn.name_token);
            }

            statement_edge(_fn.body);
        }

        void visitVarDecl(AST::VarDeclNode &node) override
        {
            if (node.optional_type_node() != nullptr) {
                check_type(node.type(), node.token_varname);
            }

            AST::RecursiveVisitor::visitVarDecl(node);
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            if (!_syntactic) {
                check_type(node.result_type(), node.token_function_name);
                check_callee(node.decl, node.token_function_name);
            }

            AST::RecursiveVisitor::visitFunctionCallExpr(node);
        }

        void visit_function_ref_expr(AST::FunctionRefExprNode &node) override
        {
            if (!_syntactic) {
                check_callee(node.decl, node.token_name);
            }

            AST::RecursiveVisitor::visit_function_ref_expr(node);
        }

        void visitMemberAccess(AST::MemberAccessNode &node) override
        {
            if (!_syntactic) {
                check_member(node);
            }

            AST::RecursiveVisitor::visitMemberAccess(node);
        }

    private:
        void refuse(const TokenReference &at, const std::string &what)
        {
            _collector.collect_issue<AST::Issue::GenericError>(
                AST::CodeRef{ &_module, at.make_slice() },
                fmt::format(
                    "'{}' of the framework '{}' is compiled into each program that calls it, and {}",
                    name_of(_fn), _module.framework, what
                )
            );
        }

        void check_type(const AST::ValueType &type, const TokenReference &at)
        {
            if (const AST::ComplexType *unpromised = AST::unpromised_layout_in(type)) {
                refuse(at, fmt::format(
                    "it holds '{}' by value, whose layout a later version of the framework may change. Mark "
                    "'{}' '#[frozen]', or keep the body in the framework: an ordinary function, not generic and "
                    "not '#[inline]'.",
                    type.get_type_desciption(), name_of(*unpromised)
                ));
            }
        }

        // a call into the image: a later version still has to define that symbol
        void check_callee(const AST::FunctionDeclNode *callee, const TokenReference &at)
        {
            if (callee == nullptr || callee->is_closure || callee->has_synthesized_body()
                || AST::function_emission_kind(callee) != AST::FunctionEmission::t_module_local) {
                return;
            }

            const AST::Module *home = callee->declared_in.module;

            if (home == nullptr || home->framework != _module.framework || callee->visibility == AST::Visibility::t_public) {
                return;
            }

            refuse(at, fmt::format(
                "it calls '{}', which is not public: a later version may change or remove it. Make '{}' "
                "public, or keep the body in the framework: an ordinary function, not generic and not "
                "'#[inline]'.",
                name_of(*callee), name_of(*callee)
            ));
        }

        void check_member(AST::MemberAccessNode &node)
        {
            const AST::ValueType base = node.base_target_type();

            if (!base.has_complex_type()) {
                return;
            }

            const AST::ComplexType &owner = *base.get_complex_type();
            const AST::Module *home = AST::module_of(&owner);

            if (home == nullptr || home->framework != _module.framework) {
                return;
            }

            if (AST::is_resilient_class(owner) || AST::unpromised_layout_in(base) != nullptr) {
                refuse(node.get_member_name(), fmt::format(
                    "it reads the field '{}' of '{}', which a later version may move. Read it through a "
                    "method, or mark '{}' '#[frozen]'.",
                    node.get_member_name().value(), name_of(owner), name_of(owner)
                ));
            }
        }

        AST::Module &_module;
        AST::Collector &_collector;
        const AST::FunctionDeclNode &_fn;
        bool _syntactic;
    };
};

std::vector<AST::FunctionDeclNode *> AST::shipped_bodies_to_check(Module &module, bool linked_from_image)
{
    std::vector<FunctionDeclNode *> out;

    if (!module.in_framework()) {
        return out;
    }

    for (FunctionDeclNode *fn : module.nodes.of_type<FunctionDeclNode>()) {
        if (fn == nullptr || fn->declared_in.module != &module || fn->body == nullptr || fn->is_law_or_proof()
            || AST::body_is_dormant(*fn)) {
            continue;
        }

        // this program is about to compile the body in
        const bool shipped = linked_from_image
            ? body_is_shipped(*fn)
            : offered_to_programs(*fn) && !fn->has_synthesized_body() && !fn->is_closure && (fn->is_generic() || fn->is_inline);

        if (shipped) {
            out.push_back(fn);
        }
    }

    return out;
}

void AST::check_framework_shipped_bodies(Module &module, Collector &collector, bool linked_from_image)
{
    // a template's calls settle only in its instances; a program linking the image has those
    for (FunctionDeclNode *fn : shipped_bodies_to_check(module, linked_from_image)) {
        ShippedBodyWalk(module, collector, *fn, /*syntactic=*/fn->is_generic()).walk();
    }
}

void AST::check_framework_surface(Module &module, Collector &collector)
{
    if (!module.in_framework()) {
        return;
    }

    const auto refuse = [&](const TokenReference &at, const std::string &message) {
        collector.collect_issue<Issue::GenericError>(CodeRef{ &module, at.make_slice() }, message);
    };

    // a value a program passes to the framework, or gets back, is a layout the framework keeps
    for (FunctionDeclNode *fn : module.nodes.of_type<FunctionDeclNode>()) {
        if (fn == nullptr || fn->declared_in.module != &module || !offered_to_programs(*fn) || fn->is_closure
            || fn->has_synthesized_body() || fn->is_instantiated() || fn->is_law_or_proof() || !fn->name_token.has_value()) {
            continue;
        }

        const auto refuse_type = [&](const ValueType &held, const TokenReference &at) {
            if (const ComplexType *unpromised = unpromised_layout_in(held)) {
                refuse(at, fmt::format(
                    "'{}' is part of the framework's surface and passes '{}' by value, so a program calling it "
                    "holds that layout, which a later version may change. Mark '{}' '#[frozen]', or pass a "
                    "class.",
                    name_of(*fn), held.get_type_desciption(), name_of(*unpromised)
                ));
            }
        };

        for (size_t i = fn->written_implicit_arg_count(); i < fn->args.size(); ++i) {
            if (fn->args[i] != nullptr && fn->args[i]->optional_type_node() != nullptr) {
                refuse_type(fn->args[i]->type(), fn->args[i]->token_varname);
            }
        }

        if (!fn->is_constructor()) {
            refuse_type(fn->get_return_type(), *fn->name_token);
        }
    }

    for (TypeDeclNode *node : module.nodes.of_type<TypeDeclNode>()) {
        if (node == nullptr || !node->name_token.has_value()) {
            continue;
        }

        const ComplexType &type = node->complex_type();
        const std::string name = type.name.value_or("?");

        // a frozen type promises every layout it holds
        if (type.is_frozen) {
            for (VarDeclNode *property : node->properties()) {
                if (property == nullptr || property->optional_type_node() == nullptr) {
                    continue;
                }

                if (const ComplexType *unpromised = unpromised_layout_in(property->type())) {
                    refuse(property->token_varname, fmt::format(
                        "'{}' is '#[frozen]', a promise about its layout, and its field '{}' holds '{}', whose "
                        "layout is not promised. Mark '{}' '#[frozen]' too.",
                        name, property->token_varname.value(), property->type().get_type_desciption(),
                        name_of(*unpromised)
                    ));
                }
            }
        }

        if (type.visibility != Visibility::t_public || type.is_frozen || type.is_spi) {
            continue;
        }

        // a program builds its own instance of a generic type, fields and all
        if (type.is_generic() && (type.is_class_kind() || type.kind == ComplexTypeKind::t_struct || type.is_enum_kind())) {
            refuse(*node->name_token, fmt::format(
                "'{}' is a public generic type of a framework, and a program linking the framework builds "
                "its own instance of it, layout included. Mark it '#[frozen]' to promise that layout.",
                name
            ));
            continue;
        }

        if (type.kind == ComplexTypeKind::t_struct) {
            refuse(*node->name_token, fmt::format(
                "'{}' is a public struct of a framework, and a program linking the framework copies it by "
                "value, so its fields are part of every program. Mark it '#[frozen]' to promise them, or "
                "make it a class, whose fields a later version may change.",
                name
            ));
            continue;
        }

        if (type.is_enum_kind()) {
            if (cases_decide_size(type)) {
                refuse(*node->name_token, fmt::format(
                    "'{}' is a public enum of a framework. A later version may add a case only to an enum "
                    "without payloads over a declared integer, '{} : int32', whose size the cases do not "
                    "decide. Mark it '#[frozen]' to promise its cases instead.",
                    name, name
                ));
            }

            continue;
        }

        if (!type.is_class_kind()) {
            continue;
        }

        for (VarDeclNode *property : node->properties()) {
            if (property != nullptr && property->visibility == Visibility::t_public) {
                refuse(property->token_varname, fmt::format(
                    "'{}' is a public field of the framework class '{}'. A program linking the framework "
                    "reaches a class only through its functions, so a later version may change its fields: "
                    "make the field private and read it through a method, or mark the class '#[frozen]'.",
                    property->token_varname.value(), name
                ));
            }
        }

        for (VarDeclNode *property : type.static_properties()) {
            if (property != nullptr && property->visibility == Visibility::t_public) {
                refuse(property->token_varname, fmt::format(
                    "'{}' is a public static property of the framework class '{}'. Each program would "
                    "compile its initializer in; offer it through a static function instead.",
                    property->token_varname.value(), name
                ));
            }
        }

        if (node->constructors().empty()) {
            refuse(*node->name_token, fmt::format(
                "the framework class '{}' writes no constructor. The one echoc would synthesize is "
                "compiled into each program, at the size this version has; write a 'constructor', even an "
                "empty one, so the framework allocates it.",
                name
            ));
        }

        for (FunctionDeclNode *method : type.methods()) {
            if (method == nullptr || method->visibility != Visibility::t_public || !method->name_token.has_value()) {
                continue;
            }

            // a generic method is a shipped body: public calls, no field reads, here and again per instance
            if (method->is_inline) {
                refuse(*method->name_token, fmt::format(
                    "'{}' of the framework class '{}' is '#[inline]', so each program compiles its body in, "
                    "against this version's fields. Make it an ordinary method, or mark the class '#[frozen]'.",
                    method->name_token->value(), name
                ));
            }
        }
    }
}

bool AST::is_spi(const FunctionDeclNode &fn)
{
    const FunctionDeclNode &declared = *fn.template_or_self();
    const ComplexType *owner = enclosing_type_of(declared);
    return declared.is_spi || (owner != nullptr && owner->template_or_self()->is_spi);
}
