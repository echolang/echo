#include "Compiler/LawChecker.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTIssue.h"
#include "AST/ASTSourceToken.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/IfStatementNode.h"
#include "AST/MatchExprNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <utility>

namespace
{
    typedef AST::LawTranslator LawTranslator;
    typedef Compiler::LawVerdict LawVerdict;
    typedef Proof::term_id_t term_id_t;
};

const char *Compiler::advice_for(Proof::StuckReason reason)
{
    switch (reason) {
        case Proof::StuckReason::t_split_limit:
            return "the search gave up after too many case splits - a proof body can make the splits that matter";
        case Proof::StuckReason::t_fuel:
            return "unfolding the functions it calls did not finish";
        case Proof::StuckReason::t_goal:
        case Proof::StuckReason::t_none:
            return "a proof body can split the cases this is stuck on, or apply another law";
    }

    return "";
}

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

    _bundle.collector.collect_issue<AST::Issue::LawReachesUnprovable>(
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
    const std::string what = condition.function.empty()
        ? condition.what
        : fmt::format("{} in '{}'", condition.what, condition.function);

    // a label is drawn in the law's own file
    const bool here = condition.at.has_value() && condition.at->file() == name_token.file();

    _bundle.collector.collect_issue<AST::Issue::LawOperationNotShownDefined>(
        at(name_token),
        name,
        what,
        here ? *condition.at : name_token
    );
}

std::optional<term_id_t> Compiler::LawChecker::term(
    AST::ExprNode *expr,
    LawTranslator::Bindings &env,
    const Proof::Context &context,
    Run &run
)
{
    std::optional<term_id_t> read = _translator.term_of(expr, env);

    if (!read.has_value()) {
        report_refusal(run.name, run.name_token);
        return read;
    }

    // a step of a proof is defined where it stands, or it is no step
    for (const AST::DefinednessCondition &condition : _translator.take_conditions()) {
        if (_prover.prove(context, condition.holds).verdict != Proof::Verdict::t_proven) {
            report_undefined(run.name, run.name_token, condition);
            return std::nullopt;
        }
    }

    return read;
}

bool Compiler::LawChecker::close(const Proof::Context &context, Run &run, const TokenReference &branch)
{
    const Proof::Outcome outcome = _prover.prove(context, run.terms->claim);

    // only the search is stuck here: the kernel's builder may still find the certificate
    if (outcome.verdict != Proof::Verdict::t_proven) {
        defer(run.law, [this, where = at(branch), name = run.name, detail = outcome.detail, reason = outcome.reason] {
            _bundle.collector.collect_issue<AST::Issue::LawNotProven>(where, name, detail, advice_for(reason));
        });

        return false;
    }

    // what keeps the claim defined is shown where the claim is, with this branch's facts
    for (const AST::DefinednessCondition &condition : run.terms->conditions) {
        if (condition.premises >= run.terms->premises.size()
            && _prover.prove(context, condition.holds).verdict != Proof::Verdict::t_proven) {
            defer(run.law, [this, name = run.name, token = run.name_token, condition] {
                report_undefined(name, token, condition);
            });
            return false;
        }
    }

    return true;
}

bool Compiler::LawChecker::apply(
    AST::FunctionCallExprNode &call,
    Proof::Context &context,
    LawTranslator::Bindings &env,
    Run &run,
    std::vector<term_id_t> &arguments
)
{
    const AST::FunctionDeclNode *applied = call.decl;
    const TokenReference here = token_of(&call, run);
    const std::string applied_name = AST::law_display_name(*applied);
    const AST::LawTerms *terms = run.terms;

    if (applied != run.law) {
        const auto known = _entries.find(applied);

        if (known != _entries.end() && known->second.in_progress) {
            _bundle.collector.collect_issue<AST::Issue::CircularLawApplication>(at(here), run.name, applied_name);
            return false;
        }

        // a module boundary is not crossed yet: a law of another module was never checked here
        const AST::Module *applying = _module;
        const LawVerdict verdict = applied->body != nullptr ? check(*applied) : LawVerdict::t_not_proven;
        _module = applying;

        if (verdict != LawVerdict::t_proven && verdict != LawVerdict::t_assumed) {
            _bundle.collector.collect_issue<AST::Issue::LawBlockedBy>(at(here), run.name, applied_name);
            return false;
        }

        terms = &_entries.at(applied).terms.value();
    }

    Proof::Substitution replace;

    for (size_t i = 0; i < call.arguments.size() && i < terms->parameters.size(); i++) {
        const std::optional<term_id_t> argument = term(call.arguments[i], env, context, run);

        if (!argument.has_value()) {
            return false;
        }

        arguments.push_back(*argument);
        replace.emplace(terms->parameters[i], *argument);
    }

    if (applied == run.law) {
        run.self_applications.push_back(arguments);

        if (!run.first_self_application.has_value()) {
            run.first_self_application.emplace(here);
        }

        if (run.measure.has_value()) {
            const term_id_t smaller = _store.op(
                Proof::Op::t_lt,
                Proof::Sort::boolean(),
                { _store.substitute(*run.measure, replace), *run.measure }
            );

            // arithmetic the search cannot do is the kernel's bit-blasting, so only the kernel's no counts
            if (_prover.prove(context, smaller).verdict != Proof::Verdict::t_proven) {
                defer(run.law, [this, where = at(here), name = run.name, shown = _store.render(smaller)] {
                    _bundle.collector.collect_issue<AST::Issue::LawMeasureNotSmaller>(where, name, shown);
                });
                run.deferred_step = true;
            }
        }
    }

    // a law holds where its premises do, so each is owed before the claim may be used
    for (term_id_t premise : terms->premises) {
        const term_id_t owed = _store.substitute(premise, replace);

        if (_prover.prove(context, owed).verdict != Proof::Verdict::t_proven) {
            _bundle.collector.collect_issue<AST::Issue::LawPremiseNotShown>(
                at(here),
                applied_name,
                _store.render(context.normalize(owed))
            );
            return false;
        }
    }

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

        switch (node->get_node_type()) {
            case AST::NodeType::n_vardecl: {
                auto &local = static_cast<AST::VarDeclNode &>(*node);

                // a match binding, already standing for the field it names
                if (env.find(&local) != env.end()) {
                    continue;
                }

                if (local.init_expr == nullptr) {
                    _bundle.collector.collect_issue<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                    return false;
                }

                const std::optional<term_id_t> value = term(local.init_expr, env, context, run);

                if (!value.has_value()) {
                    return false;
                }

                env[&local] = *value;
                continue;
            }

            case AST::NodeType::n_expr_match: {
                auto &match = static_cast<AST::MatchExprNode &>(*node);

                if (match.subject == nullptr || match.subject->init_expr == nullptr) {
                    _bundle.collector.collect_issue<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                    return false;
                }

                const std::optional<term_id_t> subject = term(match.subject->init_expr, env, context, run);

                if (!subject.has_value()) {
                    return false;
                }

                if (!_store.at(*subject).sort.is_data()) {
                    _bundle.collector.collect_issue<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                    return false;
                }

                const Proof::datatype_id_t datatype = _store.at(*subject).sort.datatype;
                const size_t cases = _store.datatype(datatype).constructors.size();
                bool every_case = true;

                out->kind = Compiler::KernelHint::Kind::t_match;
                out->terms = { *subject };
                out->next.resize(cases);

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
                        _bundle.collector.collect_issue<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                        return false;
                    }

                    // the case is assumed through fresh names for its fields, which the bindings then read
                    const size_t fields = _store.datatype(datatype).constructors[ordinal].fields.size();
                    std::vector<term_id_t> parts;

                    for (size_t field = 0; field < fields; field++) {
                        parts.push_back(_store.field_variable(
                            *subject,
                            static_cast<uint32_t>(ordinal),
                            static_cast<uint32_t>(field))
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
                const std::optional<term_id_t> condition = term(split.condition, env, context, run);

                if (!condition.has_value()) {
                    return false;
                }

                const TokenReference here = token_of(node, run);

                out->kind = Compiler::KernelHint::Kind::t_if;
                out->terms = { *condition };
                out->next.resize(2);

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

                    if (!apply(call, context, env, run, arguments)) {
                        return false;
                    }

                    const bool itself = call.decl == run.law;
                    out->kind = itself ? Compiler::KernelHint::Kind::t_self : Compiler::KernelHint::Kind::t_use;
                    out->law = itself ? nullptr : call.decl;
                    out->terms = std::move(arguments);
                    out->next.resize(1);
                    out = &out->next[0];
                    continue;
                }

                // the rest of the proof is an induction on this measure
                if (call.decl != nullptr && call.decl->is_builtin()
                    && AST::builtin_kind_for(call.decl->builtin.value()) == AST::BuiltinKind::t_law_decreases) {
                    const std::optional<term_id_t> measured = call.arguments.size() == 1
                        ? term(call.arguments[0], env, context, run)
                        : std::nullopt;

                    if (call.arguments.size() == 1 && !measured.has_value()) {
                        return false;
                    }

                    if (!measured.has_value() || !_store.at(*measured).sort.is_int() || run.measure.has_value()) {
                        _bundle.collector.collect_issue<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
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
                    out = &out->next[0];
                    continue;
                }

                if (AST::is_assert_call(call) && !call.arguments.empty()) {
                    const std::optional<term_id_t> stated = term(call.arguments[0], env, context, run);

                    if (!stated.has_value()) {
                        return false;
                    }

                    Proof::Outcome outcome = _prover.prove(context, *stated);

                    // values that break the step under everything assumed here are an answer
                    if (outcome.verdict != Proof::Verdict::t_proven) {
                        std::vector<term_id_t> known;

                        for (const auto &[left, right] : context.assumed()) {
                            known.push_back(right == _store.true_term() ? left
                                : right == _store.false_term() ? _store.negate(left)
                                : _store.eq(left, right));
                        }

                        const Proof::Outcome decided = _prover.discharge(known, *stated);

                        if (decided.verdict == Proof::Verdict::t_refuted) {
                            outcome = decided;
                        }
                    }

                    if (outcome.verdict == Proof::Verdict::t_refuted) {
                        _bundle.collector.collect_issue<AST::Issue::ProofStepNotShown>(
                            at(token_of(node, run)),
                            outcome.detail
                        );
                        return false;
                    }

                    // a step the search is only stuck on is the kernel's to show
                    if (outcome.verdict != Proof::Verdict::t_proven) {
                        defer(run.law, [this, where = at(token_of(node, run)), detail = outcome.detail] {
                            _bundle.collector.collect_issue<AST::Issue::ProofStepNotShown>(where, detail);
                        });
                        run.deferred_step = true;
                    }

                    context.assume(*stated);

                    out->kind = Compiler::KernelHint::Kind::t_assert;
                    out->terms = { *stated };
                    out->next.resize(1);
                    out = &out->next[0];
                    continue;
                }

                // a teardown the ownership pass planted
                if (call.decl != nullptr && call.decl->is_implicitly_generated) {
                    continue;
                }

                _bundle.collector.collect_issue<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                return false;
            }

            case AST::NodeType::n_release:
                continue;

            case AST::NodeType::n_func_return:
                return close(context, run, token_of(node, run));

            default:
                _bundle.collector.collect_issue<AST::Issue::NotAProofStep>(at(token_of(node, run)), run.name);
                return false;
        }
    }

    if (rest != nullptr) {
        return walk(*rest->list, rest->index, rest->next, std::move(context), std::move(env), run, branch, out);
    }

    return close(context, run, branch);
}
