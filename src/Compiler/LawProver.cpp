#include "Compiler/LawProver.h"

#include "Compiler/ArtifactFile.h"
#include "Compiler/ArtifactSeal.h"
#include "Compiler/KernelStatement.h"
#include "Compiler/LawCertification.h"
#include "Compiler/LawLock.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTFile.h"
#include "AST/ASTIssue.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawTerm.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/IfStatementNode.h"
#include "AST/MatchExprNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "Proof/ProofContext.h"
#include "Proof/ProofProver.h"
#include "Proof/ProofTerm.h"

#include <fmt/core.h>

#include <algorithm>
#include <functional>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace
{
    using AST::LawTranslator;
    using Compiler::LawVerdict;
    using Proof::term_id_t;

    const char *advice_for(Proof::StuckReason reason)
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

    class Checker
    {
    public:
        explicit Checker(AST::Bundle &bundle)
            : _bundle(bundle), _translator(_store, AST::axiom_vouched_functions(bundle)), _prover(_store) {}

        // where an inherited law is reported: at the conformer, under the conformer's name
        struct Site
        {
            const AST::Module *module = nullptr;
            TokenReference token;
            std::string name;

            // the type whose functions answer the interface's requirements
            const AST::ComplexType *conformer = nullptr;
        };

        void owe(const AST::FunctionDeclNode &law, Site site) {
            _sites.emplace(&law, std::move(site));
        }

        LawVerdict check(const AST::FunctionDeclNode &law);

        // why a law `check` answered t_unprovable for could not be read
        std::string refusal_of(const AST::FunctionDeclNode &law) const {
            const auto known = _entries.find(&law);
            return known != _entries.end() ? known->second.refusal : "";
        }

        // the kernel's word on every law the search proved: one that it does not accept is not proven
        struct Identity
        {
            Compiler::KernelStatement::SpecificationParts parts;
            std::string verification;
            std::vector<std::string> axioms;
            std::vector<std::string> targets;
        };

        // every law read, by what it means and by what checking it read
        std::unordered_map<const AST::FunctionDeclNode *, Identity> identities();

        void certify(
            std::unordered_map<const AST::FunctionDeclNode *, LawVerdict> &verdicts,
            const Compiler::LawRun &run,
            const std::unordered_map<const AST::FunctionDeclNode *, Identity> &identities);

        void ask_kernel(
            std::unordered_map<const AST::FunctionDeclNode *, LawVerdict> &verdicts,
            const Compiler::LawRun &run,
            const std::unordered_map<const AST::FunctionDeclNode *, Identity> &identities);

        // what a run reports about a law beyond its verdict
        void describe(const AST::FunctionDeclNode *law, Compiler::LawResult &result) const {
            const auto known = _entries.find(law);

            if (known == _entries.end() || !known->second.terms.has_value()) {
                return;
            }

            const AST::LawTerms &terms = known->second.terms.value();

            for (term_id_t premise : terms.premises) {
                result.statement += (result.statement.empty() ? "" : ", ") + _store.render(premise);
            }

            result.statement += (result.statement.empty() ? "" : " => ") + _store.render(terms.claim);
            result.vacuity = known->second.vacuity;

            if (known->second.verdict == LawVerdict::t_refuted) {
                result.counterexample = known->second.counterexample_text;
            }

            if (!known->second.rejection.empty()) {
                result.detail = known->second.rejection;
            }
        }

        // where a law is reported
        std::optional<AST::CodeRef> site_of(const AST::FunctionDeclNode *law) const {
            const auto known = _entries.find(law);

            if (known == _entries.end() || !known->second.name_token.has_value()) {
                return std::nullopt;
            }

            return known->second.site();
        }


    private:
        struct Entry
        {
            bool in_progress = true;
            LawVerdict verdict = LawVerdict::t_not_proven;
            std::optional<AST::LawTerms> terms;
            std::string refusal;

            // what its proof body did, for the kernel's builder
            Compiler::KernelHint hint;
            std::string name;
            const AST::Module *module = nullptr;
            std::optional<TokenReference> name_token;

            // what its name is filed under
            std::vector<const AST::FunctionDeclNode *> targets;

            // the search alone did not prove it, and said why only through a deferred diagnostic
            bool kernel_may_try = false;

            // the values the search says break it, for the kernel to confirm
            std::optional<Proof::Assignment> counterexample;
            std::string counterexample_text;

            // `vacuous` or `satisfiable`, as `LawResult::vacuity`
            std::string vacuity;

            // the first step the kernel refused of a certificate from proofs/
            std::string rejection;

            // where it is reported. set once `check` finishes it
            AST::CodeRef site() const { return AST::CodeRef { module, name_token->make_slice() }; }
        };

        std::set<Proof::function_id_t> target_ids(const Entry &entry) const {
            std::set<Proof::function_id_t> targets;

            for (const AST::FunctionDeclNode *target : entry.targets) {
                if (const std::optional<Proof::function_id_t> id = _translator.function_id(target)) {
                    targets.insert(*id);
                }
            }

            return targets;
        }

        struct Continuation
        {
            const AST::NodeReferenceList *list;
            size_t index;
            const Continuation *next;
        };

        // the law whose proof is being walked
        struct Run
        {
            const AST::FunctionDeclNode *law;
            std::string name;
            const AST::LawTerms *terms;
            TokenReference name_token;
            std::vector<std::vector<term_id_t>> self_applications;
            std::optional<TokenReference> first_self_application;

            // what `law::decreases` named, unsigned: each later application of the law to itself owes a smaller one
            std::optional<term_id_t> measure;

            // a step the search could not show and the kernel may: the walk goes on, and is not a proof
            bool deferred_step = false;
        };

        AST::CodeRef at(const TokenReference &token) const {
            return AST::CodeRef { _module, token.make_slice() };
        }

        TokenReference token_of(const AST::Node *node, const Run &run) const {
            const TokenReference *token = node != nullptr ? AST::source_token_of(*node) : nullptr;
            return token != nullptr ? *token : run.name_token;
        }

        std::string refusal_sentence() const;
        void report_refusal(const std::string &name, const TokenReference &name_token);
        void report_undefined(const std::string &name, const TokenReference &name_token, const AST::DefinednessCondition &condition);

        std::optional<term_id_t> term(
            AST::ExprNode *expr, LawTranslator::Bindings &env, const Proof::Context &context, Run &run);

        bool walk(
            const AST::NodeReferenceList &list,
            size_t index,
            const Continuation *rest,
            Proof::Context context,
            LawTranslator::Bindings env,
            Run &run,
            const TokenReference &branch,
            Compiler::KernelHint *out);

        bool close(const Proof::Context &context, Run &run, const TokenReference &branch);
        bool apply(
            AST::FunctionCallExprNode &call,
            Proof::Context &context,
            LawTranslator::Bindings &env,
            Run &run,
            std::vector<term_id_t> &arguments);

        AST::Bundle &_bundle;
        const AST::Module *_module = nullptr;
        Proof::TermStore _store;
        LawTranslator _translator;
        Proof::Prover _prover;
        std::unordered_map<const AST::FunctionDeclNode *, Entry> _entries;
        std::unordered_map<const AST::FunctionDeclNode *, Site> _sites;

        // in the order each finished, which puts a law after every law its proof applies
        std::vector<const AST::FunctionDeclNode *> _finished;

        // what the search reports where it got stuck, held until the kernel has had its say
        std::unordered_map<const AST::FunctionDeclNode *, std::vector<std::function<void()>>> _deferred;

        void defer(const AST::FunctionDeclNode *law, std::function<void()> report) {
            _deferred[law].push_back(std::move(report));
        }
    };

    std::string Checker::refusal_sentence() const
    {
        const AST::LawRefusal &refusal = _translator.refusal();

        // a refusal that already names the function does not need it named again
        const bool names_function = refusal.function.empty()
            || refusal.what.find(fmt::format("'{}'", refusal.function)) != std::string::npos;

        return names_function ? refusal.what : fmt::format("{} in '{}'", refusal.what, refusal.function);
    }

    void Checker::report_refusal(const std::string &name, const TokenReference &name_token)
    {
        const AST::LawRefusal &refusal = _translator.refusal();

        _bundle.collector.collect_issue<AST::Issue::LawReachesUnprovable>(
            at(name_token),
            name,
            refusal_sentence(),
            refusal.at.has_value() && refusal.at->file() == name_token.file() ? *refusal.at : name_token);
    }

    void Checker::report_undefined(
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
            at(name_token), name, what, here ? *condition.at : name_token);
    }

    std::optional<term_id_t> Checker::term(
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

    bool Checker::close(const Proof::Context &context, Run &run, const TokenReference &branch)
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

    bool Checker::apply(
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
                    Proof::Op::t_lt, Proof::Sort::boolean(), { _store.substitute(*run.measure, replace), *run.measure });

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
                    at(here), applied_name, _store.render(context.normalize(owed)));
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

    bool Checker::walk(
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
                                *subject, static_cast<uint32_t>(ordinal), static_cast<uint32_t>(field)));
                        }

                        Proof::Context inner = context;
                        inner.assume_equal(
                            *subject, _store.ctor(datatype, static_cast<uint32_t>(ordinal), std::move(parts)));

                        LawTranslator::Bindings bound = env;
                        bound[match.subject] = *subject;

                        for (size_t i = 0; i < chosen->bindings.size() && !chosen->is_else(); i++) {
                            bound[chosen->bindings[i]] = _store.proj(
                                *subject, static_cast<uint32_t>(ordinal), static_cast<uint32_t>(i));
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
                            steps, 0, &after, std::move(inner), std::move(bound), run, chosen->token, &out->next[ordinal])
                            && every_case;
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
                        split.if_scope->children, 0, &after, std::move(holds), env, run, here, &out->next[0]);

                    Proof::Context fails = context;
                    fails.assume(*condition, false);

                    const AST::NodeReferenceList none;
                    const bool else_closed = walk(
                        split.else_scope != nullptr ? split.else_scope->children : none,
                        0, &after, std::move(fails), env, run, here, &out->next[1]);

                    return then_closed && else_closed;
                }

                case AST::NodeType::n_scope:
                    return walk(
                        static_cast<AST::ScopeNode &>(*node).children, 0, &after, std::move(context), std::move(env),
                        run, branch, out);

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
                                at(token_of(node, run)), outcome.detail);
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

    LawVerdict Checker::check(const AST::FunctionDeclNode &law)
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

        const AST::LawTargets targets = AST::resolve_law_targets(
            _bundle, law.template_ref != nullptr ? *law.template_ref : law, inherited ? site->second.conformer : nullptr);

        for (const TokenReference &unknown : targets.unknown) {
            _bundle.collector.collect_issue<AST::Issue::UnknownLawTarget>(at(unknown), name, unknown.value());
        }

        if (!targets.unknown.empty()) {
            return finish(LawVerdict::t_not_proven);
        }

        entry.targets.assign(targets.decls.begin(), targets.decls.end());
        const bool has_proof = law.proof_decl != nullptr && law.proof_decl->body != nullptr;

        // every operation the statement reaches is defined where the premises before it hold. the
        // claim's, with a proof, are shown per branch instead
        bool definedness_deferred = false;

        for (const AST::DefinednessCondition &condition : terms.conditions) {
            const size_t given = std::min(condition.premises, terms.premises.size());

            if (has_proof && given == terms.premises.size()) {
                continue;
            }

            const std::vector<term_id_t> hypotheses(terms.premises.begin(), terms.premises.begin() + given);
            const Proof::Verdict shown = _prover.discharge(hypotheses, condition.holds).verdict;

            if (shown == Proof::Verdict::t_proven) {
                continue;
            }

            // values where it fails are an answer. a search that is only stuck leaves it to the kernel,
            // whose claim is defined wherever it holds; an axiom is never asked
            if (shown == Proof::Verdict::t_refuted || AST::law_is_axiom(law)) {
                report_undefined(name, name_token, condition);
                return finish(LawVerdict::t_not_proven);
            }

            defer(&law, [this, module, name, name_token, condition] {
                _module = module;
                report_undefined(name, name_token, condition);
            });
            definedness_deferred = true;
        }

        // read, so a proof can apply it, and never proven
        if (AST::law_is_axiom(law)) {
            return finish(LawVerdict::t_assumed);
        }

        if (law.proof_decl == nullptr || law.proof_decl->body == nullptr) {
            const Proof::Outcome outcome = _prover.discharge(terms.premises, terms.claim);

            switch (outcome.verdict) {
                case Proof::Verdict::t_proven:
                    if (outcome.vacuous) {
                        _bundle.collector.collect_issue<AST::Issue::LawPremisesUnsatisfiable>(at(name_token), name);
                        entry.vacuity = "vacuous";
                    }

                    // the claim follows, and only the kernel can say it is defined
                    if (definedness_deferred) {
                        entry.kernel_may_try = true;
                        return finish(LawVerdict::t_not_proven);
                    }

                    return finish(LawVerdict::t_proven);

                // false only once the kernel has evaluated it so
                case Proof::Verdict::t_refuted:
                    entry.counterexample = outcome.counterexample;
                    entry.counterexample_text = outcome.detail;
                    defer(&law, [this, where = at(name_token), name, detail = outcome.detail] {
                        _bundle.collector.collect_issue<AST::Issue::LawRefuted>(where, name, detail);
                    });
                    return finish(LawVerdict::t_refuted);

                case Proof::Verdict::t_stuck: {
                    const std::string advice = inherited
                        ? fmt::format(
                            "write `law {} {{ }}` in the type's body to split the cases this is "
                            "stuck on, or to apply another law",
                            AST::law_display_name(law))
                        : advice_for(outcome.reason);

                    defer(&law, [this, where = at(name_token), name, detail = outcome.detail, advice] {
                        _bundle.collector.collect_issue<AST::Issue::LawNotProven>(where, name, detail, advice);
                    });
                    entry.kernel_may_try = true;
                    return finish(LawVerdict::t_not_proven);
                }
            }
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

            _bundle.collector.collect_issue<AST::Issue::ProofParametersDiffer>(
                at(AST::law_name_token(proof)), name, wanted);

            return finish(LawVerdict::t_not_proven);
        }

        Proof::Context context(_store);

        for (term_id_t premise : terms.premises) {
            context.assume(premise);
        }

        if (context.inconsistent()) {
            _bundle.collector.collect_issue<AST::Issue::LawPremisesUnsatisfiable>(at(name_token), name);
            entry.vacuity = "vacuous";
        }

        LawTranslator::Bindings env;

        for (size_t i = 0; i < proof.args.size() && i < terms.parameters.size(); i++) {
            env.emplace(proof.args[i], terms.parameters[i]);
        }

        Run run { &law, name, &terms, name_token, {}, std::nullopt };

        const size_t errors = _bundle.collector.error_count();
        bool proven = walk(proof.body->children, 0, nullptr, context, env, run, name_token, &entry.hint)
            && !run.deferred_step && !definedness_deferred;

        // nothing but the search being stuck stopped it, so the kernel may still find a certificate
        entry.kernel_may_try = !proven && _bundle.collector.error_count() == errors
            && _deferred.contains(&law);
        _module = module;

        // one parameter has to shrink at every application of the law to itself, or the argument is circular
        if (proven && !run.self_applications.empty() && !run.measure.has_value()) {
            bool descends = false;

            for (size_t index = 0; index < terms.parameters.size() && !descends; index++) {
                descends = std::all_of(
                    run.self_applications.begin(), run.self_applications.end(), [&](const auto &arguments) {
                        return index < arguments.size()
                            && _store.descends_into(arguments[index], terms.parameters[index]);
                    });
            }

            if (!descends) {
                _bundle.collector.collect_issue<AST::Issue::LawApplicationNotSmaller>(
                    at(run.first_self_application.value()), name);
                proven = false;
            }
        }

        return finish(proven ? LawVerdict::t_proven : LawVerdict::t_not_proven);
    }

    // what a cached certificate's seal is keyed under
    constexpr const char *k_certificate_seal = "law-certificate";

    // what `--emit-obligations` writes beside the statement, for whoever writes a certificate by hand
    constexpr const char *k_certificate_grammar = R"(a certificate is one line: `(verification HEX)` naming what it was written for,
then the proof. the statement it proves is statement.core, never the certificate.

  PROOF  (close DERIV)                        the goal follows from DERIV
         (cut ATOM DERIV PROOF)               ATOM follows, and is a hypothesis of PROOF
         (split VAR (GEN...) ((FRESH...)...) (PROOF...))
                                              one PROOF per constructor of VAR, by induction
         (boolCases TERM DERIV PROOF PROOF)   TERM is true, then false; DERIV shows it defined
  ATOM   (defined TERM) | (same TERM TERM)
  DERIV  (hyp N) | (lemma K (TERM...) (DERIV...) (DERIV...)) | (refl TERM) | (symm DERIV)
         | (trans DERIV DERIV) | (definedOfSame DERIV DERIV) | (rewrite N ATOM DERIV DERIV)
         | (compute TERM TERM FUEL) | (computeDefined TERM FUEL) | (leaf TERM)
         | (ctorDefined D C (TERM...) (DERIV...)) | (strict DERIV N)
         | (unfold FN TY (TERM...) (DERIV...)) | (matchCtor TY D C (TERM...) (TERM...) (DERIV...))
         | (iteTrue TERM TERM TERM DERIV) | (iteFalse TERM TERM TERM DERIV) | (eqTrue DERIV)
         | (eqRefl TY TY DERIV) | (opDefined TERM (DERIV...) (DERIV...))
         | (iteDefined TERM TERM TERM DERIV DERIV DERIV) | (remBelow TERM DERIV DERIV)
         | (bvDecide (N...) TERM DERIV "LRAT") | (ring W TERM TERM DERIV DERIV)
  TERM, TY  as in statement.core

each rule's meaning and side conditions are kernel/EchoKernel/Logic/Check.lean.
)";

    // a law's certificate file: its name with `::` as `.`, which every file system can spell
    std::string certificate_file(const std::string &law)
    {
        std::string out;

        for (size_t i = 0; i < law.size(); i++) {
            if (law.compare(i, 2, "::") == 0) {
                out += '.';
                i++;
            }
            else {
                out += law[i];
            }
        }

        return out + ".cert";
    }

    // `(verification <hex>)` then the certificate, both one line
    struct Offered
    {
        std::string verification;
        std::string proof;
    };

    std::optional<Offered> read_offered(const std::filesystem::path &path)
    {
        std::ifstream in(path);
        Offered offered;
        std::string header;

        if (!in || !std::getline(in, header) || !std::getline(in, offered.proof)) {
            return std::nullopt;
        }

        const std::string prefix = "(verification ";

        if (header.rfind(prefix, 0) == 0 && header.size() > prefix.size()) {
            offered.verification = header.substr(prefix.size(), header.size() - prefix.size() - 1);
        }

        return offered;
    }

    void Checker::certify(
        std::unordered_map<const AST::FunctionDeclNode *, LawVerdict> &verdicts,
        const Compiler::LawRun &run,
        const std::unordered_map<const AST::FunctionDeclNode *, Identity> &identities
    )
    {
        ask_kernel(verdicts, run, identities);

        // what the kernel did not rescue is reported as the search found it, in the order laws finished
        for (const AST::FunctionDeclNode *law : _finished) {
            const auto deferred = _deferred.find(law);

            if (deferred == _deferred.end()) {
                continue;
            }

            for (const std::function<void()> &report : deferred->second) {
                report();
            }
        }

        _deferred.clear();
    }

    void Checker::ask_kernel(
        std::unordered_map<const AST::FunctionDeclNode *, LawVerdict> &verdicts,
        const Compiler::LawRun &run,
        const std::unordered_map<const AST::FunctionDeclNode *, Identity> &identities
    )
    {
        Compiler::KernelStatement statement(_store);
        std::vector<const AST::FunctionDeclNode *> laws;

        for (const AST::FunctionDeclNode *law : _finished) {
            const Entry &entry = _entries.at(law);

            if (entry.verdict == LawVerdict::t_assumed) {
                statement.add_axiom(entry.name, law, entry.terms.value());
            }
        }

        const auto refuting = [&](const AST::FunctionDeclNode *law) {
            const Entry &entry = _entries.at(law);
            return entry.verdict == LawVerdict::t_refuted && entry.counterexample.has_value();
        };

        for (const AST::FunctionDeclNode *law : _finished) {
            const Entry &entry = _entries.at(law);

            if (entry.verdict == LawVerdict::t_proven || entry.kernel_may_try || refuting(law)) {
                statement.add_law(Compiler::KernelLaw { entry.name, law, &entry.terms.value(), entry.hint, target_ids(entry) });
                laws.push_back(law);
            }
        }

        if (laws.empty()) {
            return;
        }

        // a target the statement never calls is a body the law says nothing about
        for (size_t i = 0; i < laws.size(); i++) {
            const Entry &entry = _entries.at(laws[i]);
            const std::set<Proof::function_id_t> reached = statement.reached(i);

            if (refuting(laws[i])) {
                continue;
            }

            for (const AST::FunctionDeclNode *target : entry.targets) {
                const std::optional<Proof::function_id_t> id = _translator.function_id(target);

                if (!id.has_value() || !reached.contains(*id)) {
                    _bundle.collector.collect_issue<AST::Issue::LawTargetNotReached>(
                        entry.site(), entry.name, target->func_name());
                    _entries.at(laws[i]).kernel_may_try = false;
                    _entries.at(laws[i]).verdict = LawVerdict::t_not_proven;
                    verdicts[laws[i]] = LawVerdict::t_not_proven;
                }
            }
        }

        for (AST::LawTranslator::Domain &domain : _translator.model_domains()) {
            statement.add_domain(domain.function, std::move(domain.premises));
        }

        for (const AST::LawTranslator::LoopLemma &lemma : _translator.loop_lemmas()) {
            statement.add_loop_lemma(lemma.function, lemma.premises, lemma.claim, lemma.measures);
        }

        // a certificate written beside the module is offered in place of the one the builder would find
        const Compiler::KernelStatement::Rendered rendered = statement.render();
        const std::string statement_text = rendered.text();
        std::string text = statement_text;
        std::vector<std::optional<Offered>> offered(laws.size());

        for (size_t i = 0; i < laws.size(); i++) {
            const Entry &entry = _entries.at(laws[i]);

            if (entry.module == nullptr || entry.module->proofs_directory.empty()) {
                continue;
            }

            offered[i] = read_offered(entry.module->proofs_directory / certificate_file(entry.name));

            if (offered[i].has_value()) {
                text += fmt::format("(certificate {} {})\n", statement.position_of(i), offered[i]->proof);
            }
        }

        // a value for every parameter, the ones the assignment leaves free chosen freely
        const auto values_of = [&](const Entry &entry, const Proof::Assignment &assignment) -> std::optional<std::string> {
            std::string out;

            for (term_id_t parameter : entry.terms->parameters) {
                const auto given = std::find_if(assignment.begin(), assignment.end(), [&](const auto &pair) {
                    return pair.first == parameter;
                });

                const std::optional<term_id_t> value = given != assignment.end()
                    ? std::optional<term_id_t>(given->second)
                    : _prover.some_value(_store.at(parameter).sort);

                if (!value.has_value()) {
                    return std::nullopt;
                }

                out += (out.empty() ? "" : " ") + statement.value(*value);
            }

            return "(" + out + ")";
        };

        // the search's counterexamples and witnesses, each judged by the kernel's evaluator
        for (size_t i = 0; i < laws.size(); i++) {
            const Entry &entry = _entries.at(laws[i]);

            if (refuting(laws[i])) {
                if (const std::optional<std::string> values = values_of(entry, *entry.counterexample)) {
                    text += fmt::format("(refute {} {})\n", statement.position_of(i), *values);
                }
            }
            else if (run.witnesses && !entry.terms->premises.empty() && entry.vacuity.empty()) {
                const std::optional<Proof::Assignment> found = _prover.witness(entry.terms->premises);
                const std::optional<std::string> values = found.has_value() ? values_of(entry, *found) : std::nullopt;

                if (values.has_value()) {
                    text += fmt::format("(witness {} {})\n", statement.position_of(i), *values);
                }
            }
        }

        // what the kernel accepted before is tried first, and rebuilt only when it no longer checks
        const bool caching = !run.certificate_cache.empty();
        std::vector<std::filesystem::path> cached;
        std::vector<bool> hit;

        if (caching) {
            std::vector<std::string> verifications;

            for (const AST::FunctionDeclNode *law : laws) {
                const auto identity = identities.find(law);
                verifications.push_back(identity != identities.end() ? identity->second.verification : "");
            }

            for (const std::string &key : statement.certificate_keys(rendered, verifications)) {
                cached.push_back(run.certificate_cache / (key + ".cert"));
                const std::optional<std::string> proof = Compiler::artifact_is_sealed(cached.back(), k_certificate_seal)
                    ? Compiler::read_whole_file(cached.back())
                    : std::nullopt;

                hit.push_back(proof.has_value());

                if (proof.has_value()) {
                    text += fmt::format("(cached {} {})\n", cached.size() - 1, *proof);
                }
            }
        }

        // a domain or loop lemma a past run proved is offered the same way, by its function's index here
        std::vector<std::pair<size_t, std::filesystem::path>> lemma_files;

        if (caching) {
            for (const auto &[function, key] : Compiler::KernelStatement::lemma_keys(rendered)) {
                lemma_files.emplace_back(function, run.certificate_cache / (key + ".lemma"));
                const std::filesystem::path &file = lemma_files.back().second;

                if (Compiler::artifact_is_sealed(file, k_certificate_seal)) {
                    if (const std::optional<std::string> proof = Compiler::read_whole_file(file)) {
                        text += fmt::format("(cached-lemma {} {})\n", function, *proof);
                    }
                }
            }
        }

        const bool emitting = !run.emit_obligations.empty();
        const std::vector<size_t> owners = statement.kernel_owners();
        const Compiler::KernelAnswer raw = Compiler::run_law_kernel(text, owners.size(), emitting || caching);

        if (caching && raw.failure.empty()) {
            std::error_code error;
            std::filesystem::create_directories(run.certificate_cache, error);

            for (size_t k = 0; k < cached.size(); k++) {
                if (raw.proven[k] && !hit[k] && !raw.certificates[k].empty()
                    && Compiler::write_artifact_file(cached[k], raw.certificates[k])) {
                    Compiler::seal_artifact(cached[k], k_certificate_seal);
                }
            }

            std::set<std::filesystem::path> current(cached.begin(), cached.end());

            for (const auto &[function, file] : lemma_files) {
                current.insert(file);
                const auto taken = raw.lemmas.find(function);

                if (taken != raw.lemmas.end() && !taken->second.empty()
                    && Compiler::read_whole_file(file) != taken->second
                    && Compiler::write_artifact_file(file, taken->second)) {
                    Compiler::seal_artifact(file, k_certificate_seal);
                }
            }

            // what no law of this run reads is gone, so the cache holds one run's certificates at most
            for (const auto &file : std::filesystem::directory_iterator(run.certificate_cache, error)) {
                const std::filesystem::path extension = file.path().extension();

                if ((extension == ".cert" || extension == ".lemma") && !current.contains(file.path())) {
                    std::filesystem::remove(file.path(), error);
                    std::filesystem::remove(Compiler::seal_path_of(file.path()), error);
                }
            }
        }

        // a law is proven when its own line and every premise's definedness are
        Compiler::KernelAnswer answer;
        answer.failure = raw.failure;

        if (raw.failure.empty()) {
            answer.proven.assign(laws.size(), true);
            answer.certificates.assign(laws.size(), "");
            answer.refuted.assign(laws.size(), false);
            answer.witnessed.assign(laws.size(), false);
            answer.reasons.assign(laws.size(), "");

            for (size_t k = 0; k < owners.size(); k++) {
                answer.proven[owners[k]] = answer.proven[owners[k]] && raw.proven[k];
            }

            for (size_t i = 0; i < laws.size(); i++) {
                answer.certificates[i] = raw.certificates[statement.position_of(i)];
                answer.refuted[i] = raw.refuted[statement.position_of(i)];
                answer.witnessed[i] = raw.witnessed[statement.position_of(i)];
                answer.reasons[i] = raw.reasons[statement.position_of(i)];
            }
        }

        if (emitting) {
            std::error_code error;
            std::filesystem::create_directories(run.emit_obligations, error);
            std::ofstream(run.emit_obligations / "statement.core", std::ios::binary) << statement_text;
            std::ofstream(run.emit_obligations / "certificate.grammar", std::ios::binary) << k_certificate_grammar;

            for (size_t i = 0; i < laws.size() && i < answer.certificates.size(); i++) {
                const auto identity = identities.find(laws[i]);

                if (answer.certificates[i].empty() || identity == identities.end()) {
                    continue;
                }

                std::ofstream(run.emit_obligations / certificate_file(_entries.at(laws[i]).name), std::ios::binary)
                    << fmt::format("(verification {})\n{}\n", identity->second.verification, answer.certificates[i]);
            }
        }

        const auto settle = [&](const AST::FunctionDeclNode *law, LawVerdict verdict) {
            _entries.at(law).verdict = verdict;
            verdicts[law] = verdict;
        };

        // the search's counterexample stands only once the kernel has evaluated it
        const auto unconfirmed = [&](const AST::FunctionDeclNode *law) {
            const Entry &entry = _entries.at(law);
            _deferred[law] = { [this, where = entry.site(),
                                   name = entry.name, detail = entry.counterexample_text] {
                _bundle.collector.collect_issue<AST::Issue::LawRefutationUnconfirmed>(where, name, detail);
            } };
        };

        if (!answer.failure.empty()) {
            const Entry &first = _entries.at(laws.front());
            _bundle.collector.collect_issue<AST::Issue::LawCheckerUnavailable>(
                first.site(), answer.failure);

            for (const AST::FunctionDeclNode *law : laws) {
                if (refuting(law)) {
                    unconfirmed(law);
                }

                settle(law, LawVerdict::t_no_kernel);
            }

            return;
        }

        for (size_t i = 0; i < laws.size(); i++) {
            Entry &tried = _entries.at(laws[i]);

            if (refuting(laws[i])) {
                if (!answer.refuted[i]) {
                    unconfirmed(laws[i]);
                    settle(laws[i], LawVerdict::t_not_proven);
                }

                continue;
            }

            if (run.witnesses && !tried.terms->premises.empty() && tried.vacuity.empty()) {
                tried.vacuity = answer.witnessed[i] ? "satisfiable" : "unknown";
            }

            // the search was stuck and the kernel was not: its certificate is the proof
            if (tried.kernel_may_try) {
                if (answer.proven[i]) {
                    settle(laws[i], LawVerdict::t_proven);
                    _deferred.erase(laws[i]);
                }

                continue;
            }

            if (answer.proven[i] || tried.verdict != LawVerdict::t_proven) {
                continue;
            }

            const AST::CodeRef here { tried.module, tried.name_token->make_slice() };

            if (offered[i].has_value()) {
                const auto identity = identities.find(laws[i]);
                const bool stale = identity != identities.end() && offered[i]->verification != identity->second.verification;
                _bundle.collector.collect_issue<AST::Issue::LawCertificateRejected>(here, tried.name, stale, answer.reasons[i]);
                tried.rejection = answer.reasons[i];
                settle(laws[i], stale ? LawVerdict::t_stale : LawVerdict::t_rejected);
            }
            else {
                _bundle.collector.collect_issue<AST::Issue::LawNotCertified>(here, tried.name);
                settle(laws[i], LawVerdict::t_not_proven);
            }
        }
    }

    std::unordered_map<const AST::FunctionDeclNode *, Checker::Identity> Checker::identities()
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
                statement.add_law(Compiler::KernelLaw { entry.name, law, &entry.terms.value(), {}, target_ids(entry) });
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

            out.emplace(laws[i], std::move(identity));
        }

        return out;
    }

    // a part of a specification, by the name a change to it is reported as
    std::string moved_part(const Compiler::LawLockEntry &approved, const Compiler::KernelStatement::SpecificationParts &now)
    {
        if (approved.statement != now.statement) {
            return "statement";
        }

        if (approved.definitions != now.definitions) {
            return "definitions";
        }

        if (approved.targets != now.targets) {
            return "targets";
        }

        if (approved.axioms != now.axioms) {
            return "axioms";
        }

        return "semantics version";
    }

    // the names two or more of one module's locked results share, each after its first reported. a lock
    // keeps one line per name, so neither could be approved
    std::set<std::string> refuse_shared_names(
        AST::Bundle &bundle,
        const std::vector<Compiler::LawResult> &results,
        const std::vector<size_t> &locked,
        const std::vector<std::optional<AST::CodeRef>> &sites,
        const std::string &lock)
    {
        std::map<std::string, size_t> first;
        std::set<std::string> shared;

        for (size_t i : locked) {
            const auto [known, fresh] = first.try_emplace(results[i].name, i);

            if (!fresh) {
                bundle.collector.collect_issue<AST::Issue::LawLockNameShared>(
                    *sites[i], results[i].name, lock, sites[known->second]->token_slice.start_ref());
                shared.insert(results[i].name);
            }
        }

        return shared;
    }

    // each checked module's lock, at the width this run reads `usize` at: written under --approve-spec,
    // compared otherwise
    void check_locks(
        AST::Bundle &bundle,
        std::vector<Compiler::LawResult> &results,
        const std::vector<const AST::Module *> &modules,
        const std::vector<std::optional<AST::CodeRef>> &sites,
        const std::unordered_map<size_t, Compiler::KernelStatement::SpecificationParts> &parts,
        bool approve)
    {
        std::vector<const AST::Module *> seen;

        for (const AST::Module *module : modules) {
            if (module == nullptr || !module->checks_laws || module->directory.empty()
                || std::find(seen.begin(), seen.end(), module) != seen.end()) {
                continue;
            }

            seen.push_back(module);
            const std::filesystem::path path = Compiler::law_lock_path(module->directory, AST::target_pointer_size());
            const std::string lock_name = path.filename().string();

            // what has a line: a law with a specification, and a waiver
            std::vector<size_t> locked;

            for (size_t i = 0; i < results.size(); i++) {
                if (modules[i] == module && sites[i].has_value()
                    && (parts.contains(i) || results[i].verdict == LawVerdict::t_waived)) {
                    locked.push_back(i);
                }
            }

            std::optional<Compiler::LawLock> lock;

            if (!approve) {
                std::string error;
                lock = Compiler::read_law_lock(path, error);

                if (!error.empty()) {
                    for (size_t i = 0; i < results.size(); i++) {
                        if (modules[i] == module && sites[i].has_value()) {
                            bundle.collector.collect_issue<AST::Issue::LawLockUnreadable>(*sites[i], lock_name, error);
                            break;
                        }
                    }

                    continue;
                }

                // a module that keeps no lock has nothing for two names to collide in
                if (!lock.has_value()) {
                    continue;
                }
            }

            const std::set<std::string> shared = refuse_shared_names(bundle, results, locked, sites, lock_name);

            if (approve) {
                if (!shared.empty()) {
                    continue;
                }

                Compiler::LawLock written;

                for (size_t i : locked) {
                    if (const auto found = parts.find(i); found != parts.end()) {
                        const auto &now = found->second;
                        written.laws[results[i].name] = Compiler::LawLockEntry {
                            now.identity, now.statement, now.definitions, now.targets, now.axioms };
                    }
                    else {
                        written.waivers[results[i].name] = Compiler::blake3_hex(results[i].detail);
                    }
                }

                Compiler::write_law_lock(path, written);
                continue;
            }

            for (size_t i : locked) {
                Compiler::LawResult &result = results[i];

                if (shared.contains(result.name)) {
                    continue;
                }

                std::optional<std::string> moved;
                bool approved = true;

                if (const auto found = parts.find(i); found != parts.end()) {
                    const auto entry = lock->laws.find(result.name);

                    if (entry == lock->laws.end()) {
                        approved = false;
                    }
                    else if (entry->second.identity != found->second.identity) {
                        moved = moved_part(entry->second, found->second);
                    }
                }
                else {
                    const auto waiver = lock->waivers.find(result.name);

                    if (waiver == lock->waivers.end()) {
                        approved = false;
                    }
                    else if (waiver->second != Compiler::blake3_hex(result.detail)) {
                        moved = "waiver";
                    }
                }

                if (!approved) {
                    bundle.collector.collect_issue<AST::Issue::LawSpecificationNotApproved>(*sites[i], result.name, lock_name);
                }
                else if (moved.has_value()) {
                    bundle.collector.collect_issue<AST::Issue::LawSpecificationChanged>(
                        *sites[i], result.name, *moved, lock_name);
                }
                else {
                    continue;
                }

                result.verdict = LawVerdict::t_unapproved;
            }
        }
    }
};

std::vector<Compiler::LawResult> Compiler::prove_laws(AST::Bundle &bundle, const LawRun &run)
{
    std::vector<LawResult> results;
    std::vector<const AST::FunctionDeclNode *> decls;
    std::vector<const AST::Module *> modules;
    std::vector<std::optional<AST::CodeRef>> sites;
    Checker checker(bundle);

    for (auto &module : bundle.modules) {
        for (AST::File &file : module->files()) {
            if (file.root == nullptr) {
                continue;
            }

            for (const AST::NodeReference &child : file.root->children) {
                if (!child.has_type<AST::FunctionDeclNode>() || !child.get<AST::FunctionDeclNode>().is_law()) {
                    continue;
                }

                const AST::FunctionDeclNode &law = child.get<AST::FunctionDeclNode>();

                // an interface's law is checked per conformer below, and an instance where it is applied
                if (law.is_generic() || law.template_ref != nullptr) {
                    continue;
                }

                // an unchecked module's axiom stays for a checked law to apply, and is not its result.
                // checked only when applied, so it moves no other law's terms
                if (!module->checks_laws) {
                    continue;
                }

                LawResult result;
                result.module = module->name;
                result.file = file.get_path().filename().string();
                result.name = AST::law_qualified_name(law);
                result.verdict = checker.check(law);

                results.push_back(std::move(result));
                decls.push_back(&law);
                modules.push_back(module.get());
                sites.push_back(AST::CodeRef { module.get(), AST::law_name_token(law).make_slice() });
            }
        }
    }

    const std::vector<AST::LawObligation> owed = AST::law_obligations(bundle);

    // every site first: a proof may apply an inherited law that is checked later
    for (const AST::LawObligation &obligation : owed) {
        if (const AST::FunctionDeclNode *instance = obligation.law->instance_for(obligation.arguments);
            instance != nullptr && !obligation.arguments.empty()) {
            checker.owe(*instance, {
                obligation.module, obligation.conformer->name_token.value(), AST::law_obligation_name(obligation),
                &obligation.conformer->complex_type() });
        }
    }

    for (const AST::LawObligation &obligation : owed) {
        const AST::File *file = obligation.conformer->complex_type().declared_in.file;

        LawResult result;
        result.module = obligation.module->name;
        result.file = file != nullptr ? file->get_path().filename().string() : "";
        result.name = AST::law_obligation_name(obligation);

        const AST::FunctionDeclNode *instance =
            obligation.arguments.empty() ? nullptr : obligation.law->instance_for(obligation.arguments);

        if (instance == nullptr) {
            result.verdict = LawVerdict::t_unchecked;
            result.detail = obligation.unchecked;
        }
        else {
            result.verdict = checker.check(*instance);

            if (result.verdict == LawVerdict::t_unprovable && instance->proof_decl == nullptr) {
                result.verdict = LawVerdict::t_unchecked;
                result.detail = checker.refusal_of(*instance);
            }
        }

        // what the fragment cannot read fails, unless the conformer waived it
        if (result.verdict == LawVerdict::t_unchecked) {
            const auto &waivers = obligation.conformer->law_waivers;
            const auto waiver = std::find_if(waivers.begin(), waivers.end(), [&](const auto &written) {
                return written.law == AST::law_display_name(*obligation.law);
            });

            if (waiver != waivers.end()) {
                result.verdict = LawVerdict::t_waived;
                result.detail = waiver->reason;
            }
            else {
                bundle.collector.collect_issue<AST::Issue::LawObligationUnchecked>(
                    AST::CodeRef { obligation.module, obligation.conformer->name_token->make_slice() },
                    obligation.conformer->namespaced_type_name(), AST::law_display_name(*obligation.law), result.detail);
            }
        }

        results.push_back(std::move(result));
        decls.push_back(instance);
        modules.push_back(obligation.module);
        sites.push_back(AST::CodeRef { obligation.module, obligation.conformer->name_token->make_slice() });
    }

    const auto identities = checker.identities();
    std::unordered_map<const AST::FunctionDeclNode *, LawVerdict> verdicts;
    checker.certify(verdicts, run, identities);

    std::unordered_map<size_t, KernelStatement::SpecificationParts> parts;

    for (size_t i = 0; i < results.size(); i++) {
        if (const auto changed = verdicts.find(decls[i]); decls[i] != nullptr && changed != verdicts.end()) {
            results[i].verdict = changed->second;
        }

        checker.describe(decls[i], results[i]);

        const auto identity = decls[i] != nullptr ? identities.find(decls[i]) : identities.end();

        if (identity != identities.end()) {
            results[i].specification = identity->second.parts.identity;
            results[i].verification = identity->second.verification;
            results[i].axioms = identity->second.axioms;
            results[i].targets = identity->second.targets;
            parts.emplace(i, identity->second.parts);
        }
    }

    check_locks(bundle, results, modules, sites, parts, run.approve_specifications);

    return results;
}
