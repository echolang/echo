#include "AST/ASTLawCarrier.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTBundle.h"
#include "AST/ASTConformance.h"
#include "AST/ASTConstness.h"
#include "AST/ASTFile.h"
#include "AST/ASTLaw.h"
#include "AST/ASTModule.h"
#include "AST/ASTTypeParam.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <iterator>

namespace
{
    // one requirement's answer on the carrier: the requirement's signature with the interface's
    // parameters bound, and no body
    AST::FunctionDeclNode &mint_answer(
        AST::Bundle &bundle,
        AST::Module &home,
        AST::ComplexType &carrier,
        const AST::FunctionDeclNode &requirement,
        const AST::TypeSubstitution &bound,
        const TokenReference &at
    )
    {
        AST::TypeRegistry &types = bundle.collector.type_registry;
        const TokenReference name = home.make_virtual_token(requirement.func_name(), Token::Type::t_identifier, at);

        auto &answer = home.nodes.emplace_back<AST::FunctionDeclNode>(name, name);
        answer.member_kind = requirement.member_kind;
        answer.ast_namespace = requirement.ast_namespace;
        answer.declared_in = carrier.declared_in;
        answer.visibility = AST::Visibility::t_public;
        answer.answers_for_carrier = true;
        answer.answered_requirement = &requirement;
        const AST::ValueType returned = AST::substitute_type(requirement.get_return_type(), bound, types);
        answer.return_type = &home.nodes.emplace_back<AST::TypeNode>(returned);

        std::vector<AST::VarDeclNode *> args;

        for (size_t i = 0; i < requirement.args.size(); i++) {
            const AST::VarDeclNode *parameter = requirement.args[i];

            AST::ValueType type = AST::substitute_type(parameter->type(), bound, types);

            // the receiver is the carrier, `const` where the requirement's is
            if (i == 0 && requirement.has_receiver()) {
                AST::ValueType self = AST::ValueType::make_struct(&carrier);

                if (AST::receiver_is_const(requirement)) {
                    self = AST::ValueType::make_const(self);
                }

                type = AST::ValueType::make_pointer(self, false);
            }

            auto &local = home.nodes.emplace_back<AST::VarDeclNode>(
                home.make_virtual_token(parameter->token_varname.value(), Token::Type::t_varname, at),
                &home.nodes.emplace_back<AST::TypeNode>(type)
            );

            local.takes_ownership = parameter->takes_ownership;
            local.access_effect = parameter->access_effect;
            local.declaring_function = &answer;
            args.push_back(&local);
        }

        answer.replace_args(std::move(args));

        if (requirement.has_receiver()) {
            answer.owner_type = &carrier;
            carrier.add_method(&answer);
        }
        else {
            bundle.collector.functions.register_function(bundle.collector, AST::CodeRef { &home, at.make_slice() }, &answer);
        }

        return answer;
    }

    // is `claim` `law::defined` of a call of `requirement`, read as written since it may be unresolved
    bool asks_defined_of(AST::ExprNode *claim, const AST::FunctionDeclNode &requirement)
    {
        const AST::FunctionCallExprNode *asked = AST::call_under(claim);

        if (asked == nullptr || asked->arguments.size() != 1) {
            return false;
        }

        const bool is_defined = asked->decl != nullptr
            ? AST::builtin_kind_of(asked->decl) == AST::BuiltinKind::t_law_defined
            : asked->lookup_name() == "defined";

        if (!is_defined) {
            return false;
        }

        const AST::FunctionCallExprNode *inner = AST::call_under(asked->arguments[0]);

        if (inner == nullptr) {
            return false;
        }

        if (inner->decl != nullptr) {
            return inner->decl == &requirement || inner->decl->template_ref == &requirement;
        }

        return inner->lookup_name() == requirement.func_name() && inner->arguments.size() == requirement.args.size();
    }

    // is a carrier minted for another parameter exactly what one of `param`'s own would be: its name, and
    // its constraint, interface by interface. a constraint naming another parameter is only its own
    bool stands_for(const AST::ComplexType &carrier, const AST::TypeParamDecl &param, AST::TypeRegistry &types)
    {
        const std::vector<AST::ValueType> &conformances = carrier.conformances();

        if (carrier.name != param.name || carrier.law_carrier_of->constraint.size() != param.constraint.size()
            || conformances.size() != param.constraint.size()) {
            return false;
        }

        AST::TypeSubstitution at_carrier;
        at_carrier.bind(&param, AST::ValueType::make_struct(const_cast<AST::ComplexType *>(&carrier)));

        for (size_t i = 0; i < conformances.size(); i++) {
            // the interface itself first, so nothing is instantiated over a carrier of another constraint
            if (param.constraint[i].get_complex_type()->template_or_self() != conformances[i].get_complex_type()->template_or_self()) {
                return false;
            }

            const AST::ValueType interface = AST::substitute_type(param.constraint[i], at_carrier, types);

            if (AST::contains_type_param(interface) || !(interface == conformances[i])) {
                return false;
            }
        }

        return true;
    }

    void collect(const AST::ValueType &type, std::vector<const AST::ComplexType *> &out, size_t depth)
    {
        if (depth > 32) {
            return;
        }

        if (type.is_pointer() || type.is_weak()) {
            collect(type.is_pointer() ? type.pointee() : type.weak_target(), out, depth + 1);
            return;
        }

        if (!type.has_complex_type() || type.get_complex_type() == nullptr) {
            return;
        }

        const AST::ComplexType *complex = type.get_complex_type();

        if (complex->law_carrier_of != nullptr) {
            if (std::find(out.begin(), out.end(), complex) == out.end()) {
                out.push_back(complex);
            }

            return;
        }

        for (const AST::ValueType &argument : complex->instantiation_args) {
            collect(argument, out, depth + 1);
        }

        if (complex->is_optional && complex->property_count() > 1) {
            collect(complex->get_property_type(1), out, depth + 1);
        }
    }

    bool mentions(const AST::ValueType &type, size_t depth)
    {
        if (depth > 32) {
            return false;
        }

        if (type.is_pointer() || type.is_weak()) {
            return mentions(type.is_pointer() ? type.pointee() : type.weak_target(), depth + 1);
        }

        if (!type.has_complex_type()) {
            return false;
        }

        const AST::ComplexType *complex = type.get_complex_type();

        if (complex == nullptr) {
            return false;
        }

        if (complex->law_carrier_of != nullptr) {
            return true;
        }

        for (const AST::ValueType &argument : complex->instantiation_args) {
            if (mentions(argument, depth + 1)) {
                return true;
            }
        }

        // a tagged optional is a layout of its own, its payload a property
        if (complex->is_optional && complex->property_count() > 1) {
            return mentions(complex->get_property_type(1), depth + 1);
        }

        return false;
    }
}

const AST::FunctionDeclNode *AST::requirement_domain(const AST::FunctionDeclNode &requirement)
{
    const AST::ComplexType *interface = requirement.owner_type;

    if (interface == nullptr || interface->kind != AST::ComplexTypeKind::t_interface) {
        return nullptr;
    }

    for (const AST::FunctionDeclNode *law : interface->template_or_self()->law_members()) {
        if (law->is_law() && asks_defined_of(law_statement_of(*law).claim, requirement)) {
            return law;
        }
    }

    return nullptr;
}

std::optional<std::string> AST::law_carrier_refusal(const AST::TypeParamDecl &param)
{
    if (param.is_value_param()) {
        return fmt::format("'{}' is a value parameter, and a law is about types", param.name);
    }

    for (const AST::ValueType &atom : param.constraint) {
        if (!atom.is_interface()) {
            return fmt::format(
                "'{}' is constrained to '{}', and a law is proven of a parameter only through the interfaces it "
                "names - state it of each type instead",
                param.name,
                param.constraint_spelling.empty() ? atom.get_type_desciption() : param.constraint_spelling
            );
        }

        if (!AST::interface_associated_types(atom.get_complex_type()).empty()) {
            return fmt::format(
                "'{}' is constrained to '{}', whose associated types a law cannot stand in for yet",
                param.name,
                atom.get_type_desciption()
            );
        }
    }

    return std::nullopt;
}

AST::ComplexType *AST::law_carrier_of(
    AST::Bundle &bundle,
    AST::Module &home,
    AST::TypeParamDecl &param,
    AST::Namespace *ns,
    const AST::DeclarationOrigin &origin,
    const TokenReference &at,
    const std::vector<AST::ValueType> &apart
)
{
    if (param.law_carrier != nullptr) {
        return param.law_carrier;
    }

    if (law_carrier_refusal(param).has_value()) {
        return nullptr;
    }

    AST::TypeRegistry &types = bundle.collector.type_registry;

    for (AST::ComplexType *minted : home.law_carriers) {
        const bool beside = std::any_of(apart.begin(), apart.end(), [&](const AST::ValueType &other) {
            return other.has_complex_type() && other.get_complex_type() == minted;
        });

        if (!beside && minted->ast_namespace == ns && stands_for(*minted, param, types)) {
            param.law_carrier = minted;
            return minted;
        }
    }

    AST::ComplexType *carrier = types.create_anonymous_type(param.name, AST::ComplexTypeKind::t_struct, ns);

    carrier->law_carrier_of = &param;
    carrier->declared_in = origin;
    carrier->visibility = AST::Visibility::t_public;
    param.law_carrier = carrier;
    home.law_carriers.push_back(carrier);

    AST::TypeSubstitution self;
    self.bind(&param, AST::ValueType::make_struct(carrier));

    const TokenReference &site = param.name_token.value_or(at);

    for (const AST::ValueType &atom : param.constraint) {
        const AST::ValueType interface = AST::substitute_type(atom, self, types);
        carrier->add_conformance(interface);

        const AST::TypeSubstitution bound = AST::interface_parameter_substitution(interface);

        for (const AST::FunctionDeclNode *requirement : AST::interface_requirements(interface.get_complex_type())) {
            if (requirement != nullptr && requirement->is_interface_requirement()) {
                mint_answer(bundle, home, *carrier, *requirement, bound, site);
            }
        }
    }

    return carrier;
}

AST::LawCarriers AST::law_carriers_of(
    AST::Bundle &bundle,
    AST::Module &home,
    const std::vector<AST::TypeParamDecl *> &params,
    AST::Namespace *ns,
    const AST::DeclarationOrigin &origin,
    const TokenReference &at
)
{
    LawCarriers out;

    for (AST::TypeParamDecl *param : params) {
        if (const std::optional<std::string> refusal = law_carrier_refusal(*param)) {
            return LawCarriers { {}, *refusal };
        }

        AST::ComplexType *carrier = law_carrier_of(bundle, home, *param, ns, origin, at, out.carriers);

        if (carrier == nullptr) {
            return LawCarriers { {}, fmt::format("'{}' has no type to stand in for it", param->name) };
        }

        out.carriers.push_back(AST::ValueType::make_struct(carrier));
    }

    return out;
}

std::vector<std::pair<AST::FunctionDeclNode *, std::vector<AST::ValueType>>> AST::law_carrier_assumptions(
    const std::vector<AST::ValueType> &carriers
)
{
    std::vector<std::pair<FunctionDeclNode *, std::vector<ValueType>>> assumed;

    for (const AST::ValueType &argument : carriers) {
        const AST::ComplexType *carrier = argument.get_complex_type();

        for (const AST::ValueType &interface : carrier->conformances()) {
            const AST::TypeSubstitution bound = AST::interface_parameter_substitution(interface);

            for (AST::FunctionDeclNode *stated : interface.get_complex_type()->template_or_self()->law_members()) {
                if (!stated->is_law() || !stated->is_generic()) {
                    continue;
                }

                std::vector<AST::ValueType> arguments;

                for (const AST::TypeParamDecl *param : stated->type_parameters) {
                    if (const AST::ValueType *bound_to = bound.lookup(param)) {
                        arguments.push_back(*bound_to);
                    }
                }

                if (arguments.size() == stated->type_parameters.size()) {
                    assumed.emplace_back(stated, std::move(arguments));
                }
            }
        }
    }

    return assumed;
}

bool AST::mentions_law_carrier(const AST::ValueType &type)
{
    return mentions(type, 0);
}

void AST::law_carriers_in(const AST::ValueType &type, std::vector<const AST::ComplexType *> &out)
{
    collect(type, out, 0);
}

bool AST::is_over_law_carrier(const AST::FunctionDeclNode &decl)
{
    if (decl.answers_for_carrier) {
        return true;
    }

    for (const AST::ValueType &argument : decl.instantiation_args) {
        if (mentions(argument, 0)) {
            return true;
        }
    }

    if (decl.owner_type != nullptr && decl.owner_type->is_instantiated()) {
        for (const AST::ValueType &argument : decl.owner_type->instantiation_args) {
            if (mentions(argument, 0)) {
                return true;
            }
        }
    }

    return decl.owner_type != nullptr && decl.owner_type->law_carrier_of != nullptr;
}

std::vector<AST::GenericLawInstance> AST::generic_law_instances(AST::Bundle &bundle)
{
    std::vector<GenericLawInstance> owed;

    for (auto &module : bundle.modules) {
        if (!module->checks_laws) {
            continue;
        }

        for (AST::File &file : module->files()) {
            if (file.root == nullptr) {
                continue;
            }

            for (const AST::NodeReference &child : file.root->children) {
                if (!child.has_type<AST::FunctionDeclNode>()) {
                    continue;
                }

                AST::FunctionDeclNode &law = child.get<AST::FunctionDeclNode>();

                if (!law.is_law() || !law.is_generic() || law.law_owner != nullptr || law.template_ref != nullptr) {
                    continue;
                }

                GenericLawInstance instance;
                instance.law = &law;
                instance.module = module.get();

                const LawCarriers carriers = law.name_token.has_value()
                    ? law_carriers_of(bundle, *module, law.type_parameters, law.ast_namespace, law.declared_in, *law.name_token)
                    : LawCarriers { {}, "it has no name to stand at" };

                instance.arguments = carriers.carriers;
                instance.unchecked = carriers.refusal;
                instance.assumed = law_carrier_assumptions(instance.arguments);

                owed.push_back(std::move(instance));
            }
        }
    }

    return owed;
}

bool AST::law_readable_kind(const AST::ValueType &type)
{
    if (type.is_pointer()) {
        return false;
    }

    return type.has_complex_type() || (type.is_primitive() && !type.is_nullable());
}

namespace
{
    // each law of the interface a type answers, at what its conformance binds
    void note_laws(const AST::ValueType &answering, AST::LawRangeMember &member)
    {
        const AST::TypeSubstitution bound = AST::interface_parameter_substitution(answering);

        for (AST::FunctionDeclNode *stated : answering.get_complex_type()->template_or_self()->law_members()) {
            if (!stated->is_law() || !stated->is_generic()) {
                continue;
            }

            std::vector<AST::ValueType> arguments;

            for (const AST::TypeParamDecl *own : stated->type_parameters) {
                if (const AST::ValueType *bound_to = bound.lookup(own)) {
                    arguments.push_back(*bound_to);
                }
            }

            if (arguments.size() == stated->type_parameters.size()) {
                member.assumed.emplace_back(stated, std::move(arguments));
            }
        }
    }
}

std::vector<AST::LawRangeMember> AST::law_carrier_range(AST::Bundle &bundle, const AST::ComplexType &carrier)
{
    std::vector<LawRangeMember> range;
    const TypeParamDecl *param = carrier.law_carrier_of;

    if (param == nullptr) {
        return range;
    }

    AST::TypeRegistry &types = bundle.collector.type_registry;
    std::vector<ValueType> candidates;

    for (auto &module : bundle.modules) {
        for (TypeDeclNode *node : module->nodes.of_type<TypeDeclNode>()) {
            if (!node->is_generic()) {
                candidates.push_back(ValueType::make_complex(&node->complex_type()));
            }
        }
    }

    for (ComplexType *instance : types.instantiations()) {
        candidates.push_back(ValueType::make_complex(instance));
    }

    // a primitive is a type of the program where code constrained by one of the carrier's interfaces is
    // instantiated at it: nothing declares its conformance, and every program has every primitive
    std::vector<const ComplexType *> interfaces;

    for (const ValueType &atom : param->constraint) {
        if (atom.has_complex_type()) {
            interfaces.push_back(atom.get_complex_type()->template_or_self());
        }
    }

    std::vector<ValueType> bound_primitives;

    // every kind but a declared type: a primitive, and a pointer, a vector or any other a binding names
    const auto note = [&](const std::vector<TypeParamDecl *> &params, const std::vector<ValueType> &arguments) {
        for (size_t i = 0; i < params.size() && i < arguments.size(); i++) {
            if (params[i] == nullptr || arguments[i].has_complex_type()) {
                continue;
            }

            const bool constrained = std::any_of(params[i]->constraint.begin(), params[i]->constraint.end(), [&](const ValueType &atom) {
                return atom.has_complex_type()
                    && std::find(interfaces.begin(), interfaces.end(), atom.get_complex_type()->template_or_self()) != interfaces.end();
            });

            if (constrained && std::find(bound_primitives.begin(), bound_primitives.end(), arguments[i]) == bound_primitives.end()) {
                bound_primitives.push_back(arguments[i]);
            }
        }
    };

    for (auto &module : bundle.modules) {
        for (FunctionDeclNode *function : module->nodes.of_type<FunctionDeclNode>()) {
            if (function->template_ref != nullptr && !function->is_law()) {
                note(function->template_ref->type_parameters, function->instantiation_args);
            }
        }
    }

    for (ComplexType *instance : types.instantiations()) {
        note(instance->template_or_self()->type_parameters, instance->instantiation_args);
    }

    candidates.insert(candidates.end(), bound_primitives.begin(), bound_primitives.end());

    for (const ValueType &type : candidates) {
        const ComplexType *declared = type.has_complex_type() ? type.get_complex_type() : nullptr;

        if ((declared != nullptr && declared->law_carrier_of != nullptr) || mentions_law_carrier(type) || contains_type_param(type)) {
            continue;
        }

        // an interface itself conforms to nothing a law is about
        if (declared != nullptr && declared->kind == ComplexTypeKind::t_interface) {
            continue;
        }

        LawRangeMember member;
        member.type = type;
        member.declared = declared;
        member.name = type.get_type_desciption();
        member.readable = law_readable_kind(type);
        // a constraint naming another parameter is one interface at each of its types, so a type
        // answering it more than once stands in the range once for each
        std::vector<LawRangeMember> ways;

        if (!param->constraint.empty()) {
            ways.push_back(std::move(member));
        }

        for (const ValueType &atom : param->constraint) {
            TypeSubstitution at_type;
            at_type.bind(param, type);
            const ValueType wanted = substitute_type(atom, at_type, types);
            const ComplexType *interface = wanted.has_complex_type() ? wanted.get_complex_type() : nullptr;
            std::vector<ValueType> answering;

            if (interface != nullptr && declared != nullptr) {
                for (const ValueType &one : declared->conformances()) {
                    if (one.has_complex_type() && one.get_complex_type()->template_or_self() == interface->template_or_self()
                        && (contains_type_param(wanted) || one == wanted)) {
                        answering.push_back(one);
                    }
                }
            }
            else if (interface != nullptr && !contains_type_param(wanted) && conforms_to(type, wanted)) {
                answering.push_back(wanted);
            }

            std::vector<LawRangeMember> further;

            for (const LawRangeMember &way : ways) {
                for (const ValueType &one : answering) {
                    LawRangeMember next = way;

                    if (declared != nullptr) {
                        next.answering.push_back(one);
                    }

                    if (next.readable) {
                        note_laws(one, next);
                    }

                    further.push_back(std::move(next));
                }
            }

            ways = std::move(further);
        }

        std::move(ways.begin(), ways.end(), std::back_inserter(range));
    }

    return range;
}

namespace
{
    bool match_carriers(
        const AST::ValueType &generic,
        const AST::ValueType &concrete,
        std::vector<std::pair<const AST::ComplexType *, AST::ValueType>> &bound,
        size_t depth
    )
    {
        if (depth > 32) {
            return false;
        }

        if (generic.has_complex_type() && generic.get_complex_type() != nullptr && generic.get_complex_type()->law_carrier_of != nullptr) {
            const AST::ComplexType *carrier = generic.get_complex_type();
            const AST::ValueType wanted = generic.is_const() ? AST::ValueType::make_mutable(concrete) : concrete;

            if (generic.is_const() != concrete.is_const()) {
                return false;
            }

            for (const auto &[already, type] : bound) {
                if (already == carrier) {
                    return type == wanted;
                }
            }

            bound.emplace_back(carrier, wanted);
            return true;
        }

        if (generic.is_pointer() || concrete.is_pointer()) {
            return generic.is_pointer() && concrete.is_pointer() && generic.is_const() == concrete.is_const()
                && generic.is_nullable() == concrete.is_nullable()
                && match_carriers(generic.pointee(), concrete.pointee(), bound, depth + 1);
        }

        if (generic.has_complex_type() && concrete.has_complex_type() && AST::mentions_law_carrier(generic)) {
            const AST::ComplexType *left = generic.get_complex_type();
            const AST::ComplexType *right = concrete.get_complex_type();

            if (left == nullptr || right == nullptr || left->template_or_self() != right->template_or_self()
                || left->instantiation_args.size() != right->instantiation_args.size() || generic.is_const() != concrete.is_const()) {
                return false;
            }

            for (size_t i = 0; i < left->instantiation_args.size(); i++) {
                if (!match_carriers(left->instantiation_args[i], right->instantiation_args[i], bound, depth + 1)) {
                    return false;
                }
            }

            return true;
        }

        return generic == concrete;
    }

    const std::vector<AST::ValueType> &placed_arguments(const AST::FunctionDeclNode &decl)
    {
        static const std::vector<AST::ValueType> none;

        if (!decl.instantiation_args.empty()) {
            return decl.instantiation_args;
        }

        return decl.owner_type != nullptr ? decl.owner_type->instantiation_args : none;
    }
}

std::optional<std::vector<AST::ValueType>> AST::carrier_binding(
    const AST::FunctionDeclNode &at_carriers,
    const AST::FunctionDeclNode &concrete,
    const std::vector<AST::ValueType> &carriers
)
{
    const std::vector<ValueType> &generic = placed_arguments(at_carriers);
    const std::vector<ValueType> &placed = placed_arguments(concrete);

    if (generic.empty() || generic.size() != placed.size()) {
        return std::nullopt;
    }

    std::vector<std::pair<const ComplexType *, ValueType>> bound;

    for (size_t i = 0; i < generic.size(); i++) {
        if (mentions_law_carrier(placed[i]) || contains_type_param(placed[i]) || !match_carriers(generic[i], placed[i], bound, 0)) {
            return std::nullopt;
        }
    }

    std::vector<ValueType> out;

    for (const ValueType &carrier : carriers) {
        const auto found = std::find_if(bound.begin(), bound.end(), [&](const auto &pair) {
            return carrier.has_complex_type() && pair.first == carrier.get_complex_type();
        });

        if (found == bound.end()) {
            return std::nullopt;
        }

        out.push_back(found->second);
    }

    return out;
}
