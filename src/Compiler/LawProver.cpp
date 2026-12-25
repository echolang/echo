#include "Compiler/LawProver.h"
#include "Compiler/LawChecker.h"

#include "AST/ASTAttrCollect.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConformance.h"
#include "AST/ASTFile.h"
#include "AST/ASTFunctionRegistry.h"
#include "AST/ASTIssue.h"
#include "AST/ASTInstantiation.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawAgreement.h"
#include "AST/ASTLawCarrier.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTReach.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/ASTUnseenCode.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "Compiler/KernelStatement.h"
#include "Compiler/LawCallSites.h"
#include "Compiler/LawLock.h"
#include "Compiler/LawObligationMint.h"
#include "Parser/DroppedDeclaration.h"
#include "Proof/ProofContext.h"
#include "Proof/ProofProver.h"
#include "Proof/ProofTerm.h"

#include <fmt/core.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <utility>

namespace
{
    typedef AST::LawTranslator LawTranslator;
    typedef Compiler::LawVerdict LawVerdict;
    typedef Proof::term_id_t term_id_t;
};

bool Compiler::LawChecker::reaches_a_callee_of(const AST::FunctionDeclNode &law) const
{
    const std::vector<const AST::FunctionDeclNode *> callees = AST::law_statement_callees(law);

    return std::any_of(callees.begin(), callees.end(), [&](const AST::FunctionDeclNode *callee) {
        return _translator.function_id(callee).has_value();
    });
}

bool Compiler::LawChecker::reaches_its_target(const AST::FunctionDeclNode &law) const
{
    const AST::LawTargets targets = AST::resolve_law_targets(_bundle, law, nullptr);

    return std::any_of(targets.decls.begin(), targets.decls.end(), [&](const AST::FunctionDeclNode *target) {
        return _translator.function_id(target).has_value();
    });
}

std::set<Proof::function_id_t> Compiler::LawChecker::functions_reached(const AST::LawTerms &terms) const
{
    std::set<Proof::function_id_t> reached;
    std::unordered_set<term_id_t> seen;
    std::vector<term_id_t> pending = terms.premises;
    pending.push_back(terms.claim);

    while (!pending.empty()) {
        const term_id_t id = pending.back();
        pending.pop_back();

        if (id == Proof::k_no_term || !seen.insert(id).second) {
            continue;
        }

        const Proof::Term &node = _store.at(id);

        if (node.kind == Proof::TermKind::t_app && reached.insert(static_cast<Proof::function_id_t>(node.value)).second) {
            pending.push_back(_store.function(static_cast<Proof::function_id_t>(node.value)).body);
        }

        pending.insert(pending.end(), node.args.begin(), node.args.end());
    }

    return reached;
}

std::optional<std::string> Compiler::LawChecker::rival_of_answer(const AST::ComplexType &type, const AST::FunctionDeclNode &answer) const
{
    const auto plain = [](AST::ValueType value) {
        while (value.is_pointer()) {
            value = value.pointee();
        }

        return AST::ValueType::make_mutable(value);
    };

    // a method: whatever else of its name and arity the type declares, a call at another place may choose
    if (answer.has_receiver()) {
        for (const AST::FunctionDeclNode *member : AST::find_member_functions(&type, answer.func_name())) {
            if (member != &answer && member != answer.template_ref && AST::fit_one_call(*member, answer)
                && !member->is_interface_requirement()) {
                return fmt::format(
                    "it declares another '{}' beside the one answering its interface, which a call in generic code may choose instead",
                    answer.func_name()
                );
            }
        }

        return std::nullopt;
    }

    if (answer.ast_namespace == nullptr) {
        return std::nullopt;
    }

    // the operands as values, which a template lends or takes however it is written
    std::vector<AST::ValueType> operands;

    for (const AST::VarDeclNode *arg : answer.args) {
        operands.push_back(arg != nullptr ? plain(arg->type()) : AST::ValueType::make_unknown());
    }

    // an operator or free function: another of its name over the same types, lent another way
    for (const AST::FunctionDeclNode *other : _bundle.collector.functions.overloads(answer.func_name(), *answer.ast_namespace, AST::Reach::everything())) {
        if (other == &answer || other == answer.template_ref || other->args.size() != answer.args.size()
            || other->is_interface_requirement() || other->answers_for_carrier) {
            continue;
        }

        // an instance is its template's
        if (other->template_ref != nullptr) {
            continue;
        }

        bool same = true;

        // whether or not the program calls it at these types
        if (other->is_generic()) {
            same = AST::can_instantiate(other, operands, _bundle.collector.type_registry).fit != AST::InstantiationFit::t_no;
        }

        for (size_t i = 0; same && !other->is_generic() && i < operands.size(); i++) {
            same = other->args[i] != nullptr && plain(other->args[i]->type()) == operands[i];
        }

        if (same) {
            return fmt::format(
                "another '{}' over it is declared beside the one answering its interface, which a call in generic code may choose instead",
                answer.func_name()
            );
        }
    }

    return std::nullopt;
}

std::optional<Compiler::LawChecker::OutsideRange> Compiler::LawChecker::outside_generic_range(
    const std::vector<AST::ValueType> &arguments,
    const AST::FunctionDeclNode *law,
    std::vector<Compiler::LawChecker::OwedTotal> *owed
)
{
    AST::TypeRegistry &types = _bundle.collector.type_registry;

    // what the law read of its carriers, once it is read
    std::optional<AST::LawTranslator::CarrierReach> reach;

    if (law != nullptr) {
        if (const auto known = _entries.find(law); known != _entries.end() && known->second.terms.has_value()) {
            reach = _translator.carrier_reach(*known->second.terms);
        }
    }

    // the carrier answer the law read for this requirement, if it read one no domain law bounds
    const auto reached = [&](const AST::FunctionDeclNode *requirement) {
        if (!reach.has_value() || requirement == nullptr) {
            return false;
        }

        return std::any_of(reach->answers.begin(), reach->answers.end(), [&](const AST::FunctionDeclNode *answer) {
            const AST::FunctionDeclNode *answered = answer->answered_requirement;
            const bool same = answered != nullptr
                && (answered == requirement || answered->template_ref == requirement || answered == requirement->template_ref);
            return same && AST::requirement_domain(*answered) == nullptr;
        });
    };

    // an answer of a type in the range: read as a function of its arguments, with no rival
    const auto answer_refusal = [&](const AST::ComplexType &type, const AST::FunctionDeclNode &answer) -> std::optional<std::string> {
        if (const std::optional<std::string> refused = _translator.function_refusal(const_cast<AST::FunctionDeclNode &>(answer))) {
            return fmt::format("its answer '{}' is not read as a function: it reaches {}", answer.func_name(), *refused);
        }

        return rival_of_answer(type, answer);
    };

    for (const AST::ValueType &argument : arguments) {
        if (!argument.has_complex_type() || argument.get_complex_type()->law_carrier_of == nullptr) {
            continue;
        }

        // every type of the program in the carrier's range, of any kind
        for (const AST::LawRangeMember &member : AST::law_carrier_range(_bundle, *argument.get_complex_type())) {
            const AST::ComplexType *type = member.declared;

            if (type != nullptr && type->kind == AST::ComplexTypeKind::t_class) {
                return OutsideRange { member.name, "it is a class, whose copies share one object" };
            }

            if (const std::optional<std::string> refused = _translator.type_refusal(member.type)) {
                return OutsideRange { member.name, fmt::format("a law cannot read it as a value, it being {}", *refused) };
            }

            if (!member.readable) {
                return OutsideRange { member.name, "a law cannot read it as a value: it is an address, which a generic body reads through" };
            }

            // a zero the law reads is one of every type in range, which a type with none does not have
            if (reach.has_value() && reach->zero) {
                if (const std::optional<std::string> refused = _translator.zero_refusal(member.type)) {
                    return OutsideRange {
                        member.name, fmt::format("the law reads a value no one wrote, and it has no value to start with: {}", *refused)
                    };
                }
            }

            // a primitive answers by its builtin operators
            if (type == nullptr) {
                continue;
            }

            for (const AST::ValueType &has : member.answering) {
                const std::vector<AST::FunctionDeclNode *> slots = AST::interface_implementations(type, has, types);
                const std::vector<AST::FunctionDeclNode *> &requirements = AST::interface_requirements(has.get_complex_type()->template_or_self());

                for (size_t k = 0; k < slots.size(); k++) {
                    const AST::FunctionDeclNode *answer = slots[k];

                    // an operator has no slot: its answer is the free operator the conformance found
                    if (answer == nullptr && k < requirements.size() && requirements[k] != nullptr) {
                        answer = AST::operator_answer(type, has, *requirements[k], types, _bundle.collector.functions);

                        // a template answers through the instance the program's calls reach
                        if (answer != nullptr && answer->is_generic()) {
                            const AST::FunctionDeclNode *reached = nullptr;

                            for (const AST::FunctionDeclNode *instance : answer->instances) {
                                const bool at_type = !instance->args.empty() && std::all_of(instance->args.begin(), instance->args.end(), [&](const AST::VarDeclNode *arg) {
                                    AST::ValueType plain = arg->type();

                                    while (plain.is_pointer()) {
                                        plain = plain.pointee();
                                    }

                                    return plain.has_complex_type() && plain.get_complex_type() == type;
                                });

                                if (at_type && !AST::is_over_law_carrier(*instance)) {
                                    reached = instance;
                                    break;
                                }
                            }

                            if (reached == nullptr) {
                                return OutsideRange {
                                    member.name, fmt::format("its answer '{}' is a template no call of this program instantiates at it", answer->func_name())
                                };
                            }

                            answer = reached;
                        }
                    }

                    if (answer == nullptr) {
                        continue;
                    }

                    if (const std::optional<std::string> refused = answer_refusal(*type, *answer)) {
                        return OutsideRange { member.name, *refused };
                    }

                    // the carrier's answer the law read has a value everywhere: so must this one
                    if (owed != nullptr && k < requirements.size() && reached(requirements[k])) {
                        owed->push_back(OwedTotal { member.name, const_cast<AST::FunctionDeclNode *>(answer) });
                    }
                }
            }
        }
    }

    return law != nullptr ? outside_instances(*law, reach.has_value() && reach->zero) : std::nullopt;
}

std::optional<Compiler::LawChecker::OutsideRange> Compiler::LawChecker::outside_instances(const AST::FunctionDeclNode &law, bool reads_zero)
{
    std::vector<const AST::FunctionDeclNode *> roots { &law };

    const auto calls_of = [&](const AST::FunctionDeclNode &stated) {
        const std::vector<const AST::FunctionDeclNode *> callees = AST::law_statement_runs(stated);
        roots.insert(roots.end(), callees.begin(), callees.end());
    };

    if (law.owed_invariant != nullptr) {
        roots.push_back(law.invariant_producer);
        roots.push_back(law.owed_invariant);
        calls_of(*law.owed_invariant);
    }
    else if (law.owed_total == nullptr) {
        calls_of(law);
    }

    const AST::ContainerModels models(_bundle.collector.core_types, _bundle.collector.type_registry);

    const auto reads_body = [&](const AST::FunctionDeclNode &decl) {
        return !decl.is_builtin() && models.operation_of(&decl) == AST::ModelOperation::t_none;
    };

    for (const AST::LawPlacement &placement : AST::law_placements(_bundle, roots)) {
        std::string spelled;

        // a type the law cannot read as a value, which the bodies may do less with
        std::optional<OutsideRange> unread;
        AST::LawTypeUse may = AST::LawTypeUse::t_any;

        for (const auto &[carrier, type] : placement.bound) {
            const std::string name = type.get_type_desciption();
            spelled += (spelled.empty() ? "" : ", ") + name;

            // `T?` where `T` may be absent is `T`, so a body tells no value of it from none
            if (type.is_nullable() && !type.is_pointer() && AST::forms_optional(*placement.at_carriers, reads_body)) {
                return OutsideRange { name, "it may be absent already, and an optional of it is the same type" };
            }

            const bool address = !AST::law_readable_kind(type);

            const std::optional<std::string> refused = address
                ? std::optional<std::string>("an address, which a generic body reads through")
                : _translator.type_refusal(type);

            if (refused.has_value()) {
                unread = OutsideRange { name, fmt::format("a law cannot read it as a value, it being {}", *refused) };
                may = address || may == AST::LawTypeUse::t_name ? AST::LawTypeUse::t_name : AST::LawTypeUse::t_hand_on;

                // what a constraint states, and a zero, are read of a value
                if (!carrier->conformances().empty() || reads_zero) {
                    return unread;
                }

                continue;
            }

            if (reads_zero) {
                if (const std::optional<std::string> refused = _translator.zero_refusal(type)) {
                    return OutsideRange {
                        name, fmt::format("the law reads a value no one wrote, and it has no value to start with: {}", *refused)
                    };
                }
            }

            if (carrier->conformances().empty()) {
                continue;
            }

            // what the law assumed of the carrier was asked of the types in range, and of no other
            const std::vector<AST::LawRangeMember> range = AST::law_carrier_range(_bundle, *carrier);

            if (std::ranges::none_of(range, [&, &type = type](const AST::LawRangeMember &member) { return member.type == type; })) {
                return OutsideRange { name, "what its constraint states was not checked of it" };
            }
        }

        if (const std::optional<std::string> differs = AST::law_disagreement(_bundle, placement, may)) {
            if (unread.has_value()) {
                return OutsideRange { unread->type, fmt::format("{}, and {}", unread->reason, *differs) };
            }

            return OutsideRange { spelled, fmt::format("the body the program runs is not the one the law was read from: {}", *differs) };
        }
    }

    return std::nullopt;
}

Compiler::LawVerdict Compiler::LawChecker::check(const AST::FunctionDeclNode &law)
{
    if (const auto known = _entries.find(&law); known != _entries.end()) {
        return known->second.verdict;
    }

    // a reference stays valid while a law this one applies is checked and emplaced
    Entry &entry = _entries.emplace(&law, Entry {}).first->second;

    const auto site = _sites.find(&law);
    const bool inherited = site != _sites.end();
    const AST::Module *module = inherited ? site->second.module : law.declared_in.module;

    const std::string name = inherited ? site->second.name : AST::law_qualified_name(law);
    const TokenReference name_token = inherited ? site->second.token : AST::law_name_token(law);
    entry.invariant = inherited ? site->second.invariant : nullptr;

    _module = module;

    const auto finish = [&](LawVerdict verdict) {
        entry.in_progress = false;
        entry.verdict = verdict;
        entry.name = name;
        entry.module = module;
        entry.name_token.emplace(name_token);
        _finished.push_back(&law);
        return verdict;
    };

    std::optional<AST::LawTerms> read = _translator.translate(law);

    if (!read.has_value()) {
        // a conformer did not choose the law it inherits, so one it cannot be asked for is no error
        if (!inherited || law.proof_decl != nullptr) {
            report_refusal(name, name_token);
        }

        entry.refusal = refusal_sentence();

        return finish(LawVerdict::t_unprovable);
    }

    entry.terms.emplace(std::move(*read));
    const AST::LawTerms &terms = entry.terms.value();

    // a file-scope generic law at a type of the program is the instance the kernel reads its generic
    // law at, never a law proven on its own: its proof is the generic law's
    if (!inherited && law.template_ref != nullptr && law.template_ref->is_generic() && law.template_ref->law_owner == nullptr
        && law.owed_invariant == nullptr && !AST::is_over_law_carrier(law)) {
        entry.transferred = true;
        return finish(LawVerdict::t_not_proven);
    }

    // a constraint's law is assumed of a carrier only where it never compares one as a value: a carrier
    // stands for every type, and only a law about its functions alone holds of the values it does not name
    if (const auto assumptions = _assumptions.find(&law); assumptions != _assumptions.end()) {
        for (const AST::FunctionDeclNode *stated : assumptions->second) {
            std::optional<AST::LawTerms> assumed = _translator.translate(*stated);

            if (!assumed.has_value()) {
                continue;
            }

            const bool identity = _translator.compares_carriers(assumed->claim)
                || std::any_of(assumed->premises.begin(), assumed->premises.end(), [&](term_id_t premise) {
                    return _translator.compares_carriers(premise);
                });

            if (!identity) {
                entry.assumed.push_back(std::move(*assumed));
                entry.assumed_decls.push_back(stated);
            }
        }
    }

    // an invariant's obligation is its producer's contract, a call of it making a value that keeps it
    const AST::LawTargets targets = law.owed_invariant != nullptr
        ? AST::LawTargets { law.invariant_producer != nullptr
            ? std::vector<AST::FunctionDeclNode *> { law.invariant_producer }
            : std::vector<AST::FunctionDeclNode *> {}, {} }
        : AST::resolve_law_targets(
            _bundle,
            *law.template_or_self(),
            inherited ? site->second.conformer : nullptr
        );

    for (const TokenReference &unknown : targets.unknown) {
        report<AST::Issue::UnknownLawTarget>(at(unknown), name, unknown.value());
    }

    if (!targets.unknown.empty()) {
        return finish(LawVerdict::t_not_proven);
    }

    entry.targets.assign(targets.decls.begin(), targets.decls.end());

    // a law at carriers is about its target's instances there, which its claim reached
    std::vector<const AST::ComplexType *> carriers;

    for (const AST::ValueType &argument : law.instantiation_args) {
        AST::law_carriers_in(argument, carriers);
    }

    // an instance another law reached is that law's: only what this one's own terms reach is its target
    const std::set<Proof::function_id_t> own = functions_reached(terms);

    const auto is_reached = [&](const AST::FunctionDeclNode *instance) {
        const std::optional<Proof::function_id_t> id = _translator.function_id(instance);
        return id.has_value() && own.contains(*id);
    };

    if (!carriers.empty()) {
        std::vector<const AST::FunctionDeclNode *> reached;

        const auto at_these = [&](const AST::FunctionDeclNode *instance) {
            std::vector<const AST::ComplexType *> held;

            for (const AST::ValueType &argument : instance->instantiation_args) {
                AST::law_carriers_in(argument, held);
            }

            return std::any_of(held.begin(), held.end(), [&](const AST::ComplexType *carrier) {
                return std::find(carriers.begin(), carriers.end(), carrier) != carriers.end();
            });
        };

        for (const AST::FunctionDeclNode *target : entry.targets) {
            if (!target->is_generic()) {
                reached.push_back(target);
                continue;
            }

            for (const AST::FunctionDeclNode *instance : target->instances) {
                if (at_these(instance) && is_reached(instance)) {
                    reached.push_back(instance);
                }
            }
        }

        if (!reached.empty()) {
            entry.targets = std::move(reached);
        }
    }
    else {
        // a law about one instance of a generic function is about that instance, which its claim reached
        std::vector<const AST::FunctionDeclNode *> reached;

        for (const AST::FunctionDeclNode *target : entry.targets) {
            if (!target->is_generic()) {
                reached.push_back(target);
                continue;
            }

            for (const AST::FunctionDeclNode *instance : target->instances) {
                if (!AST::is_over_law_carrier(*instance) && is_reached(instance)) {
                    reached.push_back(instance);
                }
            }
        }

        if (!reached.empty()) {
            entry.targets = std::move(reached);
        }
    }

    // what keeps each premise and the claim defined, by the line of the kernel's statement that owes it
    entry.conditions = std::vector<std::vector<AST::DefinednessCondition>>(terms.premises.size() + 1);

    for (const AST::DefinednessCondition &condition : terms.conditions) {
        entry.conditions[std::min(condition.premises, terms.premises.size())].push_back(condition);
    }

    // read, so a proof can apply it, and never proven. what it says has to read as defined as written
    if (AST::law_is_axiom(law)) {
        for (const AST::DefinednessCondition &condition : terms.conditions) {
            Proof::Context given(_store);

            for (size_t k = 0; k < condition.premises && k < terms.premises.size(); k++) {
                given.assume(terms.premises[k]);
            }

            if (given.normalize(condition.holds) != _store.true_term()) {
                report_undefined(name, name_token, condition);
                return finish(LawVerdict::t_not_proven);
            }
        }

        return finish(LawVerdict::t_assumed);
    }

    if (law.proof_decl == nullptr || law.proof_decl->body == nullptr) {
        // values that break it, for the kernel to confirm. whether it holds is the kernel's alone. a law
        // under its constraint's laws, kept or left out, is broken only by values they allow, which no
        // evaluation reads
        const auto constrained = _assumptions.find(&law);
        const bool assuming = constrained != _assumptions.end() && !constrained->second.empty();
        const Proof::Outcome outcome = !assuming ? _prover.refute(terms.premises, terms.claim) : Proof::Outcome {};
        entry.suspect_vacuous = outcome.vacuous;

        if (outcome.refuted) {
            entry.counterexample = outcome.counterexample;
            entry.counterexample_text = outcome.detail;
            return finish(LawVerdict::t_refuted);
        }

        Proof::Context context(_store);

        for (term_id_t premise : terms.premises) {
            context.assume(premise);
        }

        const std::string advice = inherited
            ? fmt::format(
                "write `law {} {{ }}` in the type's body to split the cases this is stuck on, or to apply another law",
                AST::law_display_name(law)
            )
            : "a proof body can split the cases this is stuck on, or apply another law";

        const std::vector<AST::DefinednessCondition> &claim = entry.conditions.back();

        // the claim, as the premises read it. one they read as true is short of a value. rendered only where
        // a stop says it, a claim's normal form being large where its law is
        const term_id_t read = context.normalize(terms.claim);
        const term_id_t whole = terms.claim;
        const AST::InvariantObligation *invariant = inherited ? site->second.invariant : nullptr;

        entry.steps[&entry.hint] = [this, module, where = at(name_token), name, name_token, advice, claim, read, whole, invariant](
            const Compiler::KernelStop &stop
        ) {
            _module = module;
            const std::string goal = read == _store.true_term()
                ? fmt::format("that {} has a value", _store.render(whole))
                : _store.render(read);

            if (stop.what == "defined" && stop.index < claim.size()) {
                report_undefined(name, name_token, claim[stop.index]);
                return;
            }

            if (invariant != nullptr) {
                report<AST::Issue::InvariantNotEstablished>(
                    where,
                    AST::invariant_producer_words(*invariant),
                    invariant->type->name.value_or("<anonymous>"),
                    AST::law_display_name(*invariant->invariant),
                    goal
                );
                return;
            }

            report<AST::Issue::LawNotProven>(where, name, goal, advice);
        };

        entry.for_kernel = true;
        return finish(LawVerdict::t_not_proven);
    }

    const AST::FunctionDeclNode &proof = *law.proof_decl;

    // a conformer's proof takes the law's parameters through its conformance, bound by position below
    const bool same_parameters = proof.args.size() == law.args.size()
        && std::equal(proof.args.begin(), proof.args.end(), law.args.begin(), [](const auto *mine, const auto *theirs) {
            return mine != nullptr && theirs != nullptr && mine->type() == theirs->type();
        });

    if (!same_parameters) {
        std::string wanted;

        for (const AST::VarDeclNode *parameter : law.args) {
            wanted += (wanted.empty() ? "" : ", ") + parameter->type().get_type_desciption() + " $" + parameter->name();
        }

        report<AST::Issue::ProofParametersDiffer>(
            at(AST::law_name_token(proof)),
            name,
            wanted
        );

        return finish(LawVerdict::t_not_proven);
    }

    Proof::Context context(_store);

    for (term_id_t premise : terms.premises) {
        context.assume(premise);
    }

    entry.suspect_vacuous = context.inconsistent();

    LawTranslator::Bindings env;

    for (size_t i = 0; i < proof.args.size() && i < terms.parameters.size(); i++) {
        env.emplace(proof.args[i], terms.parameters[i]);
    }

    Run run { &law, name, &terms, name_token, &entry, std::nullopt, {} };

    // a proof in shape is the kernel's to check, step by step
    const size_t errors = _bundle.collector.error_count();
    const bool walked = walk(proof.body->children, 0, nullptr, context, env, run, name_token, &entry.hint);
    entry.for_kernel = walked && _bundle.collector.error_count() == errors;
    _module = module;

    return finish(LawVerdict::t_not_proven);
}

std::unordered_map<const AST::FunctionDeclNode *, Compiler::LawChecker::Identity> Compiler::LawChecker::identities()
{
    Compiler::KernelStatement statement(_store);
    std::vector<const AST::FunctionDeclNode *> laws;

    for (const AST::FunctionDeclNode *law : _finished) {
        const Entry &entry = _entries.at(law);

        if (entry.verdict == LawVerdict::t_assumed && entry.terms.has_value()) {
            statement.add_axiom(entry.name, law, entry.terms.value());
        }
    }

    // an axiom has a specification too, and changing one is a change to every law it constrains
    for (const AST::FunctionDeclNode *law : _finished) {
        const Entry &entry = _entries.at(law);

        if (entry.terms.has_value()) {
            Compiler::KernelLaw added { entry.name, law, &entry.terms.value(), {}, target_ids(entry), {} };

            // what it assumes of every type is part of what it says
            for (const AST::LawTerms &assumed : entry.assumed) {
                added.assumed.push_back(&assumed);
            }

            statement.add_law(std::move(added));
            laws.push_back(law);
        }
    }

    std::unordered_map<const AST::FunctionDeclNode *, Identity> out;

    for (size_t i = 0; i < laws.size(); i++) {
        Identity identity;
        identity.parts = statement.specification_parts(i);
        identity.verification = statement.verification_identity(i, Compiler::k_kernel_version);
        identity.axioms = statement.axioms_of(i);

        for (const AST::FunctionDeclNode *target : _entries.at(laws[i]).targets) {
            identity.targets.push_back(target->func_name());
        }

        for (const AST::FunctionDeclNode *stated : _entries.at(laws[i]).assumed_decls) {
            identity.assumes.push_back(AST::law_qualified_name(*stated));
        }

        out.emplace(laws[i], std::move(identity));
    }

    return out;
}

const char *Compiler::law_vacuity_text(Compiler::LawVacuity vacuity)
{
    switch (vacuity) {
        case LawVacuity::t_none: return "";
        case LawVacuity::t_satisfiable: return "satisfiable";
        case LawVacuity::t_unknown: return "unknown";
        case LawVacuity::t_vacuous: return "vacuous";
    }

    return "";
}

namespace
{
    typedef Compiler::LawChecker LawChecker;

    // each law at the arguments it is assumed at, those the program has an instance of
    std::vector<const AST::FunctionDeclNode *> assumed_instances(
        const std::vector<std::pair<AST::FunctionDeclNode *, std::vector<AST::ValueType>>> &assumed
    )
    {
        std::vector<const AST::FunctionDeclNode *> found;

        for (const auto &[stated, arguments] : assumed) {
            if (const AST::FunctionDeclNode *applied = stated->instance_for(arguments)) {
                found.push_back(applied);
            }
        }

        return found;
    }

    // the `unsafe law` a conformer wrote for an inherited law, if it wrote one
    const AST::TypeDeclNode::LawWaiver *waiver_for(const AST::LawObligation &obligation)
    {
        const auto &waivers = obligation.conformer->law_waivers;
        const std::string name = AST::law_display_name(*obligation.law);
        const auto waiver = std::find_if(waivers.begin(), waivers.end(), [&](const auto &written) {
            return written.law == name;
        });

        return waiver != waivers.end() ? &*waiver : nullptr;
    }

    // a law's tokens as written, attributes and proof with it, wherever in its file it stands
    std::string source_of_law(const AST::FunctionDeclNode &law)
    {
        const TokenReference at = law.declaration_site_token();
        const TokenCollection &tokens = at.get_collection_ref();
        std::string text;

        for (const auto &[begin, end] : Parser::law_token_ranges(tokens)) {
            if (at.get_handle() < begin || at.get_handle() >= end) {
                continue;
            }

            for (size_t i = begin; i < end; i++) {
                text += (text.empty() ? "" : " ") + tokens.token_values[i];
            }
        }

        return text;
    }

    // every law of a program, owed, read, certified and settled in that order. what one step finds the later
    // ones read, and each says no more than the ones before allow
    class LawRunSession
    {
    public:
        LawRunSession(AST::Bundle &bundle, const Compiler::LawRun &run) :
            _bundle(bundle),
            _run(run),
            _unseen(bundle),
            _checker(bundle),
            _obligations(AST::law_obligations(bundle)),
            _generic_laws(AST::generic_law_instances(bundle)),
            _calls(bundle, _checker.borrows())
        {
        }

        std::vector<Compiler::LawResult> prove();

    private:
        // what a law at carriers assumed, owed of every type of the program in its range: each instance, by the
        // result it is owed for, checked in this run whoever declared the type
        struct RangeDue
        {
            size_t result = 0;
            const AST::FunctionDeclNode *law = nullptr;
            std::string type;
            std::string stated;

            // the law is owed that an answer of the type has a value, not a law of its constraint
            bool total = false;
        };

        // each kind of law read, a result each
        void check_declared();
        void check_inherited();
        void check_generic();
        void check_invariants();

        // every site first: a proof may apply a law that is checked later
        void owe_sites();
        void owe_invariants();

        // an unchecked module's laws and obligations, as far as a law here reaches them
        void check_lent();

        // which invariants stand once the kernel has answered
        void find_other_writers();
        void find_filled_tables();
        void settle_invariants();

        // each result, from what the kernel said down to what the program allows
        void settle_results();
        void settle_range(size_t i);
        void settle_rests_on(size_t i);
        void settle_waiver(size_t i);
        void settle_call_sites();
        void check_locks();

        void add(Compiler::LawResult result, const AST::FunctionDeclNode *law, const AST::Module *module, AST::CodeRef site);

        // the law that an answer of a type in range has a value wherever it is handed one
        const AST::FunctionDeclNode *total_law(
            const LawChecker::OwedTotal &total,
            const AST::FunctionDeclNode &instance,
            AST::Module &module,
            const TokenReference &token
        );

        // false with `missing` set where a type in range is outside it for what the law read, else each answer
        // it reached owes a value at every type in range
        bool owe_totals(
            size_t result,
            const AST::FunctionDeclNode &instance,
            const std::vector<AST::ValueType> &carriers,
            AST::Module &module,
            const TokenReference &token,
            std::string &missing
        );

        // false with `missing` set where a type in range has no instance of a law to check
        bool owe_in_range(
            size_t result,
            const AST::FunctionDeclNode &instance,
            const std::vector<AST::ValueType> &carriers,
            const AST::Module *module,
            const TokenReference &token,
            std::string &missing
        );

        // what a minted obligation at carriers needs of the types in its range
        void range_of_minted(size_t i);

        LawVerdict verdict_of(const AST::FunctionDeclNode *law) const;

        // a law as what rests on it reads it: not proven where it took an invariant that is not established,
        // an obligation's own type aside, which is the induction it is
        LawVerdict effective(const AST::FunctionDeclNode *law) const;

        // one at carriers holds only where every type in range has what it read
        bool holds_in_range(const AST::FunctionDeclNode *law) const;

        // whether a type of the program keeps every law assumed of a carrier: where one does, they do not
        // contradict each other. true of a carrier nothing is assumed of
        bool kept_by_a_type(const AST::ValueType &carrier, const AST::FunctionDeclNode &instance) const;

        AST::Bundle &_bundle;
        const Compiler::LawRun &_run;

        // what a framework's image defines has no body while this lives
        const AST::UnseenCode _unseen;
        LawChecker _checker;
        Compiler::LawObligationMint _mint;

        // the results, and what each is of
        std::vector<Compiler::LawResult> _results;
        std::vector<const AST::FunctionDeclNode *> _laws;
        std::vector<const AST::Module *> _modules;
        std::vector<std::optional<AST::CodeRef>> _sites;

        const std::vector<AST::LawObligation> _obligations;
        const std::vector<AST::GenericLawInstance> _generic_laws;

        // the interface's law of each inherited result
        std::vector<std::pair<size_t, const AST::FunctionDeclNode *>> _inherited;

        std::vector<RangeDue> _range_due;

        // what each law about every type was proven at, by its result
        std::unordered_map<size_t, std::vector<AST::ValueType>> _proven_at;

        // results a type in range refused, which no verdict of the kernel's changes
        std::unordered_set<size_t> _refused_in_range;

        // what a law about every type says nothing of: a type in range that waived a law it assumed
        std::unordered_map<size_t, std::vector<std::string>> _waived_in_range;

        // every producer of a type with an invariant owes it, as a law minted for the run and forgotten after
        std::vector<AST::InvariantObligation> _owed_invariants;
        std::vector<const AST::FunctionDeclNode *> _minted;
        std::unordered_map<const AST::FunctionDeclNode *, const AST::ComplexType *> _obligation_type;

        // a generic struct's obligation at its carriers holds of each type in range only as a generic law does
        std::vector<std::vector<AST::ValueType>> _minted_carriers;
        std::unordered_map<const AST::FunctionDeclNode *, std::vector<const AST::FunctionDeclNode *>> _carrier_totals;
        std::unordered_set<const AST::FunctionDeclNode *> _carrier_outside;

        LawChecker::Verdicts _verdicts;
        LawChecker::Identities _identities;
        Compiler::LawCallSites _calls;

        // what a law took its parameters to keep holds of every value only where every producer keeps it
        std::unordered_map<const AST::ComplexType *, const AST::InvariantObligation *> _unestablished;
        std::unordered_map<const AST::ComplexType *, const AST::KeptBorrow *> _written_from_outside;
        std::unordered_map<const AST::ComplexType *, const AST::AttrPlan *> _made_by_table;

        std::unordered_map<size_t, Compiler::KernelStatement::SpecificationParts> _parts;
    };

    std::vector<Compiler::LawResult> LawRunSession::prove()
    {
        check_declared();
        owe_sites();
        check_inherited();
        check_generic();
        owe_invariants();
        check_invariants();
        check_lent();

        _identities = _checker.identities();
        _checker.certify(_verdicts, _run, _identities);

        find_other_writers();
        find_filled_tables();
        settle_invariants();
        settle_results();
        settle_call_sites();
        check_locks();

        _mint.forget(_bundle);
        return std::move(_results);
    }

    void LawRunSession::add(Compiler::LawResult result, const AST::FunctionDeclNode *law, const AST::Module *module, AST::CodeRef site)
    {
        _results.push_back(std::move(result));
        _laws.push_back(law);
        _modules.push_back(module);
        _sites.push_back(std::move(site));
    }

    const AST::FunctionDeclNode *LawRunSession::total_law(
        const LawChecker::OwedTotal &total,
        const AST::FunctionDeclNode &instance,
        AST::Module &module,
        const TokenReference &token
    )
    {
        const Compiler::LawObligationMint::Minted made = _mint.total(total.type, *total.answer, instance, module, token);

        if (made.is_new) {
            _checker.owe(*made.law, { &module, token, made.name, nullptr, nullptr });
            _checker.check(*made.law);
        }

        return made.law;
    }

    bool LawRunSession::owe_totals(
        size_t result,
        const AST::FunctionDeclNode &instance,
        const std::vector<AST::ValueType> &carriers,
        AST::Module &module,
        const TokenReference &token,
        std::string &missing
    )
    {
        std::vector<LawChecker::OwedTotal> owed;

        if (const auto outside = _checker.outside_generic_range(carriers, &instance, &owed)) {
            missing = fmt::format("'{}' is outside its range: {}", outside->type, outside->reason);
            return false;
        }

        for (const LawChecker::OwedTotal &total : owed) {
            const AST::FunctionDeclNode *law = total_law(total, instance, module, token);
            _range_due.push_back(RangeDue { result, law, total.type, total.answer->func_name(), true });
        }

        return true;
    }

    bool LawRunSession::owe_in_range(
        size_t result,
        const AST::FunctionDeclNode &instance,
        const std::vector<AST::ValueType> &carriers,
        const AST::Module *module,
        const TokenReference &token,
        std::string &missing
    )
    {
        std::vector<const AST::FunctionDeclNode *> templates;

        for (const AST::FunctionDeclNode *assumed : _checker.assumed_laws(instance)) {
            templates.push_back(assumed->template_or_self());
        }

        for (const AST::ValueType &carrier : carriers) {
            if (!carrier.has_complex_type()) {
                continue;
            }

            for (const AST::LawRangeMember &member : AST::law_carrier_range(_bundle, *carrier.get_complex_type())) {
                for (const auto &[stated, arguments] : member.assumed) {
                    if (std::find(templates.begin(), templates.end(), stated) == templates.end()) {
                        continue;
                    }

                    // a waiver voids the law of that type, as it says
                    const AST::TypeDeclNode *declaration = member.declared != nullptr ? member.declared->declaration : nullptr;

                    if (declaration != nullptr) {
                        const std::string written = AST::law_display_name(*stated);
                        const auto &waivers = declaration->law_waivers;

                        if (std::any_of(waivers.begin(), waivers.end(), [&](const auto &one) { return one.law == written; })) {
                            std::vector<std::string> &said = _waived_in_range[result];
                            const std::string waived = fmt::format("{}, which waives '{}'", member.name, written);

                            if (std::find(said.begin(), said.end(), waived) == said.end()) {
                                said.push_back(waived);
                            }

                            continue;
                        }
                    }

                    const AST::FunctionDeclNode *at = stated->instance_for(arguments);

                    if (at == nullptr) {
                        missing = fmt::format("its law '{}' was never made at '{}'", AST::law_display_name(*stated), member.name);
                        return false;
                    }

                    if (!_checker.has_checked(*at)) {
                        _checker.owe(*at, {
                            module,
                            token,
                            fmt::format("{}::{}", member.name, AST::law_display_name(*stated)),
                            member.declared,
                            nullptr
                        });
                    }

                    _checker.check(*at);
                    _range_due.push_back(RangeDue { result, at, member.name, AST::law_display_name(*stated) });
                }
            }
        }

        return true;
    }

    void LawRunSession::check_declared()
    {
        for (auto &module : _bundle.modules) {
            for (AST::File &file : module->files()) {
                if (file.root == nullptr) {
                    continue;
                }

                for (const AST::NodeReference &child : file.root->children) {
                    if (!child.has_type<AST::FunctionDeclNode>() || !child.get<AST::FunctionDeclNode>().is_law()) {
                        continue;
                    }

                    const AST::FunctionDeclNode &law = child.get<AST::FunctionDeclNode>();

                    // an interface's law is checked per conformer, and an instance where it is applied. an
                    // invariant is a premise, owed by its type's producers
                    if (law.is_generic() || law.template_ref != nullptr || AST::law_is_invariant(law)) {
                        continue;
                    }

                    // an unchecked module's axiom stays for a checked law to apply, and is not its result
                    // checked only when applied, so it moves no other law's terms
                    if (!module->checks_laws) {
                        continue;
                    }

                    Compiler::LawResult result;
                    result.module = module->name;
                    result.file = file.get_path().filename().string();
                    result.name = AST::law_qualified_name(law);
                    result.verdict = _checker.check(law);

                    add(std::move(result), &law, module.get(), AST::CodeRef { module.get(), AST::law_name_token(law).make_slice() });
                }
            }
        }
    }

    void LawRunSession::owe_sites()
    {
        for (const AST::LawObligation &obligation : _obligations) {
            if (const AST::FunctionDeclNode *instance = obligation.law->instance_for(obligation.arguments);
                instance != nullptr && !obligation.arguments.empty()) {
                // a generic conformer's holds under what its parameters' constraints state
                if (!obligation.assumed.empty()) {
                    _checker.assume(*instance, assumed_instances(obligation.assumed));
                }

                _checker.owe(*instance, {
                    obligation.module,
                    obligation.conformer->name_token.value(),
                    AST::law_obligation_name(obligation),
                    &obligation.conformer->complex_type(),
                    waiver_for(obligation)
                });
            }
        }

        // and what each generic law holds under: one at the same carriers may apply it before its own turn
        for (const AST::GenericLawInstance &generic : _generic_laws) {
            const AST::FunctionDeclNode *instance =
                generic.arguments.empty() ? nullptr : generic.law->instance_for(generic.arguments);

            if (instance == nullptr) {
                continue;
            }

            _checker.assume(*instance, assumed_instances(generic.assumed));
        }
    }

    void LawRunSession::check_inherited()
    {
        for (const AST::LawObligation &obligation : _obligations) {
            _inherited.emplace_back(_results.size(), obligation.law);
            const AST::File *file = obligation.conformer->complex_type().declared_in.file;

            Compiler::LawResult result;
            result.module = obligation.module->name;
            result.file = file != nullptr ? file->get_path().filename().string() : "";
            result.name = AST::law_obligation_name(obligation);

            const AST::FunctionDeclNode *instance =
                obligation.arguments.empty() ? nullptr : obligation.law->instance_for(obligation.arguments);

            if (instance == nullptr) {
                result.verdict = LawVerdict::t_unchecked;
                result.detail = obligation.unchecked;
            }
            else if (const auto outside = _checker.outside_generic_range(obligation.arguments)) {
                // a generic conformer's law is about every type its parameters stand for, as a generic law is
                _bundle.collector.collect_issue<AST::Issue::LawGenericTypeOutside>(
                    AST::CodeRef { obligation.module, obligation.conformer->name_token->make_slice() },
                    AST::law_obligation_name(obligation),
                    outside->type,
                    outside->reason
                );
                result.verdict = LawVerdict::t_unprovable;
                result.detail = outside->reason;
                _refused_in_range.insert(_results.size());
            }
            else {
                result.verdict = _checker.check(*instance);

                if (result.verdict == LawVerdict::t_unprovable && instance->proof_decl == nullptr) {
                    result.verdict = LawVerdict::t_unchecked;
                    result.detail = _checker.refusal_of(*instance);
                }

                std::string missing;

                if (!obligation.assumed.empty()
                    && !owe_in_range(_results.size(), *instance, obligation.carriers, obligation.module, obligation.conformer->name_token.value(), missing)) {
                    result.verdict = LawVerdict::t_unprovable;
                    result.detail = missing;
                    _refused_in_range.insert(_results.size());
                }
                else if (_proven_at.emplace(_results.size(), obligation.carriers); !owe_totals(_results.size(), *instance, obligation.carriers, *obligation.module, obligation.conformer->name_token.value(), missing)) {
                    _bundle.collector.collect_issue<AST::Issue::GenericError>(
                        AST::CodeRef { obligation.module, obligation.conformer->name_token->make_slice() },
                        fmt::format(
                            "The law '{}' is about every type its parameters stand for, and it cannot be read that way: {}.",
                            AST::law_obligation_name(obligation),
                            missing
                        )
                    );
                    result.verdict = LawVerdict::t_unprovable;
                    result.detail = missing;
                    _refused_in_range.insert(_results.size());
                }
            }

            // what the fragment cannot read fails, unless the conformer waived it
            if (result.verdict == LawVerdict::t_unchecked) {
                if (const AST::TypeDeclNode::LawWaiver *waiver = waiver_for(obligation)) {
                    result.verdict = LawVerdict::t_waived;
                    result.detail = waiver->reason;
                }
                else {
                    _bundle.collector.collect_issue<AST::Issue::LawObligationUnchecked>(
                        AST::CodeRef { obligation.module, obligation.conformer->name_token->make_slice() },
                        obligation.conformer->namespaced_type_name(),
                        AST::law_display_name(*obligation.law),
                        result.detail
                    );
                }
            }

            add(std::move(result), instance, obligation.module, AST::CodeRef { obligation.module, obligation.conformer->name_token->make_slice() });
        }
    }

    void LawRunSession::check_generic()
    {
        // a generic law, proven once at its carriers under what their constraints state
        for (const AST::GenericLawInstance &generic : _generic_laws) {
            const AST::File *file = generic.law->declared_in.file;

            Compiler::LawResult result;
            result.module = generic.module->name;
            result.file = file != nullptr ? file->get_path().filename().string() : "";
            result.name = AST::law_qualified_name(*generic.law);

            const AST::FunctionDeclNode *instance =
                generic.arguments.empty() ? nullptr : generic.law->instance_for(generic.arguments);

            if (instance == nullptr) {
                result.verdict = LawVerdict::t_unprovable;
                result.detail = generic.unchecked;

                _bundle.collector.collect_issue<AST::Issue::GenericError>(
                    AST::CodeRef { generic.module, AST::law_name_token(*generic.law).make_slice() },
                    fmt::format(
                        "The law '{}' is about every type its parameters stand for, and it cannot be read that way: {}.",
                        AST::law_display_name(*generic.law),
                        generic.unchecked.empty() ? "nothing stands in for them" : generic.unchecked
                    )
                );
            }
            else {
                // what it says of every type is said of each type of this program in its range, or of none
                if (const auto outside = _checker.outside_generic_range(generic.arguments)) {
                    _bundle.collector.collect_issue<AST::Issue::LawGenericTypeOutside>(
                        AST::CodeRef { generic.module, AST::law_name_token(*generic.law).make_slice() },
                        AST::law_display_name(*generic.law),
                        outside->type,
                        outside->reason
                    );
                    result.verdict = LawVerdict::t_unprovable;
                    result.detail = outside->reason;
                    _refused_in_range.insert(_results.size());
                }
                else {
                    result.verdict = _checker.check(*instance);

                    std::string missing;
                    _proven_at.emplace(_results.size(), generic.arguments);

                    const TokenReference &name = AST::law_name_token(*generic.law);

                    if ((!generic.assumed.empty() && !owe_in_range(_results.size(), *instance, generic.arguments, generic.module, name, missing))
                        || !owe_totals(_results.size(), *instance, generic.arguments, *generic.module, name, missing)) {
                        _bundle.collector.collect_issue<AST::Issue::GenericError>(
                            AST::CodeRef { generic.module, AST::law_name_token(*generic.law).make_slice() },
                            fmt::format(
                                "The law '{}' is about every type its parameters stand for, and it cannot be read that way: {}.",
                                AST::law_display_name(*generic.law),
                                missing
                            )
                        );
                        result.verdict = LawVerdict::t_unprovable;
                        result.detail = missing;
                        _refused_in_range.insert(_results.size());
                    }
                }
            }

            add(std::move(result), instance, generic.module, AST::CodeRef { generic.module, AST::law_name_token(*generic.law).make_slice() });
        }
    }

    void LawRunSession::owe_invariants()
    {
        _owed_invariants = AST::invariant_obligations(_bundle);

        for (const AST::InvariantObligation &obligation : _owed_invariants) {
            const Compiler::LawObligationMint::Minted made = _mint.invariant(obligation);
            const AST::FunctionDeclNode &law = *made.law;

            _minted.push_back(&law);
            _obligation_type.emplace(&law, obligation.type);
            _checker.owe(law, { obligation.module, law.declaration_token.value(), made.name, nullptr, nullptr, &obligation });

            // a generic struct's at its carriers is owed under what their constraints state
            std::vector<const AST::ComplexType *> held;

            for (const AST::ValueType &argument : obligation.type->instantiation_args) {
                AST::law_carriers_in(argument, held);
            }

            _minted_carriers.emplace_back();

            if (!held.empty()) {
                std::vector<AST::ValueType> carriers;

                for (const AST::ComplexType *carrier : held) {
                    carriers.push_back(AST::ValueType::make_struct(const_cast<AST::ComplexType *>(carrier)));
                }

                _minted_carriers.back() = carriers;

                _checker.assume(law, assumed_instances(AST::law_carrier_assumptions(carriers)));
            }
        }
    }

    void LawRunSession::range_of_minted(size_t i)
    {
        const AST::FunctionDeclNode *law = _minted[i];

        if (_minted_carriers[i].empty() || _carrier_totals.contains(law) || _carrier_outside.contains(law)) {
            return;
        }

        std::vector<LawChecker::OwedTotal> owed;

        if (_checker.outside_generic_range(_minted_carriers[i], law, &owed)) {
            _carrier_outside.insert(law);
            return;
        }

        std::vector<const AST::FunctionDeclNode *> &totals = _carrier_totals[law];

        for (const LawChecker::OwedTotal &total : owed) {
            totals.push_back(total_law(total, *law, *_owed_invariants[i].module, law->declaration_token.value()));
        }
    }

    void LawRunSession::check_invariants()
    {
        // a checked module's are its results
        for (size_t i = 0; i < _owed_invariants.size(); i++) {
            const AST::InvariantObligation &obligation = _owed_invariants[i];

            if (!obligation.module->checks_laws) {
                continue;
            }

            const AST::File *file = obligation.type->template_or_self()->declared_in.file;

            Compiler::LawResult result;
            result.module = obligation.module->name;
            result.file = file != nullptr ? file->get_path().filename().string() : "";
            result.name = AST::invariant_obligation_name(obligation);
            result.verdict = _checker.check(*_minted[i]);
            range_of_minted(i);
            _proven_at.emplace(_results.size(), _minted_carriers[i]);

            if (result.verdict == LawVerdict::t_unprovable) {
                result.verdict = LawVerdict::t_unchecked;
                result.detail = _checker.refusal_of(*_minted[i]);

                _bundle.collector.collect_issue<AST::Issue::InvariantObligationUnchecked>(
                    AST::CodeRef { obligation.module, _minted[i]->declaration_token->make_slice() },
                    AST::invariant_producer_words(obligation),
                    obligation.type->name.value_or("<anonymous>"),
                    AST::law_display_name(*obligation.invariant),
                    result.detail
                );
            }

            add(std::move(result), _minted[i], obligation.module, AST::CodeRef { obligation.module, _minted[i]->declaration_token->make_slice() });
        }
    }

    void LawRunSession::check_lent()
    {
        // an unchecked module's axiom about a reached intrinsic, and its law about a reached function, lent
        // to the laws checked here, until nothing more is reached. and every obligation of a type a law took
        // an invariant of, or of a producer one reached: what it rests on, and what it may read at a call
        for (bool grew = true; grew;) {
            grew = false;

            const std::set<const AST::ComplexType *> assumed = _checker.assumed_types();

            for (size_t i = 0; i < _owed_invariants.size(); i++) {
                const AST::FunctionDeclNode *producer = _owed_invariants[i].producer.decl;

                if (_checker.has_checked(*_minted[i])) {
                    continue;
                }

                if (assumed.contains(_owed_invariants[i].type) || (producer != nullptr && _checker.has_read(producer))) {
                    _checker.check(*_minted[i]);
                    range_of_minted(i);
                    grew = true;
                }
            }

            for (auto &module : _bundle.modules) {
                if (module->checks_laws) {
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

                        const AST::FunctionDeclNode &law = child.get<AST::FunctionDeclNode>();

                        if (!law.is_law() || law.is_generic() || law.template_ref != nullptr || _checker.has_checked(law)
                            || AST::law_is_invariant(law)) {
                            continue;
                        }

                        const bool reached = AST::law_is_axiom(law) ? _checker.reaches_a_callee_of(law) : _checker.reaches_its_target(law);

                        if (reached) {
                            _checker.check(law);
                            grew = true;
                        }
                    }
                }
            }
        }
    }

    LawVerdict LawRunSession::verdict_of(const AST::FunctionDeclNode *law) const
    {
        const auto changed = _verdicts.find(law);
        return changed != _verdicts.end() ? changed->second : _checker.verdict_of(*law);
    }

    LawVerdict LawRunSession::effective(const AST::FunctionDeclNode *law) const
    {
        const LawVerdict verdict = verdict_of(law);

        if (verdict != LawVerdict::t_proven) {
            return verdict;
        }

        const auto own = _obligation_type.find(law);

        for (const AST::ComplexType *type : _checker.assumed_by(*law)) {
            if ((own == _obligation_type.end() || own->second != type) && _unestablished.contains(type)) {
                return LawVerdict::t_not_proven;
            }
        }

        return verdict;
    }

    bool LawRunSession::holds_in_range(const AST::FunctionDeclNode *law) const
    {
        const auto totals = _carrier_totals.find(law);

        return !_carrier_outside.contains(law)
            && (totals == _carrier_totals.end() || std::all_of(totals->second.begin(), totals->second.end(), [&](const AST::FunctionDeclNode *total) {
                return effective(total) == LawVerdict::t_proven;
            }));
    }

    bool LawRunSession::kept_by_a_type(const AST::ValueType &carrier, const AST::FunctionDeclNode &instance) const
    {
        std::vector<const AST::FunctionDeclNode *> assumed;

        for (const AST::FunctionDeclNode *one : _checker.assumed_laws(instance)) {
            assumed.push_back(one->template_or_self());
        }

        const auto stated = AST::law_carrier_assumptions({ carrier });
        const auto is_assumed = [&](const auto &law) { return std::ranges::find(assumed, law.first) != assumed.end(); };

        if (std::ranges::none_of(stated, is_assumed)) {
            return true;
        }

        const std::vector<AST::LawRangeMember> range = AST::law_carrier_range(_bundle, *carrier.get_complex_type());

        return std::ranges::any_of(range, [&](const AST::LawRangeMember &member) {
            return !member.assumed.empty() && std::ranges::all_of(member.assumed, [&](const auto &law) {
                if (!is_assumed(law)) {
                    return true;
                }

                const AST::FunctionDeclNode *at = law.first->instance_for(law.second);

                // one no law of this run owed is not looked into
                return at != nullptr && (!_checker.has_checked(*at) || effective(at) == LawVerdict::t_proven);
            });
        });
    }

    void LawRunSession::find_other_writers()
    {
        // a producer is read as the only way into what its value stores. a program with another one breaks the
        // invariant at whatever type it is written for
        for (const AST::InvariantObligation &owed : _owed_invariants) {
            const AST::ComplexType *written = owed.type->template_or_self();

            if (_written_from_outside.contains(written)) {
                continue;
            }

            if (const AST::KeptBorrow *kept = _calls.writes_into(AST::ValueType::make_complex(owed.type))) {
                _written_from_outside.emplace(written, kept);

                _bundle.collector.collect_issue<AST::Issue::LawBorrowKeptPastMove>(
                    AST::CodeRef { owed.module, owed.invariant->name_token.value().make_slice() },
                    fmt::format(
                        "The invariant '{}' of '{}' holds while only its own members write what it stores",
                        AST::law_display_name(*owed.invariant),
                        owed.type->name.value_or("<anonymous>")
                    ),
                    kept->holder,
                    kept->left_by_method,
                    Compiler::LawCallSites::token_of(*kept)
                );
            }
        }
    }

    void LawRunSession::find_filled_tables()
    {
        // a row of `attr::of` is filled from what the tags say, and no constructor runs
        const AST::ContainerModels models(_bundle.collector.core_types, _bundle.collector.type_registry);
        std::map<std::string, const AST::AttrPlan *> tables;

        for (const auto &[key, plan] : _bundle.collector.attr_plans.entries) {
            if (!plan.rows.empty()) {
                tables.emplace(key, &plan);
            }
        }

        for (const AST::InvariantObligation &owed : _owed_invariants) {
            const AST::ValueType made = AST::ValueType::make_complex(owed.type);
            const auto table = std::ranges::find_if(tables, [&](const auto &one) {
                return AST::value_stores(one.second->schema.row_type, made, models);
            });

            if (table == tables.end() || !_made_by_table.emplace(owed.type->template_or_self(), table->second).second
                || !owed.module->checks_laws) {
                continue;
            }

            _bundle.collector.collect_issue<AST::Issue::GenericError>(
                AST::CodeRef { owed.module, owed.invariant->name_token.value().make_slice() },
                fmt::format(
                    "The invariant '{}' of '{}' is not shown of the rows of '{}': 'attr::of' fills each field from what the tag "
                    "says, and runs no constructor.",
                    AST::law_display_name(*owed.invariant),
                    owed.type->name.value_or("<anonymous>"),
                    table->second->attribute_name
                )
            );
        }
    }

    void LawRunSession::settle_invariants()
    {
        for (size_t i = 0; i < _owed_invariants.size(); i++) {
            const AST::ComplexType *owner = _owed_invariants[i].type->template_or_self();

            if ((_written_from_outside.contains(owner) || _made_by_table.contains(owner)) && verdict_of(_minted[i]) == LawVerdict::t_proven) {
                _verdicts[_minted[i]] = LawVerdict::t_not_proven;
            }
        }

        // until nothing more is unestablished: one type's obligations may rest on another's invariant
        for (bool grew = true; grew;) {
            grew = false;

            for (size_t i = 0; i < _owed_invariants.size(); i++) {
                if (_unestablished.contains(_owed_invariants[i].type)) {
                    continue;
                }

                const LawVerdict verdict = holds_in_range(_minted[i]) ? effective(_minted[i]) : LawVerdict::t_not_proven;

                if (verdict != LawVerdict::t_proven) {
                    _unestablished.emplace(_owed_invariants[i].type, &_owed_invariants[i]);
                    grew = true;
                }
            }
        }
    }

    void LawRunSession::settle_range(size_t i)
    {
        // a law at carriers holds of a type in its range only where what it assumed holds of that type
        if (_results[i].verdict == LawVerdict::t_proven) {
            for (const RangeDue &due : _range_due) {
                if (due.result != i) {
                    continue;
                }

                if (effective(due.law) == LawVerdict::t_proven) {
                    continue;
                }

                _results[i].verdict = LawVerdict::t_not_proven;
                _bundle.collector.collect_issue<AST::Issue::GenericError>(
                    _sites[i].value(),
                    due.total
                        ? fmt::format(
                            "The law '{}' reads its parameters' '{}' as having a value wherever it is handed one, and that is not "
                            "proven of '{}', a type of this program in their range.",
                            _results[i].name,
                            due.stated,
                            due.type
                        )
                        : fmt::format(
                            "The law '{}' assumes '{}' of every type its parameters stand for, and it is not proven of '{}', a type "
                            "of this program in their range.",
                            _results[i].name,
                            due.stated,
                            due.type
                        )
                );
                break;
            }
        }

        // an obligation at carriers holds of a type in range only where that type has what it read
        if (_results[i].verdict == LawVerdict::t_proven && _laws[i] != nullptr && !holds_in_range(_laws[i])) {
            _results[i].verdict = LawVerdict::t_not_proven;
        }
    }

    void LawRunSession::settle_rests_on(size_t i)
    {
        // an obligation is an implication whose failure is its own report
        if (_results[i].verdict == LawVerdict::t_proven && _laws[i] != nullptr && _laws[i]->owed_invariant == nullptr) {
            for (const AST::ComplexType *type : _checker.assumed_by(*_laws[i])) {
                const auto missing = _unestablished.find(type);

                if (missing == _unestablished.end()) {
                    continue;
                }

                _results[i].verdict = LawVerdict::t_not_proven;

                if (const auto outside = _written_from_outside.find(type->template_or_self()); outside != _written_from_outside.end()) {
                    _bundle.collector.collect_issue<AST::Issue::LawBorrowKeptPastMove>(
                        _sites[i].value(),
                        fmt::format(
                            "The law '{}' holds where its '{}' keeps the invariant '{}'",
                            _results[i].name,
                            type->name.value_or("<anonymous>"),
                            AST::law_display_name(*missing->second->invariant)
                        ),
                        outside->second->holder,
                        outside->second->left_by_method,
                        Compiler::LawCallSites::token_of(*outside->second)
                    );
                    break;
                }

                const auto table = _made_by_table.find(type->template_or_self());

                _bundle.collector.collect_issue<AST::Issue::LawRestsOnInvariant>(
                    _sites[i].value(),
                    _results[i].name,
                    type->name.value_or("<anonymous>"),
                    AST::law_display_name(*missing->second->invariant),
                    table != _made_by_table.end()
                        ? fmt::format("the table of '{}', which 'attr::of' fills with no constructor,", table->second->attribute_name)
                        : AST::invariant_producer_words(*missing->second)
                );
                break;
            }
        }
    }

    void LawRunSession::settle_waiver(size_t i)
    {
        if (const AST::TypeDeclNode::LawWaiver *waiver = _checker.waiver_of(_laws[i])) {
            if (_results[i].verdict == LawVerdict::t_waived) {
                _results[i].detail = waiver->reason;
            }

            if (_results[i].verdict == LawVerdict::t_proven) {
                _bundle.collector.collect_issue<AST::Issue::LawWaiverUnneeded>(
                    AST::CodeRef { _modules[i], waiver->token.make_slice() },
                    _results[i].name,
                    waiver->law
                );
            }
        }
    }

    void LawRunSession::settle_results()
    {
        for (size_t i = 0; i < _results.size(); i++) {
            if (const auto changed = _verdicts.find(_laws[i]); _laws[i] != nullptr && changed != _verdicts.end()
                && !_refused_in_range.contains(i)) {
                _results[i].verdict = changed->second;
            }

            settle_range(i);
            _checker.describe(_laws[i], _results[i]);

            if (const auto waived = _waived_in_range.find(i); waived != _waived_in_range.end()) {
                _results[i].waived_in_range = waived->second;
            }

            settle_rests_on(i);
            settle_waiver(i);

            if (const auto at = _proven_at.find(i); at != _proven_at.end() && _results[i].verdict == LawVerdict::t_proven) {
                _results[i].kept_by_no_type = !std::ranges::all_of(at->second, [&](const AST::ValueType &carrier) {
                    return kept_by_a_type(carrier, *_laws[i]);
                });
            }

            const auto identity = _laws[i] != nullptr ? _identities.find(_laws[i]) : _identities.end();

            if (identity != _identities.end()) {
                _results[i].specification = identity->second.parts.identity;
                _results[i].verification = identity->second.verification;
                _results[i].axioms = identity->second.axioms;
                _results[i].targets = identity->second.targets;
                _results[i].assumes = identity->second.assumes;
                _parts.emplace(i, identity->second.parts);
            }
        }
    }

    void LawRunSession::settle_call_sites()
    {
        // what a law says of a call holds of the program's only where its arguments are what the law reads: an
        // invariant's producer was read with them allowed to be one already
        std::vector<std::vector<const AST::FunctionDeclNode *>> called(_results.size());
        std::vector<const AST::FunctionDeclNode *> every_called;

        // the ones its statement calls itself, asked too whether one borrow of what is gone meets an allocation of
        // theirs: any borrow kept anywhere may be that one, so it is not asked of what a `law function` calls
        std::vector<const AST::FunctionDeclNode *> every_named;

        for (size_t i = 0; i < _results.size(); i++) {
            if (_results[i].verdict == LawVerdict::t_proven && _laws[i] != nullptr && _laws[i]->owed_invariant == nullptr) {
                called[i] = AST::law_subjects(_bundle, *_laws[i]);
                every_called.insert(every_called.end(), called[i].begin(), called[i].end());

                const std::vector<const AST::FunctionDeclNode *> named = AST::law_statement_callees(*_laws[i]);
                every_named.insert(every_named.end(), named.begin(), named.end());
            }
        }

        const auto overlapping = _calls.overlapping(every_called);

        auto joined = _calls.joined(every_named, true);
        joined.merge(_calls.joined(every_called, false));

        for (size_t i = 0; i < _results.size(); i++) {
            for (const AST::FunctionDeclNode *callee : called[i]) {
                if (const auto site = overlapping.find(callee); site != overlapping.end()) {
                    _bundle.collector.collect_issue<AST::Issue::LawArgumentsOverlap>(
                        _sites[i].value(),
                        _results[i].name,
                        callee->func_name(),
                        site->second
                    );
                    _results[i].verdict = LawVerdict::t_not_proven;
                    break;
                }

                if (const auto kept = joined.find(callee); kept != joined.end()) {
                    _bundle.collector.collect_issue<AST::Issue::LawBorrowKeptPastMove>(
                        _sites[i].value(),
                        fmt::format("The law '{}' reads the arguments of '{}' as storage of their own", _results[i].name, callee->func_name()),
                        kept->second->holder,
                        kept->second->left_by_method,
                        Compiler::LawCallSites::token_of(*kept->second)
                    );
                    _results[i].verdict = LawVerdict::t_not_proven;
                    break;
                }
            }
        }
    }

    void LawRunSession::check_locks()
    {
        // what a waiver leaves unproven: the law as it reads at the type, or as it is written where it does not
        std::unordered_map<size_t, std::string> waived;

        for (const auto &[i, law] : _inherited) {
            if (_results[i].verdict == LawVerdict::t_waived) {
                const auto known = _parts.find(i);
                waived.emplace(i, known != _parts.end() ? known->second.identity : source_of_law(*law));
            }
        }

        check_law_locks(_bundle, _results, _modules, _sites, _parts, waived, _run.approve_specifications, *_run.ledger);
    }
};

std::vector<Compiler::LawResult> Compiler::prove_laws(AST::Bundle &bundle, const LawRun &run)
{
    return LawRunSession(bundle, run).prove();
}
