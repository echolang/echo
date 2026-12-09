#include "Compiler/LawProver.h"
#include "Compiler/LawChecker.h"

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
#include "Compiler/ArtifactFile.h"
#include "Compiler/ArtifactSeal.h"
#include "Compiler/KernelStatement.h"
#include "Compiler/LawCertification.h"
#include "Compiler/LawLock.h"
#include "Proof/ProofContext.h"
#include "Proof/ProofProver.h"
#include "Proof/ProofTerm.h"

#include <fmt/core.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace
{
    typedef AST::LawTranslator LawTranslator;
    typedef Compiler::LawVerdict LawVerdict;
    typedef Proof::term_id_t term_id_t;

    // what a cached certificate's seal is keyed under
    constexpr const char *k_certificate_seal = "law-certificate";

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
};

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
        _bundle,
        law.template_ref != nullptr ? *law.template_ref : law,
        inherited ? site->second.conformer : nullptr
    );

    for (const TokenReference &unknown : targets.unknown) {
        _bundle.collector.collect_issue<AST::Issue::UnknownLawTarget>(at(unknown), name, unknown.value());
    }

    if (!targets.unknown.empty()) {
        return finish(LawVerdict::t_not_proven);
    }

    entry.targets.assign(targets.decls.begin(), targets.decls.end());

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
        // values that break it, for the kernel to confirm. whether it holds is the kernel's alone
        const Proof::Outcome outcome = _prover.refute(terms.premises, terms.claim);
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
                AST::law_display_name(law))
            : "a proof body can split the cases this is stuck on, or apply another law";

        const std::vector<AST::DefinednessCondition> &claim = entry.conditions.back();

        // the claim, as the premises read it. one they read as true is short of a value
        const term_id_t read = context.normalize(terms.claim);
        const std::string goal = read == _store.true_term()
            ? fmt::format("that {} has a value", _store.render(terms.claim))
            : _store.render(read);

        entry.steps[&entry.hint] = [this, module, where = at(name_token), name, name_token, advice, claim, goal](
            const Compiler::KernelStop &stop
        ) {
            _module = module;

            if (stop.what == "defined" && stop.index < claim.size()) {
                report_undefined(name, name_token, claim[stop.index]);
                return;
            }

            _bundle.collector.collect_issue<AST::Issue::LawNotProven>(where, name, goal, advice);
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

        _bundle.collector.collect_issue<AST::Issue::ProofParametersDiffer>(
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

// what `--emit-obligations` writes beside the statement, for whoever writes a certificate by hand
constexpr const char *k_certificate_grammar = R"(a certificate is one line: `(verification HEX)` naming what it was written for,
then the proof. the statement it proves is statement.core, never the certificate.

  PROOF  (close DERIV)                        the goal follows from DERIV
     (cut ATOM DERIV PROOF)               ATOM follows, and is a hypothesis of PROOF
     (split VAR (GEN...) ((FRESH...)...) (PROOF...))
                                          one PROOF per constructor of VAR, by induction
     (boolCases TERM DERIV PROOF PROOF)   TERM is true, then false; DERIV shows it defined
     (induct TERM N (GEN...) DERIV PROOF)  induction on TERM's value, held in N
     (shared (SEXP...) PROOF)              PROOF with each (@ I) read as the Ith SEXP, which may
                                          name an earlier one the same way
  ATOM   (defined TERM) | (same TERM TERM)
  DERIV  (hyp N) | (lemma K (TERM...) (DERIV...) (DERIV...)) | (refl TERM) | (symm DERIV)
     | (trans DERIV DERIV) | (definedOfSame DERIV DERIV) | (rewrite N ATOM DERIV DERIV)
     | (compute TERM TERM FUEL) | (computeDefined TERM FUEL) | (leaf TERM)
     | (ctorDefined D C (TERM...) (DERIV...)) | (strict DERIV N)
     | (unfold FN TY (TERM...) (DERIV...)) | (matchCtor TY D C (TERM...) (TERM...) (DERIV...))
     | (iteTrue TERM TERM TERM DERIV) | (iteFalse TERM TERM TERM DERIV) | (eqTrue DERIV)
     | (eqRefl TY TY DERIV) | (opDefined TERM (DERIV...) (DERIV...))
     | (iteDefined TERM TERM TERM DERIV DERIV DERIV) | (remBelow TERM DERIV DERIV)
     | (fieldDefined DERIV N) | (matchDefined TY TERM (TERM...) DERIV (DERIV...))
     | (andElim DERIV true|false) | (bvDecide (N...) TERM DERIV "LRAT")
     | (bvAtoms (DERIV...) (N...) (TERM...) (DERIV...) (TERM...) TERM DERIV "LRAT")
     | (ring W TERM TERM DERIV DERIV)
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
void Compiler::LawChecker::certify(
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

        if (entry.for_kernel || refuting(law)) {
            std::vector<std::vector<term_id_t>> conditions;

            for (const std::vector<AST::DefinednessCondition> &line : entry.conditions) {
                conditions.emplace_back();

                for (const AST::DefinednessCondition &condition : line) {
                    conditions.back().push_back(kernel_condition(condition.holds));
                }
            }

            statement.add_law(Compiler::KernelLaw {
                entry.name, law, &entry.terms.value(), entry.hint, target_ids(entry), std::move(conditions)
            });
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
                    entry.site(),
                    entry.name,
                    target->func_name()
                );
                _entries.at(laws[i]).for_kernel = false;
                _entries.at(laws[i]).verdict = LawVerdict::t_not_proven;
                verdicts[laws[i]] = LawVerdict::t_not_proven;
            }
        }
    }

    for (AST::LawTranslator::Domain &domain : _translator.model_domains()) {
        statement.add_domain(domain.function, std::move(domain.premises));
    }

    for (const AST::LawTranslator::SequenceShape &shape : _translator.sequence_shapes()) {
        Compiler::KernelStatement::Sequence sequence;
        sequence.datatype = shape.datatype;
        sequence.element = shape.element;
        sequence.length = shape.length;
        sequence.roles = {
            { "count", shape.count }, { "fits", shape.fits }, { "get", shape.at }, { "set", shape.set }, { "mismatch", shape.mismatch }
        };

        const std::pair<const char *, std::optional<Proof::function_id_t>> text[] = {
            { "take", shape.take },
            { "drop", shape.drop },
            { "cat", shape.cat },
            { "less", shape.less },
        };

        for (const auto &[role, function] : text) {
            if (function.has_value()) {
                sequence.roles.emplace_back(role, *function);
            }
        }

        statement.add_sequence(std::move(sequence));
    }

    for (const AST::LawTranslator::LoopLemma &lemma : _translator.loop_lemmas()) {
        std::vector<Proof::term_id_t> premises = lemma.premises;
        premises.insert(premises.end(), lemma.entry.begin(), lemma.entry.end());
        statement.add_loop_lemma(lemma.function, std::move(premises), lemma.claim, lemma.measures);
    }

    for (const auto &[function, order] : related_loop_calls(laws)) {
        const AST::LawTranslator::LoopLemma &loop = *std::find_if(
            _translator.loop_lemmas().begin(), _translator.loop_lemmas().end(), [&](const auto &lemma) {
                return lemma.function == function;
            });

        const std::vector<term_id_t> params = _store.function(function).params;
        std::vector<term_id_t> permuted;
        Proof::Substitution permute;

        for (size_t p = 0; p < params.size(); p++) {
            permuted.push_back(params[order[p]]);
            permute.emplace(params[p], params[order[p]]);
        }

        // what the loop holds of where it starts, at both orders of its arguments
        std::vector<term_id_t> premises = loop.premises;
        premises.insert(premises.end(), loop.entry.begin(), loop.entry.end());
        const size_t given = premises.size();

        for (size_t k = 0; k < given; k++) {
            premises.push_back(_store.substitute(premises[k], permute));
        }

        statement.add_loop_lemma(
            function,
            std::move(premises),
            _store.eq(_store.app(function, params), _store.app(function, permuted)),
            loop.measures
        );
    }

    // a certificate written beside the module is offered in place of the one the builder would find
    const Compiler::KernelStatement::Rendered rendered = statement.render();
    const std::string statement_text = rendered.text();
    std::vector<std::optional<Offered>> offered(laws.size());

    for (size_t i = 0; i < laws.size(); i++) {
        const Entry &entry = _entries.at(laws[i]);

        if (entry.module == nullptr || entry.module->proofs_directory.empty()) {
            continue;
        }

        offered[i] = read_offered(entry.module->proofs_directory / certificate_file(entry.name));

        if (offered[i].has_value()) {
            statement.add_certificate(statement.position_of(i), offered[i]->proof);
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
                statement.add_refute(statement.position_of(i), *values);
            }
        }
        else if (run.witnesses && !entry.terms->premises.empty() && !entry.suspect_vacuous) {
            const std::optional<Proof::Assignment> found = _prover.witness(entry.terms->premises);
            const std::optional<std::string> values = found.has_value() ? values_of(entry, *found) : std::nullopt;

            if (values.has_value()) {
                statement.add_witness(statement.position_of(i), *values);
            }
        }
    }

    // premises the search found never all hold are a warning once the kernel shows they cannot
    for (size_t i = 0; i < laws.size(); i++) {
        if (_entries.at(laws[i]).suspect_vacuous && !refuting(laws[i])) {
            statement.add_vacuous(statement.position_of(i));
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
                statement.add_cached(cached.size() - 1, *proof);
            }
        }
    }

    // a domain, model or loop lemma a past run proved is offered the same way, by its line's position here
    std::vector<std::filesystem::path> lemma_files;

    // and one this checker searched for in vain is not searched for again
    std::vector<std::filesystem::path> unproven_files;
    const std::string &checker = Compiler::law_kernel_identity();

    if (caching) {
        for (const std::string &key : Compiler::KernelStatement::lemma_keys(rendered)) {
            lemma_files.push_back(run.certificate_cache / (key + ".lemma"));
            const std::filesystem::path &file = lemma_files.back();

            if (Compiler::artifact_is_sealed(file, k_certificate_seal)) {
                if (const std::optional<std::string> proof = Compiler::read_whole_file(file)) {
                    statement.add_cached_lemma(lemma_files.size() - 1, *proof);
                }
            }
        }

        if (!checker.empty()) {
            for (const std::string &key : Compiler::KernelStatement::unproven_lemma_keys(rendered, checker)) {
                unproven_files.push_back(run.certificate_cache / (key + ".unproven"));

                if (Compiler::artifact_is_sealed(unproven_files.back(), k_certificate_seal)) {
                    statement.add_unproven_lemma(unproven_files.size() - 1);
                }
            }
        }
    }

    const bool emitting = !run.emit_obligations.empty();
    const std::vector<size_t> owners = statement.kernel_owners();
    const std::string text = statement_text + rendered.explains + statement.extras_text();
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

        for (size_t lemma = 0; lemma < lemma_files.size(); lemma++) {
            const std::filesystem::path &file = lemma_files[lemma];
            current.insert(file);
            const auto taken = raw.lemmas.find(lemma);

            if (taken != raw.lemmas.end() && !taken->second.empty()
                && Compiler::read_whole_file(file) != taken->second
                && Compiler::write_artifact_file(file, taken->second)) {
                Compiler::seal_artifact(file, k_certificate_seal);
            }
        }

        for (size_t lemma = 0; lemma < unproven_files.size(); lemma++) {
            const std::filesystem::path &file = unproven_files[lemma];
            current.insert(file);

            if (raw.unproven_lemmas.contains(lemma) && !Compiler::artifact_is_sealed(file, k_certificate_seal)
                && Compiler::write_artifact_file(file, "")) {
                Compiler::seal_artifact(file, k_certificate_seal);
            }
        }

        // what no law of this run reads is gone, so the cache holds one run's certificates at most
        for (const auto &file : std::filesystem::directory_iterator(run.certificate_cache, error)) {
            const std::filesystem::path extension = file.path().extension();

            if ((extension == ".cert" || extension == ".lemma" || extension == ".unproven")
                && !current.contains(file.path())) {
                std::filesystem::remove(file.path(), error);
                std::filesystem::remove(Compiler::seal_path_of(file.path()), error);
            }
        }
    }

    // a law is proven when its own line and every premise's definedness are
    Compiler::KernelAnswer answer;
    answer.failure = raw.failure;

    // where the search stopped on each line a law owns, its premises' first and its own last
    std::vector<std::vector<std::optional<Compiler::KernelStop>>> stops(laws.size());

    if (raw.failure.empty()) {
        answer.proven.assign(laws.size(), true);
        answer.certificates.assign(laws.size(), "");
        answer.refuted.assign(laws.size(), false);
        answer.witnessed.assign(laws.size(), false);
        answer.vacuous.assign(laws.size(), false);
        answer.reasons.assign(laws.size(), "");

        for (size_t k = 0; k < owners.size(); k++) {
            answer.proven[owners[k]] = answer.proven[owners[k]] && raw.proven[k];
            stops[owners[k]].push_back(raw.stops[k]);
        }

        for (size_t i = 0; i < laws.size(); i++) {
            answer.certificates[i] = raw.certificates[statement.position_of(i)];
            answer.refuted[i] = raw.refuted[statement.position_of(i)];
            answer.witnessed[i] = raw.witnessed[statement.position_of(i)];
            answer.vacuous[i] = raw.vacuous[statement.position_of(i)];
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

    // the search's counterexample stands only once the kernel has evaluated it
    const auto unconfirmed = [&](const AST::FunctionDeclNode *law) {
        const Entry &entry = _entries.at(law);
        _bundle.collector.collect_issue<AST::Issue::LawRefutationUnconfirmed>(entry.site(), entry.name, entry.counterexample_text);
    };

    if (!answer.failure.empty()) {
        const Entry &first = _entries.at(laws.front());
        _bundle.collector.collect_issue<AST::Issue::LawCheckerUnavailable>(
            first.site(),
            answer.failure
        );

        for (const AST::FunctionDeclNode *law : laws) {
            if (refuting(law)) {
                unconfirmed(law);
            }

            settle(verdicts, law, LawVerdict::t_no_kernel);
        }

        return;
    }

    // in the order laws finished, as `check` would have reported them
    for (size_t i = 0; i < laws.size(); i++) {
        Entry &tried = _entries.at(laws[i]);

        // a counterexample the kernel confirmed is reported whatever a waiver says
        if (refuting(laws[i])) {
            if (answer.refuted[i]) {
                _bundle.collector.collect_issue<AST::Issue::LawRefuted>(tried.site(), tried.name, tried.counterexample_text);
            }
            else if (waiver_of(laws[i]) != nullptr) {
                settle(verdicts, laws[i], LawVerdict::t_waived);
            }
            else {
                unconfirmed(laws[i]);
                settle(verdicts, laws[i], LawVerdict::t_not_proven);
            }

            continue;
        }

        // one whose target it never reaches was reported already
        if (!tried.for_kernel) {
            continue;
        }

        if (answer.vacuous[i]) {
            _bundle.collector.collect_issue<AST::Issue::LawPremisesUnsatisfiable>(tried.site(), tried.name);
            tried.vacuity = "vacuous";
        }
        else if (run.witnesses && !tried.terms->premises.empty()) {
            tried.vacuity = answer.witnessed[i] ? "satisfiable" : "unknown";
        }

        if (answer.proven[i]) {
            settle(verdicts, laws[i], LawVerdict::t_proven);
            continue;
        }

        if (offered[i].has_value()) {
            const auto identity = identities.find(laws[i]);
            const bool stale = identity != identities.end() && offered[i]->verification != identity->second.verification;
            _bundle.collector.collect_issue<AST::Issue::LawCertificateRejected>(tried.site(), tried.name, stale, answer.reasons[i]);
            tried.rejection = answer.reasons[i];
            settle(verdicts, laws[i], stale ? LawVerdict::t_stale : LawVerdict::t_rejected);
            continue;
        }

        // a waiver accepts what is not proven, never a counterexample the kernel confirmed
        settle(verdicts, laws[i], waiver_of(laws[i]) != nullptr ? LawVerdict::t_waived : LawVerdict::t_not_proven);

        if (waiver_of(laws[i]) == nullptr) {
            report_stops(laws[i], stops[i]);
        }
    }
}

std::set<std::pair<Proof::function_id_t, std::vector<size_t>>> Compiler::LawChecker::related_loop_calls(
    const std::vector<const AST::FunctionDeclNode *> &laws
)
{
    std::set<Proof::function_id_t> loops;

    for (const AST::LawTranslator::LoopLemma &lemma : _translator.loop_lemmas()) {
        loops.insert(lemma.function);
    }

    std::set<std::pair<Proof::function_id_t, std::vector<size_t>>> related;

    if (loops.empty()) {
        return related;
    }

    for (const AST::FunctionDeclNode *law : laws) {
        const Entry &entry = _entries.at(law);

        if (!entry.for_kernel) {
            continue;
        }

        // the calls the claim makes once what it calls that is not a loop is unfolded
        std::vector<term_id_t> calls;
        std::set<term_id_t> seen;
        std::vector<term_id_t> pending { Proof::Context(_store).normalize(entry.terms->claim) };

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

                if (order.size() == first.args.size() && moves) {
                    related.emplace(static_cast<Proof::function_id_t>(first.value), std::move(order));
                }
            }
        }
    }

    return related;
}

Proof::term_id_t Compiler::LawChecker::kernel_condition(term_id_t condition)
{
    const Proof::Term node = _store.at(condition);

    if (node.kind == Proof::TermKind::t_app) {
        if (const std::optional<Proof::function_id_t> function = _translator.defines(static_cast<Proof::function_id_t>(node.value))) {
            // `x == x` has a value exactly where x does
            const term_id_t call = _store.app(*function, node.args);
            return _store.eq(call, call);
        }
    }

    if (node.kind == Proof::TermKind::t_op
        && (node.is_op(Proof::Op::t_and) || node.is_op(Proof::Op::t_or) || node.is_op(Proof::Op::t_not))) {
        std::vector<term_id_t> args;

        for (term_id_t part : node.args) {
            args.push_back(kernel_condition(part));
        }

        return _store.op(static_cast<Proof::Op>(node.value), node.sort, std::move(args));
    }

    return condition;
}

void Compiler::LawChecker::report_stops(
    const AST::FunctionDeclNode *law,
    const std::vector<std::optional<Compiler::KernelStop>> &lines
)
{
    Entry &entry = _entries.at(law);
    const size_t premises = entry.terms->premises.size();
    bool said = false;

    for (size_t line = 0; line < lines.size(); line++) {
        if (!lines[line].has_value()) {
            continue;
        }

        const Compiler::KernelStop &stop = *lines[line];
        said = true;
        _module = entry.module;

        // a premise not shown defined: the condition the kernel named, else every one it owes
        if (line < premises) {
            const std::vector<AST::DefinednessCondition> &owed = entry.conditions[line];

            if (stop.what == "defined" && stop.index < owed.size()) {
                report_undefined(entry.name, *entry.name_token, owed[stop.index]);
            }
            else if (!owed.empty()) {
                for (const AST::DefinednessCondition &condition : owed) {
                    report_undefined(entry.name, *entry.name_token, condition);
                }
            }
            else {
                unshown_step(
                    entry.name,
                    entry.site(),
                    fmt::format("that {} has a value", _store.render(entry.terms->premises[line]))
                );
            }

            continue;
        }

        // the step of the hint the search stopped at, by the continuations it took
        const Compiler::KernelHint *node = &entry.hint;

        for (size_t taken : stop.path) {
            if (taken >= node->next.size()) {
                break;
            }

            node = &node->next[taken];
        }

        const auto step = entry.steps.find(node);

        if (step != entry.steps.end()) {
            step->second(stop);
        }
        else {
            _bundle.collector.collect_issue<AST::Issue::LawNotCertified>(entry.site(), entry.name);
        }
    }

    // the search ended without saying where, at the deadline
    if (!said) {
        _bundle.collector.collect_issue<AST::Issue::LawNotCertified>(entry.site(), entry.name);
    }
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
            statement.add_law(Compiler::KernelLaw { entry.name, law, &entry.terms.value(), {}, target_ids(entry), {} });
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
std::vector<Compiler::LawResult> Compiler::prove_laws(AST::Bundle &bundle, const LawRun &run)
{
    std::vector<LawResult> results;
    std::vector<const AST::FunctionDeclNode *> decls;
    std::vector<const AST::Module *> modules;
    std::vector<std::optional<AST::CodeRef>> sites;
    LawChecker checker(bundle);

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

                // an unchecked module's axiom stays for a checked law to apply, and is not its result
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
                obligation.module,
                obligation.conformer->name_token.value(),
                AST::law_obligation_name(obligation),
                &obligation.conformer->complex_type(),
                waiver_for(obligation)
            });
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
            if (const AST::TypeDeclNode::LawWaiver *waiver = waiver_for(obligation)) {
                result.verdict = LawVerdict::t_waived;
                result.detail = waiver->reason;
            }
            else {
                bundle.collector.collect_issue<AST::Issue::LawObligationUnchecked>(
                    AST::CodeRef { obligation.module, obligation.conformer->name_token->make_slice() },
                    obligation.conformer->namespaced_type_name(),
                    AST::law_display_name(*obligation.law),
                    result.detail
                );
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

        if (const AST::TypeDeclNode::LawWaiver *waiver = checker.waiver_of(decls[i])) {
            if (results[i].verdict == LawVerdict::t_waived) {
                results[i].detail = waiver->reason;
            }

            if (results[i].verdict == LawVerdict::t_proven) {
                bundle.collector.collect_issue<AST::Issue::LawWaiverUnneeded>(
                    AST::CodeRef { modules[i], waiver->token.make_slice() },
                    results[i].name,
                    waiver->law
                );
            }
        }

        const auto identity = decls[i] != nullptr ? identities.find(decls[i]) : identities.end();

        if (identity != identities.end()) {
            results[i].specification = identity->second.parts.identity;
            results[i].verification = identity->second.verification;
            results[i].axioms = identity->second.axioms;
            results[i].targets = identity->second.targets;
            parts.emplace(i, identity->second.parts);
        }
    }

    check_law_locks(bundle, results, modules, sites, parts, run.approve_specifications);

    return results;
}
