#ifndef LAWCHECKER_H
#define LAWCHECKER_H

#pragma once

#include "AST/ASTBundle.h"
#include "AST/ASTCodeRef.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawTerm.h"
#include "AST/ASTModule.h"
#include "AST/ASTSourceToken.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/TypeDeclNode.h"
#include "Compiler/KernelStatement.h"
#include "Compiler/LawProver.h"
#include "Proof/ProofContext.h"
#include "Proof/ProofProver.h"
#include "Proof/ProofTerm.h"
#include "Compiler/LawCertification.h"
#include "Token.h"

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace Compiler
{
class LawChecker
{
public:
    explicit LawChecker(AST::Bundle &bundle) :
        _bundle(bundle),
        _translator(_store, AST::axiom_vouched_functions(bundle), bundle.collector.core_types, bundle.collector.type_registry),
        _prover(_store)
    {};

    // where an inherited law is reported: at the conformer, under the conformer's name
    struct Site
    {
        const AST::Module *module = nullptr;
        TokenReference token;
        std::string name;

        // the type whose functions answer the interface's requirements
        const AST::ComplexType *conformer = nullptr;

        // the conformer's `unsafe law` for it: what is not proven is accepted, a counterexample is not
        const AST::TypeDeclNode::LawWaiver *waiver = nullptr;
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

    struct Identity
    {
        Compiler::KernelStatement::SpecificationParts parts;
        std::string verification;
        std::vector<std::string> axioms;
        std::vector<std::string> targets;
    };

    // every law read, by what it means and by what checking it read
    std::unordered_map<const AST::FunctionDeclNode *, Identity> identities();

    // the kernel's word on every law `check` left to it, and what is reported where its search stopped
    void certify(
        std::unordered_map<const AST::FunctionDeclNode *, LawVerdict> &verdicts,
        const Compiler::LawRun &run,
        const std::unordered_map<const AST::FunctionDeclNode *, Identity> &identities
    );

    // what a run reports about a law beyond its verdict
    void describe(const AST::FunctionDeclNode *law, Compiler::LawResult &result) const {
        const auto known = _entries.find(law);

        if (known == _entries.end() || !known->second.terms.has_value()) {
            return;
        }

        const AST::LawTerms &terms = known->second.terms.value();

        for (Proof::term_id_t premise : terms.premises) {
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

    // the conformer's `unsafe law` for an inherited law, or null
    const AST::TypeDeclNode::LawWaiver *waiver_of(const AST::FunctionDeclNode *law) const {
        const auto site = _sites.find(law);
        return site != _sites.end() ? site->second.waiver : nullptr;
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

        // a proof in shape, whose truth is the kernel's to decide
        bool for_kernel = false;

        // what keeps each premise and then the claim defined, a line of the kernel's statement each
        std::vector<std::vector<AST::DefinednessCondition>> conditions;

        // what each step of its hint reports where the kernel's search stopped at it
        std::unordered_map<const Compiler::KernelHint *, std::function<void(const Compiler::KernelStop &)>> steps;

        // premises the search found never all hold, for the kernel to show
        bool suspect_vacuous = false;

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
        Entry *entry;

        // what `law::decreases` named, unsigned: each later application of the law to itself owes a smaller one
        std::optional<Proof::term_id_t> measure;

        // what keeps the proof's locals defined, reported for a step whose own value has nothing to keep
        std::vector<AST::DefinednessCondition> locals;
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
    void report_operation(const std::string &name, const TokenReference &name_token, const AST::DefinednessCondition &condition, bool in_loop);
    void report_at_start(const std::string &name, const TokenReference &name_token, const AST::DefinednessCondition &condition, bool in_a_round);

    // which of a loop's obligations a round may not keep, by values the refuter finds that break one: a
    // diagnosis and never a verdict. false when it found none
    bool report_round(const std::string &name, const TokenReference &name_token, const AST::LoopRound &round, const std::string &function);

    // the scalar values a round starts from, by the names the loop's locals have in the source
    std::string round_example(const AST::LoopRound &round, const Proof::Assignment &values) const;

    // a span in the law's own file, else the law's name, which a label on its line does not draw
    TokenSpan drawn_span(const std::optional<TokenSpan> &span, const TokenReference &name_token) const;

    std::optional<Proof::term_id_t> term(
        AST::ExprNode *expr,
        AST::LawTranslator::Bindings &env,
        Run &run,
        std::vector<AST::DefinednessCondition> &conditions
    );

    // what a step reports where its value was not shown defined: its own conditions, else its locals'
    std::function<void()> undefined_at(const Run &run, std::vector<AST::DefinednessCondition> conditions);

    // a step's report for a stop its own words do not cover
    void unshown_step(const std::string &name, const AST::CodeRef &where, const std::string &goal);

    // each loop two calls of which, in some law's claim, take the same arguments in another order: and
    // the order, as the position in the first call of each argument of the second
    std::set<std::pair<Proof::function_id_t, std::vector<size_t>>> related_loop_calls(
        const std::vector<const AST::FunctionDeclNode *> &laws
    );

    // a definedness condition as the kernel reads one: a `defined$` predicate is its function having a value
    Proof::term_id_t kernel_condition(Proof::term_id_t condition);

    // what the kernel's stops on the lines of a law it did not prove say
    void report_stops(const AST::FunctionDeclNode *law, const std::vector<std::optional<Compiler::KernelStop>> &lines);

    bool walk(
        const AST::NodeReferenceList &list,
        size_t index,
        const Continuation *rest,
        Proof::Context context,
        AST::LawTranslator::Bindings env,
        Run &run,
        const TokenReference &branch,
        Compiler::KernelHint *out
    );

    void close(const Proof::Context &context, Run &run, const TokenReference &branch, const Compiler::KernelHint *node);

    bool apply(
        AST::FunctionCallExprNode &call,
        Proof::Context &context,
        AST::LawTranslator::Bindings &env,
        Run &run,
        std::vector<Proof::term_id_t> &arguments,
        const Compiler::KernelHint *node
    );

    AST::Bundle &_bundle;
    const AST::Module *_module = nullptr;
    Proof::TermStore _store;
    AST::LawTranslator _translator;
    Proof::Prover _prover;
    std::unordered_map<const AST::FunctionDeclNode *, Entry> _entries;
    std::unordered_map<const AST::FunctionDeclNode *, Site> _sites;

    // in the order each finished, which puts a law after every law its proof applies
    std::vector<const AST::FunctionDeclNode *> _finished;

    void settle(
        std::unordered_map<const AST::FunctionDeclNode *, LawVerdict> &verdicts,
        const AST::FunctionDeclNode *law,
        LawVerdict verdict
    ) {
        _entries.at(law).verdict = verdict;
        verdicts[law] = verdict;
    }
};
};

#endif
