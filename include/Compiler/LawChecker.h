#ifndef LAWCHECKER_H
#define LAWCHECKER_H

#pragma once

#include "AST/ASTBundle.h"
#include "AST/ASTCodeRef.h"
#include "AST/ASTInvariantEscape.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawTerm.h"
#include "AST/ASTModule.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTTypeInvariant.h"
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

#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <tuple>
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
        _translator(_store, AST::axiom_vouched_functions(bundle), bundle.collector),
        _prover(_store)
    {
        _translator.speaks_of(AST::stated_functions(bundle));
    };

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

        // a producer's obligation to keep its type's invariant: how a failure is put into words
        const AST::InvariantObligation *invariant = nullptr;
    };

    void owe(const AST::FunctionDeclNode &law, Site site) {
        _sites.emplace(&law, std::move(site));
    }

    // what a generic law's instance at its carriers holds under: the laws of their constraints, instances
    // at the same carriers. asked before `check`
    void assume(const AST::FunctionDeclNode &law, std::vector<const AST::FunctionDeclNode *> assumed) {
        _assumptions[&law] = std::move(assumed);
    }

    LawVerdict check(const AST::FunctionDeclNode &law);

    // a type of the program a law about every type its carriers stand for does not speak for, and why:
    // one conforming to a carrier's constraint whose values copies share, or whose answers the fragment
    // cannot read as functions. none when every one in range is a value with readable answers
    struct OutsideRange
    {
        std::string type;
        std::string reason;
    };

    // an answer of a type in range that the law read the carrier's answer for, and that owes a value
    struct OwedTotal
    {
        std::string type;
        AST::FunctionDeclNode *answer = nullptr;
    };

    // with `law` read, also each type whose zero it cannot read where it reads a carrier's zero, and in
    // `owed` each answer it reached that no domain law of its constraint bounds
    std::optional<OutsideRange> outside_generic_range(
        const std::vector<AST::ValueType> &arguments,
        const AST::FunctionDeclNode *law = nullptr,
        std::vector<OwedTotal> *owed = nullptr
    );

    // the same of every instance the program makes of what the law's statement calls: a type standing in a
    // carrier's place that is no value a law reads, or one whose instance chose other declarations
    std::optional<OutsideRange> outside_instances(const AST::FunctionDeclNode &law, bool reads_zero);

    // why a conformer's answer may not be the one a call in generic code chooses at it: another member of
    // its name and arity, or another operator over the same types. none when it is the only one
    std::optional<std::string> rival_of_answer(const AST::ComplexType &type, const AST::FunctionDeclNode &answer) const;

    // the laws of its carriers' constraints a law took as assumptions, instances at its carriers
    std::vector<const AST::FunctionDeclNode *> assumed_laws(const AST::FunctionDeclNode &law) const {
        const auto known = _entries.find(&law);
        return known != _entries.end() ? known->second.assumed_decls : std::vector<const AST::FunctionDeclNode *> {};
    }

    // does a law read so far reach a function this one calls
    bool reaches_a_callee_of(const AST::FunctionDeclNode &law) const;

    // does a law read so far reach the function this one is about
    bool reaches_its_target(const AST::FunctionDeclNode &law) const;

    bool has_checked(const AST::FunctionDeclNode &law) const { return _entries.contains(&law); }

    // what `check` answered, before the kernel was asked
    LawVerdict verdict_of(const AST::FunctionDeclNode &law) const {
        const auto known = _entries.find(&law);
        return known != _entries.end() ? known->second.verdict : LawVerdict::t_not_proven;
    }

    AST::BorrowQuestions &borrows() { return _translator.borrows(); }

    // has a law read so far reached this function
    bool has_read(const AST::FunctionDeclNode *decl) const { return _translator.function_id(decl).has_value(); }

    // the types whose invariants a law took its parameters to keep
    std::vector<const AST::ComplexType *> assumed_by(const AST::FunctionDeclNode &law) const {
        const auto known = _entries.find(&law);
        return known != _entries.end() && known->second.terms.has_value()
            ? known->second.terms->assumed
            : std::vector<const AST::ComplexType *> {};
    }

    // every type a law checked so far took an invariant of
    std::set<const AST::ComplexType *> assumed_types() const {
        std::set<const AST::ComplexType *> types;

        for (const auto &[law, entry] : _entries) {
            if (entry.terms.has_value()) {
                types.insert(entry.terms->assumed.begin(), entry.terms->assumed.end());
            }
        }

        return types;
    }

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
        std::vector<std::string> assumes;
    };

    typedef std::unordered_map<const AST::FunctionDeclNode *, Identity> Identities;

    // the verdict of each law the kernel was asked about
    typedef std::unordered_map<const AST::FunctionDeclNode *, LawVerdict> Verdicts;

    // every law read, by what it means and by what checking it read
    Identities identities();

    // the kernel's word on every law `check` left to it, and what is reported where its search stopped
    void certify(Verdicts &verdicts, const Compiler::LawRun &run, const Identities &identities);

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

    private:
    // one run of the checker over what `certify` was asked for
    class Certifying;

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

        // a generic law at a type of the program: no line of its own, the kernel's instance line of its
        // generic law decides it, and a proof applying it names that line
        bool transferred = false;

        // what keeps each premise and then the claim defined, a line of the kernel's statement each
        std::vector<std::vector<AST::DefinednessCondition>> conditions;

        // what each step of its hint reports where the kernel's search stopped at it
        std::unordered_map<const Compiler::KernelHint *, std::function<void(const Compiler::KernelStop &)>> steps;

        // premises the search found never all hold, for the kernel to show
        bool suspect_vacuous = false;

        // the values the search says break it, for the kernel to confirm
        std::optional<Proof::Assignment> counterexample;
        std::string counterexample_text;

        LawVacuity vacuity = LawVacuity::t_none;

        // the first step the kernel refused of a certificate from proofs/
        std::string rejection;

        // the producer's obligation it is, put into words on a failure
        const AST::InvariantObligation *invariant = nullptr;

        // what a generic law's instance holds under: each constraint law read, one that compares a carrier
        // by identity left out
        std::vector<AST::LawTerms> assumed;
        std::vector<const AST::FunctionDeclNode *> assumed_decls;

        // where it is reported. set once `check` finishes it
        AST::CodeRef site() const { return AST::CodeRef { module, name_token->make_slice() }; }
    };

    // every function a law's premises and claim reach, through each body
    std::set<Proof::function_id_t> functions_reached(const AST::LawTerms &terms) const;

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

    // a law of a module this run does not check is only lent, and an issue about it is no one's to read
    template <typename T, typename... Args>
    void report(const AST::CodeRef &where, Args... args) {
        if (where.module != nullptr && !where.module->checks_laws) {
            return;
        }

        _bundle.collector.collect_issue<T>(where, args...);
    }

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

    // two calls of a loop that, in some law's claim read under its premises, take the same arguments in
    // another order: the loop, the order as the position in the first call of each argument of the second,
    // and what the claim says of the two over the loop's own parameters, the calls the only way it reads
    // them, or none for the two answering alike
    struct RelatedLoopCalls
    {
        Proof::function_id_t function;
        std::vector<size_t> order;
        std::optional<Proof::term_id_t> relation;

        bool operator<(const RelatedLoopCalls &other) const
        {
            return std::tie(function, order, relation) < std::tie(other.function, other.order, other.relation);
        }
    };

    std::set<RelatedLoopCalls> related_loop_calls(const std::vector<const AST::FunctionDeclNode *> &laws);

    // the order the kernel is handed laws in, and what each may read as a contract at a call
    struct ContractPlan
    {
        // a law after every law its proof applies, else after the laws about what its target calls
        std::vector<const AST::FunctionDeclNode *> order;

        // the components whose contracts each law does not read: its target's, or its statement's callees'
        std::unordered_map<const AST::FunctionDeclNode *, std::vector<size_t>> blind;

        // the component of each law that is its target's contract once proven
        std::unordered_map<const AST::FunctionDeclNode *, size_t> contract;

        // each function's component, and what it calls or its laws' statements call
        std::map<Proof::function_id_t, size_t> component;
        std::map<Proof::function_id_t, std::set<Proof::function_id_t>> callees;

        // every function a law's statement reaches
        std::unordered_map<const AST::FunctionDeclNode *, std::set<Proof::function_id_t>> reaches;
    };

    // where a loop's lemma is proven: the law it goes just before, and the components it is blind to.
    // after every contract of a function it reaches, so a round reads what its callees' laws say, and
    // before every law that reaches it. none ahead of every law
    std::pair<std::optional<size_t>, std::vector<size_t>> lemma_slot(
        const ContractPlan &plan,
        Proof::function_id_t loop
    ) const;

    // laws whose targets call each other, or whose claims call back, never read each other's claims
    // `transfers`: each generic law at its carriers, by the functions at types of the program it is read
    // at, which every law reaching one of them comes after
    ContractPlan contract_plan(
        const std::vector<const AST::FunctionDeclNode *> &laws,
        const std::map<const AST::FunctionDeclNode *, std::set<Proof::function_id_t>> &transfers = {}
    );

    // a generic law at its carriers read at one type of the program
    struct Transfer
    {
        const AST::FunctionDeclNode *generic = nullptr;
        const AST::FunctionDeclNode *stated = nullptr;
        AST::LawTerms terms;
        std::vector<std::pair<Proof::datatype_id_t, Proof::Sort>> carriers;
        Proof::function_id_t at_carriers = 0;
        Proof::function_id_t at_type = 0;
        std::vector<Compiler::KernelHandedSort> handed;
        std::string name;

        // an invariant's obligation at the carriers read at a type: the stated one keeps its own line,
        // the contract, and is shown there by this instance once taken
        bool obligation = false;
    };

    // each instance at a type of the program of each generic law in `laws`, where some law reaches its target there
    std::deque<Transfer> transfers_of(const std::vector<const AST::FunctionDeclNode *> &laws);

    // a definedness condition as the kernel reads one: a `defined$` predicate is its function having a value
    Proof::term_id_t kernel_condition(Proof::term_id_t condition);

    // what the kernel's stops on the lines of a law it did not prove say
    // `refused` the first step the checker refused of a certificate the search built for its own line
    void report_stops(
        const AST::FunctionDeclNode *law,
        const std::vector<std::optional<Compiler::KernelStop>> &lines,
        const std::string &refused,
        const Compiler::KernelStatement::Rendered &rendered
    );

    // what a stopped branch knew and still had to show, worded from the kernel's terms
    void report_stop_context(const Entry &entry, const Compiler::KernelStop &stop, const Compiler::KernelStatement::Rendered &rendered);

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

    // a step without the temporaries the ownership pass made it over, each bound in `env`. null where one cannot be read
    AST::Node *step_under_temporaries(
        AST::Node *step,
        AST::LawTranslator::Bindings &env,
        Run &run,
        std::vector<AST::DefinednessCondition> &conditions
    );

    // `conditions` is what keeps the temporaries the step was made over defined
    bool apply(
        AST::FunctionCallExprNode &call,
        Proof::Context &context,
        AST::LawTranslator::Bindings &env,
        Run &run,
        std::vector<AST::DefinednessCondition> conditions,
        std::vector<Proof::term_id_t> &arguments,
        const Compiler::KernelHint *node
    );

    AST::Bundle &_bundle;
    const AST::Module *_module = nullptr;
    Proof::TermStore _store;
    AST::LawTranslator _translator;
    Proof::Prover _prover;

    // the stages of each loop the kernel was asked for and did not prove, by the invariant's position,
    // and each law already told of one
    std::map<Proof::function_id_t, std::vector<size_t>> _unshown_stages;
    std::set<std::pair<std::string, Proof::function_id_t>> _stage_told;

    // the first invariant no round was shown to keep, of the loop `function`, for the law `name`
    bool report_unshown_stage(const std::string &name, const TokenReference &name_token, Proof::function_id_t function);
    std::unordered_map<const AST::FunctionDeclNode *, Entry> _entries;
    std::unordered_map<const AST::FunctionDeclNode *, Site> _sites;
    std::unordered_map<const AST::FunctionDeclNode *, std::vector<const AST::FunctionDeclNode *>> _assumptions;

    // in the order each finished, which puts a law after every law its proof applies
    std::vector<const AST::FunctionDeclNode *> _finished;

    void settle(Verdicts &verdicts, const AST::FunctionDeclNode *law, LawVerdict verdict) {
        _entries.at(law).verdict = verdict;
        verdicts[law] = verdict;
    }
};
};

#endif
