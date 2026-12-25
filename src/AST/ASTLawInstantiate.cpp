#include "AST/ASTMonomorphizer.h"

#include "AST/ASTLaw.h"
#include "AST/ASTLawCarrier.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

bool AST::Monomorphizer::instantiate_law_obligations()
{
    bool progressed = false;

    for (const LawObligation &owed : law_obligations(_bundle)) {
        if (owed.arguments.empty()) {
            continue;
        }

        FunctionDeclNode *instance = owed.law->instance_for(owed.arguments);

        if (instance == nullptr) {
            instance = instantiate_into(owed.law, owed.arguments, owed.module);
            progressed |= instance != nullptr;
        }

        // a generic conformer's proof is a template over its parameters, at their carriers
        FunctionDeclNode *proof = owed.proof;

        if (proof != nullptr && proof->is_generic() && !owed.carriers.empty()) {
            proof = proof->instance_for(owed.carriers);

            if (proof == nullptr) {
                proof = instantiate_into(owed.proof, owed.carriers, owed.module);
                progressed |= proof != nullptr;
            }
        }

        if (instance != nullptr && proof != nullptr && instance->proof_decl == nullptr) {
            instance->proof_decl = proof;
            proof->proven_law = instance;
            progressed = true;
        }

        for (const auto &[stated, arguments] : owed.assumed) {
            if (stated->instance_for(arguments) == nullptr) {
                progressed |= instantiate_into(stated, arguments, owed.module) != nullptr;
            }
        }

        if (!owed.assumed.empty()) {
            progressed |= instantiate_range_laws(owed.carriers, owed.module);
        }
    }

    return progressed;
}

bool AST::Monomorphizer::instantiate_invariants()
{
    bool progressed = false;
    std::vector<std::pair<std::string, ComplexType *>> types;

    for (ComplexType *type : _collector.type_registry.instantiations()) {
        if (type != nullptr && type->is_instantiated() && type->kind == ComplexTypeKind::t_struct
            && std::ranges::none_of(type->instantiation_args, [](const ValueType &arg) { return contains_type_param(arg); })) {
            types.emplace_back(ValueType::make_struct(type).get_type_desciption(), type);
        }
    }

    // minted in an order the registry's hash does not choose
    std::sort(types.begin(), types.end(), [](const auto &a, const auto &b) { return a.first < b.first; });

    for (const auto &[spelled, type] : types) {
        const std::vector<ValueType> &arguments = type->instantiation_args;
        bool states = false;

        for (FunctionDeclNode *law : type->template_or_self()->law_members()) {
            if (!law_is_invariant(*law) || !law->is_generic()) {
                continue;
            }

            states = true;

            if (law->instance_for(arguments) == nullptr) {
                progressed |= get_or_create_function_instance(law, arguments) != nullptr;
            }
        }

        if (!states) {
            continue;
        }

        for (const InvariantProducer &producer : invariant_producers(_bundle, *type->template_or_self())) {
            if (producer.decl != nullptr && producer.decl->is_generic() && producer.decl->instance_for(arguments) == nullptr) {
                progressed |= get_or_create_function_instance(producer.decl, arguments) != nullptr;
            }
        }
    }

    return progressed;
}

bool AST::Monomorphizer::instantiate_range_laws(const std::vector<ValueType> &carriers, Module *module)
{
    bool progressed = false;

    // what a law at the carriers assumed of each, at every type of the program they stand for
    for (const ValueType &carrier : carriers) {
        if (!carrier.has_complex_type()) {
            continue;
        }

        for (const LawRangeMember &member : law_carrier_range(_bundle, *carrier.get_complex_type())) {
            for (const auto &[stated, arguments] : member.assumed) {
                if (stated->instance_for(arguments) == nullptr) {
                    progressed |= instantiate_into(stated, arguments, module) != nullptr;
                }
            }
        }
    }

    return progressed;
}

bool AST::Monomorphizer::instantiate_generic_laws()
{
    bool progressed = false;

    const auto mint = [&](FunctionDeclNode *tmpl, const std::vector<ValueType> &arguments, Module *module) {
        FunctionDeclNode *instance = tmpl->instance_for(arguments);

        if (instance == nullptr) {
            instance = instantiate_into(tmpl, arguments, module);
            progressed |= instance != nullptr;
        }

        return instance;
    };

    for (const GenericLawInstance &owed : generic_law_instances(_bundle)) {
        if (owed.arguments.empty()) {
            continue;
        }

        FunctionDeclNode *instance = mint(owed.law, owed.arguments, owed.module);

        if (instance == nullptr) {
            continue;
        }

        // the proof is a template over the same parameters
        if (FunctionDeclNode *proof = owed.law->proof_decl; proof != nullptr && proof->is_generic()) {
            if (instance->proof_decl == nullptr || instance->proof_decl == proof) {
                if (FunctionDeclNode *written = mint(proof, owed.arguments, owed.module)) {
                    instance->proof_decl = written;
                    written->proven_law = instance;
                    progressed = true;
                }
            }
        }

        for (const auto &[stated, arguments] : owed.assumed) {
            mint(stated, arguments, owed.module);
        }

        if (!owed.assumed.empty()) {
            progressed |= instantiate_range_laws(owed.arguments, owed.module);
        }

        // the same law stated at each type of the program its target is instantiated at: what the
        // kernel reads it at, the law at the carriers having been proven
        for (FunctionDeclNode *target : resolve_law_targets(_bundle, *owed.law, nullptr).decls) {
            const std::vector<FunctionDeclNode *> instances = target->instances;

            for (const FunctionDeclNode *at_carriers : instances) {
                if (!is_over_law_carrier(*at_carriers)) {
                    continue;
                }

                for (const FunctionDeclNode *at_type : instances) {
                    if (is_over_law_carrier(*at_type)) {
                        continue;
                    }

                    // a pointer bound in a carrier's place is no instance of the law: the cloned body reads
                    // through it, and its calls choose the pointee's
                    const auto bound = carrier_binding(*at_carriers, *at_type, owed.arguments);

                    if (bound.has_value() && std::all_of(bound->begin(), bound->end(), law_readable_kind)) {
                        mint(owed.law, *bound, owed.module);
                    }
                }
            }
        }
    }

    return progressed;
}
