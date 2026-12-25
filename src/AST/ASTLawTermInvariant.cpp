#include "AST/ASTLawTerm.h"

#include "AST/ASTInvariantEscape.h"
#include "AST/ASTLaw.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>

namespace
{
    typedef Proof::Sort Sort;
    typedef Proof::term_id_t term_id_t;
};

Proof::term_id_t AST::LawTranslator::memberwise(
    const AST::FunctionDeclNode &decl,
    const std::vector<Proof::term_id_t> &args,
    const AST::Node *at
)
{
    const ValueType returned = decl.get_return_type();
    ComplexType *owner = returned.get_complex_type();
    const Proof::datatype_id_t datatype = datatype_of(owner, at);

    std::vector<term_id_t> fields(owner->property_count(), Proof::k_no_term);

    for (size_t i = 0; i < decl.args.size() && i < args.size(); i++) {
        if (const auto *property = owner->find_property(decl.args[i]->name_full().substr(1))) {
            fields[property->index] = args[i];
        }
    }

    if (std::find(fields.begin(), fields.end(), Proof::k_no_term) != fields.end()) {
        refuse(fmt::format("'{}', built with a field its constructor fills in", returned.get_type_desciption()), at);
    }

    return _store->ctor(datatype, 0, std::move(fields));
}

std::vector<Proof::term_id_t> AST::LawTranslator::invariant_terms(
    AST::FunctionDeclNode &invariant,
    Proof::term_id_t value,
    bool owed
)
{
    // a loop the invariant reads is handed `$this` too, and assumes nothing of it there
    const bool reading = std::any_of(_frames.begin(), _frames.end(), [&](const Frame &frame) {
        return frame.decl == &invariant;
    });

    if (reading && !owed) {
        return {};
    }

    // a premise is left out where it cannot be read, which assumes less: only a claim needs one
    const std::optional<Proof::function_id_t> read = owed
        ? std::optional(function_of(&invariant, &invariant))
        : read_if_readable(&invariant);

    if (!read.has_value()) {
        return {};
    }

    const Proof::Function &function = _store->function(*read);
    Proof::Substitution replace;

    if (!function.params.empty()) {
        replace.emplace(function.params[0], value);
    }

    // what keeps it defined at this value, which a claim owes
    if (const auto conditions = _conditions.find(&invariant); owed && conditions != _conditions.end()) {
        for (DefinednessCondition condition : conditions->second) {
            condition.holds = _store->substitute(condition.holds, replace);
            require(std::move(condition));
        }
    }

    const term_id_t whole = _store->substitute(function.body, replace);

    if (owed) {
        return { whole };
    }

    // one fact per conjunct, as premises written one by one would be
    std::vector<term_id_t> conjuncts;
    std::vector<term_id_t> pending { whole };

    while (!pending.empty()) {
        const term_id_t term = pending.back();
        pending.pop_back();

        const Proof::Term node = _store->at(term);

        if (node.is_op(Proof::Op::t_and)) {
            pending.insert(pending.end(), node.args.rbegin(), node.args.rend());
            continue;
        }

        if (node.kind == Proof::TermKind::t_ite && node.args.size() == 3 && node.args[2] == _store->false_term()) {
            pending.push_back(node.args[1]);
            pending.push_back(node.args[0]);
            continue;
        }

        conjuncts.push_back(term);
    }

    return conjuncts;
}

AST::LawTerms AST::LawTranslator::obligation(const AST::FunctionDeclNode &law)
{
    FunctionDeclNode &invariant = *law.owed_invariant;
    FunctionDeclNode *producer = law.invariant_producer;
    ComplexType *owner = invariant.law_owner;

    // a generic struct's is owed at the type its receiver names
    if (!invariant.args.empty() && invariant.args[0] != nullptr) {
        const ValueType receiver = invariant.args[0]->type();
        const ValueType held = receiver.is_pointer() ? receiver.pointee() : receiver;

        if (held.has_complex_type() && held.get_complex_type() != nullptr) {
            owner = held.get_complex_type();
        }
    }
    const Node *at = producer != nullptr ? static_cast<const Node *>(producer) : &invariant;

    LawTerms terms;
    _sink = &terms.conditions;
    _assumed = &terms.assumed;

    const Sort sort = Sort::data(datatype_of(owner, at));
    term_id_t made = Proof::k_no_term;

    if (producer == nullptr) {
        _assumed = nullptr;
        made = zero_of(sort, at);
    }
    else {
        std::vector<term_id_t> args;

        for (const VarDeclNode *arg : producer->args) {
            const ValueType type = arg->type();

            // a receiver it writes through is the value it starts from
            const term_id_t param = BorrowQuestions::writes_through(type)
                ? _store->var(arg->name_full(), sort_of(type.pointee(), arg))
                : parameter(*arg, arg->name_full());

            terms.parameters.push_back(param);
            args.push_back(param);

            for (const term_id_t holds : window_invariant(param)) {
                terms.premises.push_back(holds);
            }
        }

        terms.handed = terms.premises.size();
        _assumed = nullptr;

        if (passed_over(*producer) == PassedOver::t_memberwise) {
            made = memberwise(*producer, args, at);
        }
        else {
            if (const std::optional<InvariantEscape> escape = invariant_escape(*producer, _stated)) {
                refuse(fmt::format(
                    "{} before '{}' holds of it again, so a value the invariant does not hold of is seen",
                    escape->what, law_display_name(invariant)
                ), escape->at);
            }

            const Proof::function_id_t id = function_of(producer, at);

            // a call that stops makes no value: owed only where it answers
            if (const auto conditions = _conditions.find(producer); conditions != _conditions.end()) {
                const std::vector<term_id_t> &params = _store->function(id).params;
                Proof::Substitution replace;

                for (size_t i = 0; i < params.size() && i < args.size(); i++) {
                    replace.emplace(params[i], args[i]);
                }

                // only a stop every build makes: past a debug-only check or an assertion a release build
                // goes on, with the value made as it is. it stopped where the ones before it held, and nowhere
                // else is anything known: a condition with no value is no stop
                term_id_t reached = _store->true_term();

                for (const DefinednessCondition &condition : conditions->second) {
                    const term_id_t holds = _store->substitute(condition.holds, replace);

                    if (!condition.every_build) {
                        reached = reached == _store->true_term() ? holds : _store->op(Proof::Op::t_and, Sort::boolean(), { reached, holds });
                        continue;
                    }

                    if (lacks_unsaid(holds)) {
                        continue;
                    }

                    if (reached == _store->true_term() || (!may_lack_value(holds) && open_cases(holds).empty())) {
                        terms.premises.push_back(holds);
                        terms.answered++;
                        continue;
                    }

                    if (!lacks_unsaid(reached)) {
                        terms.premises.push_back(_store->op(Proof::Op::t_or, Sort::boolean(), { _store->negate(reached), holds }));
                        terms.answered++;
                    }
                }
            }

            const term_id_t applied = _store->app(id, args);
            const std::vector<const VarDeclNode *> &written = _borrows.written_params(*producer);
            const auto receiver = std::find(written.begin(), written.end(), producer->args.empty() ? nullptr : producer->args[0]);

            // a constructor's `$this` is its own, so what it answers is the value it made
            if (written.empty() && producer->is_constructor()) {
                made = applied;
            }
            else if (written.empty()) {
                // a method that writes nothing through any argument leaves its receiver as it came
                made = args[0];
            }
            else if (producer->is_constructor()) {
                made = _store->proj(applied, 0, 0);
            }
            else if (receiver == written.end()) {
                // a method that writes no field of its receiver leaves it as it came
                made = args[0];
            }
            else {
                // the receiver as it hands it back, after its own answer
                const size_t result = producer->get_return_type().is_void() ? 0 : 1;
                made = _store->proj(applied, 0, static_cast<uint32_t>(result + (receiver - written.begin())));
            }
        }
    }

    _premises_in_force = terms.premises.size();
    terms.claim = invariant_terms(invariant, made, true).front();
    _sink = nullptr;

    return terms;
}
