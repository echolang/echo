#include "Compiler/LawChecker.h"

#include "AST/ASTLaw.h"
#include "AST/ASTLawCarrier.h"
#include "AST/FunctionDeclNode.h"
#include "Compiler/KernelStatement.h"
#include "Compiler/KernelTerm.h"

#include <fmt/core.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace
{
    typedef Proof::term_id_t term_id_t;
};

std::deque<Compiler::LawChecker::Transfer> Compiler::LawChecker::transfers_of(const std::vector<const AST::FunctionDeclNode *> &laws)
{
    std::deque<Transfer> found;

    // the carriers' sorts at the type, and what a value of each is handed with: false where one is unreadable
    const auto bind = [&](Transfer &transfer, const std::vector<AST::ValueType> &carriers, const std::vector<AST::ValueType> &bound) {
        for (size_t i = 0; i < carriers.size() && i < bound.size(); i++) {
            const AST::ValueType &carrier = carriers[i];
            const std::optional<Proof::datatype_id_t> datatype = carrier.has_complex_type()
                ? _translator.datatype_id(carrier.get_complex_type())
                : std::nullopt;
            const std::optional<Proof::Sort> sort = _translator.sort_for(bound[i]);

            if (!datatype.has_value() || !sort.has_value()) {
                return false;
            }

            transfer.carriers.emplace_back(*datatype, *sort);

            const bool seen = std::any_of(transfer.handed.begin(), transfer.handed.end(), [&](const Compiler::KernelHandedSort &each) {
                return each.sort == *sort;
            });
            const Proof::term_id_t value = _store.var(fmt::format("handed<{}>", _store.spelling(*sort)), *sort);
            std::vector<Proof::term_id_t> holds = _translator.handed_of(value);

            if (!seen && !holds.empty()) {
                transfer.handed.push_back({ *sort, value, std::move(holds) });
            }
        }

        return carriers.size() == bound.size();
    };

    // what the generic law says of every value at its carriers, it says of every handed value at the
    // type: each parameter of a carrier's sort first, then the rest, each handed as a law's parameter
    // is, then the law's own premises
    const auto restate = [&](const Transfer &transfer, const AST::LawTerms &generic, AST::LawTerms &terms) {
        std::vector<Proof::term_id_t> handed;
        std::vector<Proof::term_id_t> plain;

        for (size_t j = 0; j < terms.parameters.size(); j++) {
            const Proof::Sort at_generic = _store.at(generic.parameters[j]).sort;
            const bool carried = std::any_of(transfer.carriers.begin(), transfer.carriers.end(), [&](const auto &carrier) {
                return at_generic.is_data() && at_generic.datatype == carrier.first;
            });
            const std::vector<Proof::term_id_t> holds = _translator.handed_of(terms.parameters[j]);
            std::vector<Proof::term_id_t> &into = carried ? handed : plain;
            into.insert(into.end(), holds.begin(), holds.end());
        }

        handed.insert(handed.end(), plain.begin(), plain.end());
        handed.insert(handed.end(), terms.premises.begin() + static_cast<std::ptrdiff_t>(std::min(terms.handed, terms.premises.size())), terms.premises.end());
        terms.premises = std::move(handed);
        terms.handed = 0;
    };

    for (const AST::FunctionDeclNode *law : laws) {
        const Entry &entry = _entries.at(law);
        const AST::FunctionDeclNode *generic = law->template_ref;

        // a law at its carriers, about one target there
        if (generic == nullptr || !entry.terms.has_value() || entry.targets.size() != 1 || !AST::is_over_law_carrier(*law)) {
            continue;
        }

        const AST::FunctionDeclNode *at_carriers = entry.targets.front();
        const AST::FunctionDeclNode *target = at_carriers->template_ref;
        const std::optional<Proof::function_id_t> carrier_id = _translator.function_id(at_carriers);

        if (target == nullptr || !carrier_id.has_value()) {
            continue;
        }

        for (const AST::FunctionDeclNode *stated : generic->instances) {
            if (stated == law || AST::is_over_law_carrier(*stated)) {
                continue;
            }

            // the target's instance at the same types, which some law of this run reached
            const AST::FunctionDeclNode *at_type = nullptr;

            for (const AST::FunctionDeclNode *instance : target->instances) {
                if (AST::is_over_law_carrier(*instance) || !_translator.function_id(instance).has_value()) {
                    continue;
                }

                const std::optional<std::vector<AST::ValueType>> bound = AST::carrier_binding(*at_carriers, *instance, law->instantiation_args);

                if (bound.has_value() && *bound == stated->instantiation_args) {
                    at_type = instance;
                    break;
                }
            }

            if (at_type == nullptr) {
                continue;
            }

            std::optional<AST::LawTerms> terms = _translator.translate(*stated);

            if (!terms.has_value()) {
                continue;
            }

            Transfer transfer;
            transfer.generic = law;
            transfer.stated = stated;
            transfer.at_carriers = *carrier_id;
            transfer.at_type = *_translator.function_id(at_type);
            transfer.name = fmt::format("{}<{}>", entry.name, at_type->func_name());

            if (!bind(transfer, law->instantiation_args, stated->instantiation_args)
                || terms->parameters.size() != entry.terms->parameters.size()) {
                continue;
            }

            restate(transfer, *entry.terms, *terms);
            transfer.terms = std::move(*terms);
            found.push_back(std::move(transfer));
        }
    }

    // a generic struct's invariant owed at its carriers, read at each type the struct is built at: the
    // obligation of a producer's instance there is the one at the carriers with the types in place
    for (const AST::FunctionDeclNode *law : laws) {
        const Entry &entry = _entries.at(law);
        const AST::FunctionDeclNode *at_carriers = law->invariant_producer;

        if (entry.invariant == nullptr || at_carriers == nullptr || at_carriers->template_ref == nullptr || !entry.terms.has_value()) {
            continue;
        }

        std::vector<const AST::ComplexType *> held;

        for (const AST::ValueType &argument : entry.invariant->type->instantiation_args) {
            AST::law_carriers_in(argument, held);
        }

        const std::optional<Proof::function_id_t> carrier_id = _translator.function_id(at_carriers);

        if (held.empty() || !carrier_id.has_value()) {
            continue;
        }

        std::vector<AST::ValueType> carriers;

        for (const AST::ComplexType *carrier : held) {
            carriers.push_back(AST::ValueType::make_struct(const_cast<AST::ComplexType *>(carrier)));
        }

        for (const AST::FunctionDeclNode *stated : laws) {
            const Entry &own = _entries.at(stated);
            const AST::FunctionDeclNode *at_type = stated->invariant_producer;

            if (stated == law || own.invariant == nullptr || at_type == nullptr || at_type->template_ref != at_carriers->template_ref
                || own.invariant->type->template_or_self() != entry.invariant->type->template_or_self()
                || own.invariant->invariant->template_ref != entry.invariant->invariant->template_ref || !own.terms.has_value()
                || own.terms->parameters.size() != entry.terms->parameters.size()) {
                continue;
            }

            const std::optional<std::vector<AST::ValueType>> bound = AST::carrier_binding(*at_carriers, *at_type, carriers);
            const std::optional<Proof::function_id_t> type_id = _translator.function_id(at_type);

            if (!bound.has_value() || !type_id.has_value()) {
                continue;
            }

            Transfer transfer;
            transfer.generic = law;
            transfer.stated = stated;
            transfer.at_carriers = *carrier_id;
            transfer.at_type = *type_id;
            transfer.name = own.name;
            transfer.obligation = true;

            if (!bind(transfer, carriers, *bound)) {
                continue;
            }

            // the stated obligation is the one its own line states, premises in the same order
            AST::LawTerms terms = *own.terms;
            restate(transfer, *entry.terms, terms);

            if (terms.premises != own.terms->premises) {
                continue;
            }

            transfer.terms = std::move(terms);
            found.push_back(std::move(transfer));
        }
    }

    return found;
}

Compiler::LawChecker::ContractPlan Compiler::LawChecker::contract_plan(
    const std::vector<const AST::FunctionDeclNode *> &laws,
    const std::map<const AST::FunctionDeclNode *, std::set<Proof::function_id_t>> &transfers
)
{
    typedef Proof::function_id_t function_id_t;

    // the functions a term calls, each shared subterm read once
    const auto calls_in = [&](const std::vector<term_id_t> &roots) {
        std::set<function_id_t> out;
        std::set<term_id_t> seen;
        std::vector<term_id_t> pending = roots;

        while (!pending.empty()) {
            const term_id_t term = pending.back();
            pending.pop_back();

            if (term == Proof::k_no_term || !seen.insert(term).second) {
                continue;
            }

            const Proof::Term &node = _store.at(term);

            if (node.kind == Proof::TermKind::t_app && !_store.function(static_cast<function_id_t>(node.value)).stops) {
                out.insert(static_cast<function_id_t>(node.value));
            }

            pending.insert(pending.end(), node.args.begin(), node.args.end());
        }

        return out;
    };

    // what each law is about: its targets, or for one of none what its statement calls
    std::unordered_map<const AST::FunctionDeclNode *, std::set<function_id_t>> anchors;

    // a function's callees, and a target's its law's statement calls
    std::map<function_id_t, std::set<function_id_t>> edges;

    for (const AST::FunctionDeclNode *law : laws) {
        const AST::LawTerms &terms = _entries.at(law).terms.value();
        std::vector<term_id_t> roots = terms.premises;
        roots.push_back(terms.claim);
        const std::set<function_id_t> called = calls_in(roots);
        const std::set<function_id_t> targets = target_ids(_entries.at(law));

        anchors[law] = targets.empty() ? called : targets;

        for (function_id_t target : targets) {
            edges[target].insert(called.begin(), called.end());
        }
    }

    // each function's component, numbered callees first: Tarjan's order
    std::map<function_id_t, size_t> component;
    std::map<function_id_t, std::set<function_id_t>> callees;
    std::map<function_id_t, size_t> index;
    std::map<function_id_t, size_t> low;
    std::vector<function_id_t> stack;
    std::set<function_id_t> on_stack;
    size_t components = 0;

    const std::function<void(function_id_t)> visit = [&](function_id_t f) {
        const size_t order = index.size();
        index[f] = order;
        low[f] = order;
        stack.push_back(f);
        on_stack.insert(f);

        std::set<function_id_t> next = edges[f];
        const Proof::Function &function = _store.function(f);

        if (function.body != Proof::k_no_term) {
            const std::set<function_id_t> body = calls_in({ function.body });
            next.insert(body.begin(), body.end());
        }

        callees[f] = next;

        for (function_id_t g : next) {
            if (!index.contains(g)) {
                visit(g);
                low[f] = std::min(low[f], low[g]);
            }
            else if (on_stack.contains(g)) {
                low[f] = std::min(low[f], index[g]);
            }
        }

        if (low[f] == index[f]) {
            function_id_t g = f;

            do {
                g = stack.back();
                stack.pop_back();
                on_stack.erase(g);
                component[g] = components;
            } while (g != f);

            components++;
        }
    };

    for (const AST::FunctionDeclNode *law : laws) {
        for (function_id_t f : anchors[law]) {
            if (!index.contains(f)) {
                visit(f);
            }
        }
    }

    ContractPlan plan;
    std::map<const AST::FunctionDeclNode *, size_t> rank;

    // what a law's statement reaches, through every body
    for (const AST::FunctionDeclNode *law : laws) {
        const AST::LawTerms &terms = _entries.at(law).terms.value();
        std::vector<term_id_t> roots = terms.premises;
        roots.push_back(terms.claim);
        std::set<function_id_t> &reached = plan.reaches[law];
        std::vector<function_id_t> pending;

        for (function_id_t f : calls_in(roots)) {
            pending.push_back(f);
        }

        while (!pending.empty()) {
            const function_id_t f = pending.back();
            pending.pop_back();

            if (!reached.insert(f).second) {
                continue;
            }

            pending.insert(pending.end(), callees[f].begin(), callees[f].end());
        }
    }
    std::map<const AST::FunctionDeclNode *, size_t> finished;

    for (size_t i = 0; i < laws.size(); i++) {
        const AST::FunctionDeclNode *law = laws[i];
        std::set<size_t> own;

        for (function_id_t f : anchors[law]) {
            own.insert(component.at(f));
        }

        rank[law] = own.empty() ? 0 : *own.rbegin();
        finished[law] = i;
        plan.blind[law].assign(own.begin(), own.end());

        const std::set<function_id_t> targets = target_ids(_entries.at(law));
        const std::vector<const AST::FunctionDeclNode *> &written = _entries.at(law).targets;

        // a `law function` is its definition: a law filed under one is a lemma, and its calls stay unfolded
        const bool specifies = std::any_of(written.begin(), written.end(), [](const AST::FunctionDeclNode *target) {
            return AST::is_specification(target);
        });

        if (targets.size() == 1 && !specifies) {
            plan.contract[law] = component.at(*targets.begin());
        }
    }

    // a law after each law its proof applies, else callees' laws first, else in the order checked
    std::map<const AST::FunctionDeclNode *, std::set<const AST::FunctionDeclNode *>> applies;

    const std::function<void(const AST::FunctionDeclNode *, const Compiler::KernelHint &)> uses =
        [&](const AST::FunctionDeclNode *law, const Compiler::KernelHint &hint) {
            if (hint.kind == Compiler::KernelHint::Kind::t_use && finished.contains(hint.law) && hint.law != law) {
                applies[law].insert(hint.law);
            }

            for (const Compiler::KernelHint &next : hint.next) {
                uses(law, next);
            }
        };

    for (const AST::FunctionDeclNode *law : laws) {
        uses(law, _entries.at(law).hint);
    }

    // a generic law before every law reaching a function it is read at, so its instance there is known to them
    for (const auto &[generic, at] : transfers) {
        if (!finished.contains(generic)) {
            continue;
        }

        for (const AST::FunctionDeclNode *law : laws) {
            const std::set<function_id_t> &reached = plan.reaches[law];

            if (law != generic && std::any_of(at.begin(), at.end(), [&](function_id_t f) { return reached.contains(f); })) {
                applies[law].insert(generic);
            }
        }
    }

    std::set<const AST::FunctionDeclNode *> placed;

    while (plan.order.size() < laws.size()) {
        const AST::FunctionDeclNode *next = nullptr;

        for (const AST::FunctionDeclNode *law : laws) {
            if (placed.contains(law)) {
                continue;
            }

            const bool ready = std::all_of(applies[law].begin(), applies[law].end(), [&](const AST::FunctionDeclNode *used) {
                return placed.contains(used);
            });

            if (ready && (next == nullptr || rank[law] < rank[next])) {
                next = law;
            }
        }

        // applications that go round in a circle were refused already: the rest in the order checked
        if (next == nullptr) {
            for (const AST::FunctionDeclNode *law : laws) {
                if (!placed.contains(law)) {
                    next = law;
                    break;
                }
            }
        }

        placed.insert(next);
        plan.order.push_back(next);
    }

    plan.component = std::move(component);
    plan.callees = std::move(callees);

    return plan;
}

std::pair<std::optional<size_t>, std::vector<size_t>> Compiler::LawChecker::lemma_slot(
    const ContractPlan &plan,
    Proof::function_id_t loop
) const
{
    const auto own = plan.component.find(loop);

    if (own == plan.component.end()) {
        return { std::nullopt, {} };
    }

    // the components of what the loop reaches, its own aside
    std::set<size_t> reached;
    std::set<Proof::function_id_t> seen;
    std::vector<Proof::function_id_t> pending { loop };

    while (!pending.empty()) {
        const Proof::function_id_t f = pending.back();
        pending.pop_back();

        if (!seen.insert(f).second) {
            continue;
        }

        if (const auto component = plan.component.find(f); component != plan.component.end() && component->second != own->second) {
            reached.insert(component->second);
        }

        if (const auto next = plan.callees.find(f); next != plan.callees.end()) {
            pending.insert(pending.end(), next->second.begin(), next->second.end());
        }
    }

    // after the last contract it may read
    size_t after = 0;

    for (size_t i = 0; i < plan.order.size(); i++) {
        const auto contract = plan.contract.find(plan.order[i]);

        if (contract != plan.contract.end() && reached.contains(contract->second)) {
            after = i + 1;
        }
    }

    if (after == 0) {
        return { std::nullopt, {} };
    }

    // and before the first law that reads the loop: that one needs its lemma more than the lemma a contract
    for (size_t i = 0; i < after; i++) {
        if (plan.reaches.at(plan.order[i]).contains(loop)) {
            after = i;
            break;
        }
    }

    return { after, { own->second } };
}

std::set<Compiler::LawChecker::RelatedLoopCalls> Compiler::LawChecker::related_loop_calls(
    const std::vector<const AST::FunctionDeclNode *> &laws
)
{
    std::set<Proof::function_id_t> loops;

    for (const AST::LawTranslator::LoopLemma &lemma : _translator.loop_lemmas()) {
        loops.insert(lemma.function);
    }

    std::set<RelatedLoopCalls> related;

    if (loops.empty()) {
        return related;
    }

    // does `term` contain `part`
    const auto holds = [&](const auto &self, term_id_t term, term_id_t part) -> bool {
        if (term == part) {
            return true;
        }

        const std::vector<term_id_t> args = _store.at(term).args;
        return std::any_of(args.begin(), args.end(), [&](term_id_t arg) { return self(self, arg, part); });
    };

    for (const AST::FunctionDeclNode *law : laws) {
        const Entry &entry = _entries.at(law);

        if (!entry.for_kernel) {
            continue;
        }

        // two calls the claim makes as it is written, or else once what it calls that is not a loop is unfolded,
        // read under the premises
        const auto relate = [&](const term_id_t claim) -> bool {
            bool found = false;
            std::vector<term_id_t> calls;
            std::set<term_id_t> seen;
            std::vector<term_id_t> pending { claim };

            while (!pending.empty()) {
                const term_id_t term = pending.back();
                pending.pop_back();

                if (!seen.insert(term).second) {
                    continue;
                }

                const Proof::Term &node = _store.at(term);

                if (node.kind == Proof::TermKind::t_app && loops.contains(static_cast<Proof::function_id_t>(node.value))) {
                    calls.push_back(term);
                }

                pending.insert(pending.end(), node.args.begin(), node.args.end());
            }

            // two calls of one loop whose arguments are each other's in another order
            for (size_t i = 0; i < calls.size(); i++) {
                for (size_t j = i + 1; j < calls.size(); j++) {
                    const Proof::Term &first = _store.at(calls[i]);
                    const Proof::Term &second = _store.at(calls[j]);

                    if (first.value != second.value || first.args.size() != second.args.size()) {
                        continue;
                    }

                    std::vector<size_t> order;
                    std::vector<bool> taken(first.args.size(), false);

                    for (term_id_t argument : second.args) {
                        for (size_t q = 0; q < first.args.size(); q++) {
                            if (!taken[q] && first.args[q] == argument) {
                                taken[q] = true;
                                order.push_back(q);
                                break;
                            }
                        }
                    }

                    bool moves = false;

                    for (size_t p = 0; p < order.size(); p++) {
                        moves = moves || order[p] != p;
                    }

                    if (order.size() != first.args.size() || !moves) {
                        continue;
                    }

                    // the smallest part of the claim that reads both, with the calls at the loop's own parameters
                    const auto function = static_cast<Proof::function_id_t>(first.value);
                    term_id_t around = claim;

                    for (bool deeper = true; deeper;) {
                        deeper = false;

                        for (term_id_t arg : _store.at(around).args) {
                            if (holds(holds, arg, calls[i]) && holds(holds, arg, calls[j])) {
                                around = arg;
                                deeper = true;
                                break;
                            }
                        }
                    }

                    const std::vector<term_id_t> params = _store.function(function).params;
                    std::vector<term_id_t> permuted;

                    for (size_t p = 0; p < params.size(); p++) {
                        permuted.push_back(params[order[p]]);
                    }

                    Proof::Substitution at_params;
                    at_params.emplace(calls[i], _store.app(function, params));
                    at_params.emplace(calls[j], _store.app(function, permuted));

                    // what the first call is handed, read elsewhere in the claim, as the parameter it is handed as:
                    // a value handed at one place only, never a literal, which reads the same anywhere
                    for (size_t p = 0; p < params.size(); p++) {
                        const term_id_t argument = first.args[p];
                        const Proof::TermKind kind = _store.at(argument).kind;

                        if (kind != Proof::TermKind::t_int && kind != Proof::TermKind::t_bool
                            && std::count(first.args.begin(), first.args.end(), argument) == 1) {
                            at_params.emplace(argument, params[p]);
                        }
                    }
                    const term_id_t relation = _store.substitute(around, at_params);

                    std::vector<term_id_t> reads;
                    _store.collect_variables(relation, reads);
                    const bool own = std::all_of(reads.begin(), reads.end(), [&](term_id_t var) {
                        return std::find(params.begin(), params.end(), var) != params.end();
                    });

                    related.insert(RelatedLoopCalls {
                        function, std::move(order), own && _store.at(relation).sort.is_bool() ? std::optional(relation) : std::nullopt
                    });
                    found = true;
                }
            }

            return found;
        };

        if (relate(entry.terms->claim)) {
            continue;
        }

        Proof::Context context(_store);

        for (term_id_t premise : entry.terms->premises) {
            context.assume(premise);
        }

        relate(context.normalize(entry.terms->claim));
    }

    return related;
}
