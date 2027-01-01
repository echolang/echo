#include "Compiler/LawChecker.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTIssue.h"
#include "AST/ASTSourceToken.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/IfStatementNode.h"
#include "AST/MatchExprNode.h"
#include "AST/ScopeNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <utility>

namespace
{
    typedef AST::LawTranslator LawTranslator;
    typedef Compiler::LawVerdict LawVerdict;
    typedef Proof::term_id_t term_id_t;
};

std::string Compiler::LawChecker::refusal_sentence() const
{
    const AST::LawRefusal &refusal = _translator.refusal();

    // a refusal that already names the function does not need it named again
    const bool names_function = refusal.function.empty()
        || refusal.what.find(fmt::format("'{}'", refusal.function)) != std::string::npos;

    return names_function ? refusal.what : fmt::format("{} in '{}'", refusal.what, refusal.function);
}

void Compiler::LawChecker::report_refusal(const std::string &name, const TokenReference &name_token)
{
    const AST::LawRefusal &refusal = _translator.refusal();

    report<AST::Issue::LawReachesUnprovable>(
        at(name_token),
        name,
        refusal_sentence(),
        refusal.at.has_value() && refusal.at->file() == name_token.file() ? *refusal.at : name_token
    );
}

void Compiler::LawChecker::report_undefined(
    const std::string &name,
    const TokenReference &name_token,
    const AST::DefinednessCondition &condition
)
{
    switch (condition.kind) {
        case AST::DefinednessKind::t_operation:
            report_operation(name, name_token, condition, false);
            return;

        case AST::DefinednessKind::t_invariant:
        case AST::DefinednessKind::t_invariant_at_start:
            report_at_start(name, name_token, condition, false);
            return;

        case AST::DefinednessKind::t_loop_round:
            if (condition.round != nullptr && report_round(name, name_token, *condition.round, condition.function)) {
                return;
            }

            if (condition.round != nullptr && report_unshown_stage(name, name_token, condition.round->function)) {
                return;
            }

            {
                const bool here = condition.at.has_value() && condition.at->file() == name_token.file();

                report<AST::Issue::LawLoopRoundNotShown>(
                    at(name_token),
                    name,
                    condition.function,
                    here ? *condition.at : name_token
                );
            }
            return;
    }
}

void Compiler::LawChecker::report_operation(
    const std::string &name,
    const TokenReference &name_token,
    const AST::DefinednessCondition &condition,
    bool in_loop
)
{
    const std::string what = condition.function.empty()
        ? condition.what
        : fmt::format("{} in '{}'", condition.what, condition.function);

    // a label is drawn in the law's own file
    const bool here = condition.at.has_value() && condition.at->file() == name_token.file();
    const TokenReference &label = here ? *condition.at : name_token;

    if (in_loop) {
        report<AST::Issue::LawOperationNotShownInLoop>(at(name_token), name, what, label);
    }
    else {
        report<AST::Issue::LawOperationNotShownDefined>(at(name_token), name, what, label);
    }
}

void Compiler::LawChecker::report_at_start(
    const std::string &name,
    const TokenReference &name_token,
    const AST::DefinednessCondition &condition,
    bool in_a_round
)
{
    report<AST::Issue::LawInvariantNotShownAtStart>(
        at(name_token),
        name,
        condition.function,
        drawn_span(condition.stated, name_token),
        in_a_round
    );
}

bool Compiler::LawChecker::report_round(
    const std::string &name,
    const TokenReference &name_token,
    const AST::LoopRound &round,
    const std::string &function
)
{
    std::vector<term_id_t> given = round.premises;
    given.insert(given.end(), round.entry.begin(), round.entry.end());

    // an invariant the next round may start without, where this one held them all
    for (size_t k = 0; k < round.invariants.size(); k++) {
        for (size_t i = 0; i < round.next.size() && i < round.paths.size(); i++) {
            Proof::Substitution next;

            for (size_t p = 0; p < round.params.size() && p < round.next[i].size(); p++) {
                next.emplace(round.params[p], round.next[i][p]);
            }

            std::vector<term_id_t> hypotheses = given;
            hypotheses.push_back(round.paths[i]);
            const Proof::Outcome outcome = _prover.refute(hypotheses, _store.substitute(round.invariants[k], next));

            if (outcome.refuted) {
                report<AST::Issue::LawInvariantNotKept>(
                    at(name_token),
                    name,
                    function,
                    drawn_span(k < round.stated.size() ? round.stated[k] : std::nullopt, name_token),
                    round_example(round, outcome.counterexample)
                );
                return true;
            }
        }
    }

    // an operation of the round the invariants do not keep defined
    for (const AST::DefinednessCondition &owed : round.body) {
        if (owed.kind == AST::DefinednessKind::t_loop_round || !_prover.refute(given, owed.holds).refuted) {
            continue;
        }

        if (owed.kind == AST::DefinednessKind::t_operation) {
            report_operation(name, name_token, owed, true);
        }
        else {
            report_at_start(name, name_token, owed, true);
        }

        return true;
    }

    // a loop inside, whose rounds are over its own values
    for (const AST::DefinednessCondition &owed : round.body) {
        if (owed.kind == AST::DefinednessKind::t_loop_round && owed.round != nullptr
            && report_round(name, name_token, *owed.round, owed.function)) {
            return true;
        }
    }

    return false;
}

bool Compiler::LawChecker::report_unshown_stage(
    const std::string &name,
    const TokenReference &name_token,
    Proof::function_id_t function
)
{
    const auto unshown = _unshown_stages.find(function);

    if (unshown == _unshown_stages.end() || unshown->second.empty()) {
        return false;
    }

    // once per law and loop, however many of the law's lines reach it
    if (!_stage_told.emplace(name, function).second) {
        return true;
    }

    for (const AST::LawTranslator::LoopLemma &lemma : _translator.loop_lemmas()) {
        if (lemma.function != function) {
            continue;
        }

        const size_t k = unshown->second.front();

        report<AST::Issue::LawInvariantStageNotShown>(
            at(name_token),
            name,
            lemma.in,
            drawn_span(k < lemma.stated.size() ? lemma.stated[k] : std::nullopt, name_token),
            k == 0
        );
        return true;
    }

    return false;
}

std::string Compiler::LawChecker::round_example(const AST::LoopRound &round, const Proof::Assignment &values) const
{
    std::string out;

    for (size_t p = 0; p < round.params.size() && p < round.names.size(); p++) {
        if (_store.at(round.params[p]).sort.is_data()) {
            continue;
        }

        for (const auto &[variable, value] : values) {
            if (variable == round.params[p]) {
                out += fmt::format("{}{} = {}", out.empty() ? "" : ", ", round.names[p], _store.render(value));
            }
        }
    }

    return out;
}

TokenSpan Compiler::LawChecker::drawn_span(const std::optional<TokenSpan> &span, const TokenReference &name_token) const
{
    if (span.has_value() && span->is_valid() && span->first().file() == name_token.file()) {
        return *span;
    }

    return TokenSpan::of(name_token);
}

std::function<void()> Compiler::LawChecker::undefined_at(const Run &run, std::vector<AST::DefinednessCondition> own)
{
    std::vector<AST::DefinednessCondition> conditions = own.empty() ? run.locals : std::move(own);

    return [this, module = _module, name = run.name, token = run.name_token, conditions = std::move(conditions)] {
        _module = module;

        for (const AST::DefinednessCondition &condition : conditions) {
            report_undefined(name, token, condition);
        }

        if (conditions.empty()) {
            unshown_step(name, at(token), "that a value this step reads has one");
        }
    };
}

void Compiler::LawChecker::unshown_step(const std::string &name, const AST::CodeRef &where, const std::string &goal)
{
    report<AST::Issue::LawNotProven>(
        where,
        name,
        goal,
        "a proof body can split the cases this is stuck on, or apply another law"
    );
}

std::optional<term_id_t> Compiler::LawChecker::term(
    AST::ExprNode *expr,
    LawTranslator::Bindings &env,
    Run &run,
    std::vector<AST::DefinednessCondition> &conditions
)
{
    std::optional<term_id_t> read = _translator.term_of(expr, env);

    if (!read.has_value()) {
        report_refusal(run.name, run.name_token);
        return read;
    }

    // a step of a proof is defined where it stands, or it is no step: the kernel shows it there
    for (AST::DefinednessCondition &condition : _translator.take_conditions()) {
        conditions.push_back(std::move(condition));
    }

    return read;
}

void Compiler::LawChecker::close(
    const Proof::Context &context,
    Run &run,
    const TokenReference &branch,
    const Compiler::KernelHint *node
)
{
    // the claim, as the facts of this branch read it. one they read as true is short of a value
    const term_id_t read = Proof::Context(context).normalize(run.terms->claim);
    const std::string goal = read == _store.true_term()
        ? fmt::format("that {} has a value", _store.render(run.terms->claim))
        : _store.render(read);
    const std::vector<AST::DefinednessCondition> &claim = run.entry->conditions.back();

    run.entry->steps[node] = [this, module = _module, where = at(branch), goal, claim, name = run.name, token = run.name_token](
        const Compiler::KernelStop &stop
    ) {
        _module = module;

        if (stop.what == "defined" && stop.index < claim.size()) {
            report_undefined(name, token, claim[stop.index]);
            return;
        }

        unshown_step(name, where, goal);
    };
}

AST::Node *Compiler::LawChecker::step_under_temporaries(
    AST::Node *step,
    LawTranslator::Bindings &env,
    Run &run,
    std::vector<AST::DefinednessCondition> &conditions
)
{
    while (step->get_node_type() == AST::NodeType::n_expr_temp_bind) {
        auto &bind = static_cast<AST::TemporaryBindExprNode &>(*step);

        if (!_translator.bind_step_temporaries(bind, env)) {
            report_refusal(run.name, run.name_token);
            return nullptr;
        }

        for (AST::DefinednessCondition &condition : _translator.take_conditions()) {
            conditions.push_back(std::move(condition));
        }

        step = bind.body;
    }

    return step;
}

bool Compiler::LawChecker::apply(
    AST::FunctionCallExprNode &call,
    Proof::Context &context,
    LawTranslator::Bindings &env,
    Run &run,
    std::vector<AST::DefinednessCondition> conditions,
    std::vector<term_id_t> &arguments,
    const Compiler::KernelHint *node
)
{
    const AST::FunctionDeclNode *applied = call.decl;
    const TokenReference here = token_of(&call, run);
    const std::string applied_name = AST::law_display_name(*applied);
    const AST::LawTerms *terms = run.terms;

    const auto &assumed = run.entry->assumed_decls;
    const auto assumption = std::find(assumed.begin(), assumed.end(), applied);

    // a law of a carrier's constraint is what this one holds under: applied as known, never checked
    if (assumption != assumed.end()) {
        terms = &run.entry->assumed[static_cast<size_t>(assumption - assumed.begin())];
    }
    else if (applied != run.law) {
        const auto known = _entries.find(applied);

        if (known != _entries.end() && known->second.in_progress) {
            report<AST::Issue::CircularLawApplication>(at(here), run.name, applied_name);
            return false;
        }

        // a module boundary is not crossed yet: a law of another module was never checked here
        const AST::Module *applying = _module;
        const LawVerdict verdict = applied->body != nullptr ? check(*applied) : LawVerdict::t_unprovable;
        _module = applying;

        // one the kernel decides is applied as the kernel decides it: a law it does not take blocks the step there
        const auto target = _entries.find(applied);
        const bool decided_later = target != _entries.end()
            && (target->second.for_kernel || target->second.transferred || verdict == LawVerdict::t_refuted);

        if (!decided_later && verdict != LawVerdict::t_assumed) {
            report<AST::Issue::LawBlockedBy>(at(here), run.name, applied_name);
            return false;
        }

        terms = &target->second.terms.value();
    }

    Proof::Substitution replace;

    for (size_t i = 0; i < call.arguments.size() && i < terms->parameters.size(); i++) {
        const std::optional<term_id_t> argument = term(call.arguments[i], env, run, conditions);

        if (!argument.has_value()) {
            return false;
        }

        arguments.push_back(*argument);
        replace.emplace(terms->parameters[i], *argument);
    }

    // each premise as the facts here read it, for the step that does not show one
    std::vector<std::string> premises;

    for (term_id_t premise : terms->premises) {
        premises.push_back(_store.render(context.normalize(_store.substitute(premise, replace))));
    }

    std::optional<std::string> smaller;

    if (applied == run.law && run.measure.has_value()) {
        smaller = _store.render(_store.op(
            Proof::Op::t_lt,
            Proof::Sort::boolean(),
            { _store.substitute(*run.measure, replace), *run.measure }
        ));
    }

    run.entry->steps[node] = [this, module = _module, where = at(here), applied_name, premises, smaller, itself = applied == run.law,
                              undefined = undefined_at(run, std::move(conditions)), name = run.name](const Compiler::KernelStop &stop) {
        _module = module;

        if (stop.what == "premise" && stop.index < premises.size()) {
            report<AST::Issue::LawPremiseNotShown>(where, applied_name, premises[stop.index]);
        }
        else if (stop.what == "smaller" && smaller.has_value()) {
            report<AST::Issue::LawMeasureNotSmaller>(where, name, *smaller);
        }
        else if (stop.what == "smaller" && itself) {
            report<AST::Issue::LawApplicationNotSmaller>(where, name);
        }
        else if (stop.what == "blocked") {
            report<AST::Issue::LawBlockedBy>(where, name, applied_name);
        }
        else if (stop.what == "defined") {
            undefined();
        }
        else {
            unshown_step(name, where, fmt::format("applying '{}'", applied_name));
        }
    };

    context.assume(_store.substitute(terms->claim, replace));

    // a law shows its claim is defined where its premises hold, so applied here it says so too
    for (const AST::DefinednessCondition &condition : terms->conditions) {
        if (condition.premises >= terms->premises.size()) {
            context.assume(_store.substitute(condition.holds, replace));
        }
    }

    return true;
}

bool Compiler::LawChecker::walk(
    const AST::NodeReferenceList &list,
    size_t index,
    const Continuation *rest,
    Proof::Context context,
    LawTranslator::Bindings env,
    Run &run,
    const TokenReference &branch,
    Compiler::KernelHint *out
)
{
    for (; index < list.size(); index++) {
        if (!list[index].has()) {
            continue;
        }

        AST::Node *node = list[index].node();
        const Continuation after { &list, index + 1, rest };
        std::vector<AST::DefinednessCondition> conditions;
        node = step_under_temporaries(node, env, run, conditions);

        if (node == nullptr) {
            return false;
        }

        switch (node->get_node_type()) {
            case AST::NodeType::n_vardecl: {
                auto &local = static_cast<AST::VarDeclNode &>(*node);

                // a match binding, already standing for the field it names
                if (env.find(&local) != env.end()) {
                    continue;
                }

                if (local.init_expr == nullptr) {
                    report<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                    return false;
                }

                const std::optional<term_id_t> value = term(local.init_expr, env, run, run.locals);

                if (!value.has_value()) {
                    return false;
                }

                env[&local] = *value;
                continue;
            }

            case AST::NodeType::n_expr_match: {
                auto &match = static_cast<AST::MatchExprNode &>(*node);

                if (match.subject == nullptr || match.subject->init_expr == nullptr) {
                    report<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                    return false;
                }

                const std::optional<term_id_t> subject = term(match.subject->init_expr, env, run, conditions);

                if (!subject.has_value()) {
                    return false;
                }

                if (!_store.at(*subject).sort.is_data()) {
                    report<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                    return false;
                }

                const Proof::datatype_id_t datatype = _store.at(*subject).sort.datatype;
                const size_t cases = _store.datatype(datatype).constructors.size();
                bool every_case = true;

                out->kind = Compiler::KernelHint::Kind::t_match;
                out->terms = { *subject };
                out->next.resize(cases);

                run.entry->steps[out] = [this, name = run.name, where = at(token_of(node, run)), shown = _store.render(*subject),
                                         undefined = undefined_at(run, conditions)](const Compiler::KernelStop &stop) {
                    if (stop.what == "defined") {
                        undefined();
                        return;
                    }

                    unshown_step(name, where, fmt::format("a split on {}", shown));
                };

                for (size_t ordinal = 0; ordinal < cases; ordinal++) {
                    const AST::MatchExprNode::Arm *chosen = nullptr;

                    for (const AST::MatchExprNode::Arm &arm : match.arms) {
                        if (arm.case_ordinal.has_value() && *arm.case_ordinal == ordinal) {
                            chosen = &arm;
                            break;
                        }

                        if (arm.is_else() && chosen == nullptr) {
                            chosen = &arm;
                        }
                    }

                    if (chosen == nullptr) {
                        report<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                        return false;
                    }

                    // the case is assumed through fresh names for its fields, which the bindings then read
                    const size_t fields = _store.datatype(datatype).constructors[ordinal].fields.size();
                    std::vector<term_id_t> parts;

                    for (size_t field = 0; field < fields; field++) {
                        parts.push_back(_store.field_variable(
                            *subject,
                            static_cast<uint32_t>(ordinal),
                            static_cast<uint32_t>(field)
                        )
                        );
                    }

                    Proof::Context inner = context;
                    inner.assume_equal(
                        *subject,
                        _store.ctor(datatype, static_cast<uint32_t>(ordinal), std::move(parts))
                    );

                    LawTranslator::Bindings bound = env;
                    bound[match.subject] = *subject;

                    for (size_t i = 0; i < chosen->bindings.size() && !chosen->is_else(); i++) {
                        bound[chosen->bindings[i]] = _store.proj(
                            *subject,
                            static_cast<uint32_t>(ordinal),
                            static_cast<uint32_t>(i)
                        );
                    }

                    // an arm written `=> step(...)` is that one step
                    AST::NodeReferenceList steps;

                    if (chosen->scope != nullptr) {
                        steps = chosen->scope->children;
                    }

                    if (chosen->value != nullptr && chosen->value->get_node_type() != AST::NodeType::n_expr_void) {
                        steps.push_back(AST::make_ref(chosen->value));
                    }

                    every_case = walk(
                        steps,
                        0,
                        &after,
                        std::move(inner),
                        std::move(bound),
                        run,
                        chosen->token,
                        &out->next[ordinal]
                    ) && every_case;
                }

                return every_case;
            }

            case AST::NodeType::n_if_statement: {
                auto &split = static_cast<AST::IfStatementNode &>(*node);
                const std::optional<term_id_t> condition = term(split.condition, env, run, conditions);

                if (!condition.has_value()) {
                    return false;
                }

                const TokenReference here = token_of(node, run);

                out->kind = Compiler::KernelHint::Kind::t_if;
                out->terms = { *condition };
                out->next.resize(2);

                run.entry->steps[out] = [this, name = run.name, where = at(here), shown = _store.render(*condition),
                                         undefined = undefined_at(run, conditions)](const Compiler::KernelStop &stop) {
                    if (stop.what == "defined") {
                        undefined();
                        return;
                    }

                    unshown_step(name, where, fmt::format("a split on {}", shown));
                };

                Proof::Context holds = context;
                holds.assume(*condition, true);
                const bool then_closed = walk(
                    split.if_scope->children,
                    0,
                    &after,
                    std::move(holds),
                    env,
                    run,
                    here,
                    &out->next[0]
                );

                Proof::Context fails = context;
                fails.assume(*condition, false);

                const AST::NodeReferenceList none;
                const bool else_closed = walk(
                    split.else_scope != nullptr ? split.else_scope->children : none,
                    0,
                    &after,
                    std::move(fails),
                    env,
                    run,
                    here,
                    &out->next[1]
                );

                return then_closed && else_closed;
            }

            case AST::NodeType::n_scope:
                return walk(
                    static_cast<AST::ScopeNode &>(*node).children,
                    0,
                    &after,
                    std::move(context),
                    std::move(env),
                    run,
                    branch,
                    out
                );

            case AST::NodeType::n_expr_call: {
                auto &call = static_cast<AST::FunctionCallExprNode &>(*node);

                if (call.decl != nullptr && call.decl->is_law()) {
                    std::vector<term_id_t> arguments;

                    if (!apply(call, context, env, run, std::move(conditions), arguments, out)) {
                        return false;
                    }

                    const bool itself = call.decl == run.law;
                    const auto &assumed = run.entry->assumed_decls;
                    const auto assumption = std::find(assumed.begin(), assumed.end(), call.decl);

                    out->kind = itself ? Compiler::KernelHint::Kind::t_self : Compiler::KernelHint::Kind::t_use;
                    out->law = itself || assumption != assumed.end() ? nullptr : call.decl;

                    if (assumption != assumed.end()) {
                        out->assumption = static_cast<size_t>(assumption - assumed.begin());
                    }

                    out->terms = std::move(arguments);
                    out->next.resize(1);
                    out = &out->next[0];
                    continue;
                }

                // the rest of the proof is an induction on this measure
                if (call.decl != nullptr && call.decl->is_builtin()
                    && AST::builtin_kind_for(call.decl->builtin.value()) == AST::BuiltinKind::t_law_decreases) {
                    const std::optional<term_id_t> measured = call.arguments.size() == 1
                        ? term(call.arguments[0], env, run, conditions)
                        : std::nullopt;

                    if (call.arguments.size() == 1 && !measured.has_value()) {
                        return false;
                    }

                    if (!measured.has_value() || !_store.at(*measured).sort.is_int() || run.measure.has_value()) {
                        report<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                        return false;
                    }

                    // a signed measure is read as the kernel reads it: below zero is past every positive value
                    const Proof::Sort sort = _store.at(*measured).sort;
                    run.measure = sort.is_signed
                        ? _store.op(Proof::Op::t_cast, Proof::Sort::integer(sort.bits, false), { *measured })
                        : *measured;

                    out->kind = Compiler::KernelHint::Kind::t_induct;
                    out->terms = { *run.measure };
                    out->next.resize(1);

                    run.entry->steps[out] = [this, name = run.name, where = at(token_of(node, run)), shown = _store.render(*run.measure),
                                             undefined = undefined_at(run, conditions)](const Compiler::KernelStop &stop) {
                        if (stop.what == "defined") {
                            undefined();
                            return;
                        }

                        unshown_step(name, where, fmt::format("an induction on {}", shown));
                    };

                    out = &out->next[0];
                    continue;
                }

                const bool asserts = AST::is_assert_call(call)
                    || (call.decl != nullptr && call.decl->is_builtin()
                        && AST::builtin_kind_for(call.decl->builtin.value()) == AST::BuiltinKind::t_law_shows);

                if (asserts && !call.arguments.empty()) {
                    const std::optional<term_id_t> stated = term(call.arguments[0], env, run, conditions);

                    if (!stated.has_value()) {
                        return false;
                    }

                    out->kind = Compiler::KernelHint::Kind::t_assert;
                    out->terms = { *stated };
                    out->next.resize(1);

                    run.entry->steps[out] = [this, module = _module, where = at(token_of(node, run)),
                                             shown = _store.render(context.normalize(*stated)),
                                             undefined = undefined_at(run, conditions)](const Compiler::KernelStop &stop) {
                        _module = module;

                        if (stop.what == "defined") {
                            undefined();
                            return;
                        }

                        report<AST::Issue::ProofStepNotShown>(where, shown);
                    };

                    context.assume(*stated);
                    out = &out->next[0];
                    continue;
                }

                // a teardown the ownership pass planted
                if (call.decl != nullptr && call.decl->is_implicitly_generated) {
                    continue;
                }

                report<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                return false;
            }

            case AST::NodeType::n_release:
                continue;

            case AST::NodeType::n_func_return:
                close(context, run, token_of(node, run), out);
                return true;

            default:
                report<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                return false;
        }
    }

    if (rest != nullptr) {
        return walk(*rest->list, rest->index, rest->next, std::move(context), std::move(env), run, branch, out);
    }

    close(context, run, branch, out);
    return true;
}
