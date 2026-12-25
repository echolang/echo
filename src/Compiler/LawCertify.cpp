#include "Compiler/LawChecker.h"

#include "AST/ASTFile.h"
#include "AST/ASTIssue.h"
#include "AST/ASTStringLiteral.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/FunctionDeclNode.h"
#include "Compiler/CertificateCache.h"
#include "Compiler/KernelStatement.h"
#include "Compiler/KernelTerm.h"
#include "Compiler/LawCertification.h"
#include "Compiler/LawLock.h"
#include "Compiler/LawStore.h"

#include <fmt/core.h>

#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace
{
    typedef Compiler::LawVerdict LawVerdict;
    typedef Proof::term_id_t term_id_t;

    // how many of a stopped branch's facts a report names
    constexpr size_t k_stop_facts = 12;

    // what `--emit-obligations` writes beside the statement, for whoever writes a certificate by hand
    constexpr const char *k_certificate_grammar = R"(a certificate is one line: `(verification HEX)` naming what it was written for,
then the proof. the statement it proves is statement.core, never the certificate. the whole may stand
in `(named CLAIM (N HASH...) (N HASH...) (N HASH...) KNOWN PROOF)`: what the numbers of functions, of
datatypes and of laws in PROOF name, a number and a hash in turn, so another program can read it.

  PROOF  (close DERIV)                        the goal follows from DERIV
     (cut ATOM DERIV PROOF)               ATOM follows, and is a hypothesis of PROOF
     (split VAR (GEN...) ((FRESH...)...) (PROOF...))
                                          one PROOF per constructor of VAR, by induction
     (boolCases TERM DERIV PROOF PROOF)   TERM is true, then false; DERIV shows it defined
     (induct TERM N (GEN...) DERIV PROOF)  induction on TERM's value, held in N
     (lemma ((N TY)...) (ATOM...) ATOM PROOF PROOF)
                                          a lemma over fresh variables, shown by the first PROOF
                                          where the hypotheses hold, then a lemma of the second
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
     | (linAtoms (DERIV...) (N...) (TERM...) (DERIV...) (TERM...) TERM DERIV LINCERT)
     | (divParts TERM TY C DERIV K) | (sdivParts TERM TY C DERIV K) | (shiftAs TERM DERIV)
     | (sshrParts TERM TY K DERIV J) | (zeroDiv TERM DERIV) | (notNot TERM DERIV)
     | (ring W TERM TERM DERIV DERIV)
     | (lets (DERIV...) DERIV)            each DERIV in the list checked once, in order, then the
                                          last; (ref I) is what the Ith showed, in the same sequent
     | (ref N)
  LINCERT  (close (SIDE...) (REFUTATION...)) | (take N SIDE SIDE LINCERT)
     | (split N SIDE SIDE LINCERT LINCERT) | (cut COMBO LIN LINCERT)
                                          a cut is a fact integer rounding gives, joining the facts
  TERM, TY  as in statement.core, whose lines may be (shared (TERM...) ENTRY) the same way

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

    // a second program of one run usually states the very same thing: the kernel's word on it is known, whatever
    // the caches offered since. a run that got no answer is asked again
    Compiler::KernelAnswer answer_once(const std::string &stated, const std::function<Compiler::KernelAnswer()> &ask)
    {
        static std::map<std::string, Compiler::KernelAnswer> answered;

        if (const auto known = answered.find(stated); known != answered.end()) {
            return known->second;
        }

        Compiler::KernelAnswer answer = ask();

        if (answer.failure.empty()) {
            answered.emplace(stated, answer);
        }

        return answer;
    }

    // `(verification <hex>)` then the certificate, both one line
    struct Offered
    {
        std::string verification;
        std::string proof;

        // false for a file that is not that: a certificate that could never check
        bool readable = false;
    };

    // is `text` one parenthesized form and nothing beside it, as `kernel/EchoKernel/Wire.lean` reads a line.
    // the certificate is written into the statement, where a second form would be a line of the statement
    bool is_one_form(const std::string &text)
    {
        size_t depth = 0;
        bool closed = false;

        for (size_t i = 0; i < text.size(); i++) {
            const char c = text[i];

            if (c == ' ' || c == '\t' || c == '\r') {
                continue;
            }

            if (closed || static_cast<unsigned char>(c) < 0x20 || (depth == 0 && c != '(')) {
                return false;
            }

            if (c == '(') {
                depth++;
            }
            else if (c == ')') {
                depth--;
                closed = depth == 0;
            }
            else if (c == '"') {
                for (i++; i < text.size() && text[i] != '"'; i++) {
                    i += text[i] == '\\' ? 1 : 0;
                }

                if (i >= text.size()) {
                    return false;
                }
            }
        }

        return closed;
    }

    std::optional<Offered> read_offered(const std::filesystem::path &path)
    {
        std::ifstream in(path);
        Offered offered;
        std::string header;

        if (!in) {
            return std::nullopt;
        }

        const std::string prefix = "(verification ";

        // the checker reads the whole statement as text, so one byte that is none would be every law's
        if (!std::getline(in, header) || !std::getline(in, offered.proof) || header.rfind(prefix, 0) != 0
            || !is_one_form(offered.proof) || AST::utf8_first_invalid(offered.proof).has_value()) {
            return offered;
        }

        offered.readable = true;

        if (header.rfind(prefix, 0) == 0 && header.size() > prefix.size()) {
            offered.verification = header.substr(prefix.size(), header.size() - prefix.size() - 1);
        }

        return offered;
    }
};

// one run of the checker over every law `check` left to it, a step each
class Compiler::LawChecker::Certifying
{
public:
    Certifying(LawChecker &checker, Verdicts &verdicts, const LawRun &run, const Identities &identities) :
        _checker(checker),
        _verdicts(verdicts),
        _run(run),
        _identities(identities),
        _statement(checker._store),
        _cache(run.certificate_cache)
    {
    }

    void go();

private:
    // false where there is nothing to ask of
    bool gather();

    // the statement, a kind of line each
    void state_laws();
    void state_instances();
    void state_models();
    void state_loops();
    void state_related_loops();

    // a target the statement never calls is a body the law says nothing about
    void refuse_unreached_targets();

    // what the builder is offered beside the statement
    void offer_proofs();
    void offer_values();
    void offer_cached();

    KernelAnswer ask();
    void note_unshown_stages(const KernelAnswer &raw);
    void read_answer(const KernelAnswer &raw);
    void emit_obligations();

    void report_no_checker();
    void report_halts();
    void report_law(size_t i);
    void report_unconfirmed(const AST::FunctionDeclNode *law);

    bool refuting(const AST::FunctionDeclNode *law) const;

    // what the whole run is reported at: a checked law, never one only lent to them
    AST::CodeRef run_site() const;

    // a value for every parameter, the ones the assignment leaves free chosen freely
    std::optional<std::string> values_of(const Entry &entry, const Proof::Assignment &assignment);

    LawChecker &_checker;
    Verdicts &_verdicts;
    const LawRun &_run;
    const Identities &_identities;

    KernelStatement _statement;
    std::vector<const AST::FunctionDeclNode *> _laws;

    // each generic law read at the types of the program its target is used at
    std::deque<Transfer> _transfers;
    ContractPlan _plan;

    KernelStatement::Rendered _rendered;

    // the statement's text, then the offers beside it
    std::string _text;
    size_t _stated = 0;

    // the certificate beside the module of each law that has one
    std::vector<std::optional<Offered>> _offered;
    CertificateCache _cache;

    // a law's answer, over every line it owns
    KernelAnswer _answer;

    // where the search stopped on each line a law owns, its premises' first and its own last
    std::vector<std::vector<std::optional<KernelStop>>> _stops;

    // the laws whose search a run of the checker stopped in, and how it stopped
    std::map<size_t, std::string> _halted;
};

void Compiler::LawChecker::certify(Verdicts &verdicts, const Compiler::LawRun &run, const Identities &identities)
{
    Certifying(*this, verdicts, run, identities).go();
}

void Compiler::LawChecker::Certifying::go()
{
    if (!gather()) {
        return;
    }

    state_laws();
    state_instances();
    refuse_unreached_targets();
    state_models();
    state_loops();
    state_related_loops();
    _rendered = _statement.render();

    offer_proofs();
    offer_values();
    offer_cached();

    const KernelAnswer raw = ask();
    _cache.keep(raw, _run.kept_certificates);
    note_unshown_stages(raw);
    read_answer(raw);

    if (!_run.emit_obligations.empty()) {
        emit_obligations();
    }

    if (!_answer.failure.empty()) {
        report_no_checker();
        return;
    }

    report_halts();

    // in the order laws finished, as `check` would have reported them
    for (size_t i = 0; i < _laws.size(); i++) {
        report_law(i);
    }
}

bool Compiler::LawChecker::Certifying::refuting(const AST::FunctionDeclNode *law) const
{
    const Entry &entry = _checker._entries.at(law);
    return entry.verdict == LawVerdict::t_refuted && entry.counterexample.has_value();
}

AST::CodeRef Compiler::LawChecker::Certifying::run_site() const
{
    const auto checked = std::find_if(_laws.begin(), _laws.end(), [&](const AST::FunctionDeclNode *law) {
        const AST::Module *module = _checker._entries.at(law).module;
        return module == nullptr || module->checks_laws;
    });

    return _checker._entries.at(checked != _laws.end() ? *checked : _laws.front()).site();
}

bool Compiler::LawChecker::Certifying::gather()
{
    for (const AST::FunctionDeclNode *law : _checker._finished) {
        const Entry &entry = _checker._entries.at(law);

        if (entry.verdict == LawVerdict::t_assumed) {
            _statement.add_axiom(entry.name, law, entry.terms.value());
        }
    }

    for (const AST::FunctionDeclNode *law : _checker._finished) {
        if (_checker._entries.at(law).for_kernel || refuting(law)) {
            _laws.push_back(law);
        }
    }

    if (_laws.empty()) {
        return false;
    }

    _transfers = _checker.transfers_of(_laws);
    std::map<const AST::FunctionDeclNode *, std::set<Proof::function_id_t>> transferred;

    for (const Transfer &transfer : _transfers) {
        transferred[transfer.generic].insert(transfer.at_type);
    }

    _plan = _checker.contract_plan(_laws, transferred);
    _laws = _plan.order;

    return true;
}

void Compiler::LawChecker::Certifying::state_laws()
{
    for (const AST::FunctionDeclNode *law : _laws) {
        const Entry &entry = _checker._entries.at(law);
        std::vector<std::vector<term_id_t>> conditions;

        for (const std::vector<AST::DefinednessCondition> &line : entry.conditions) {
            conditions.emplace_back();

            for (const AST::DefinednessCondition &condition : line) {
                conditions.back().push_back(_checker.kernel_condition(condition.holds));
            }
        }

        Compiler::KernelLaw added { entry.name, law, &entry.terms.value(), entry.hint, _checker.target_ids(entry), std::move(conditions) };
        added.blind = _plan.blind.at(law);

        for (const AST::LawTerms &assumed : entry.assumed) {
            added.assumed.push_back(&assumed);
        }

        // one under assumptions is read by a later law making them too, which the kernel sees to
        if (const auto contract = _plan.contract.find(law); contract != _plan.contract.end()) {
            added.contract = contract->second;

            // an invariant's obligation adds a fact at a call, and the call's body is read as ever
            added.open_contract = law->owed_invariant != nullptr;

            if (entry.targets.size() == 1) {
                if (const auto handed = _checker._translator.handed(**entry.targets.begin())) {
                    added.handed = Compiler::KernelHanded { handed->parameters, handed->premises, handed->handed, handed->fitting };
                }

                if (const auto bounded = _checker._translator.bounded(**entry.targets.begin(), *entry.terms)) {
                    added.bounded = Compiler::KernelBounded { bounded->premises, bounded->handed };
                }
            }
        }

        _statement.add_law(std::move(added));
    }
}

void Compiler::LawChecker::Certifying::state_instances()
{
    for (const Transfer &transfer : _transfers) {
        const auto position = std::find(_laws.begin(), _laws.end(), transfer.generic);
        const auto component = _plan.component.find(transfer.at_type);

        if (position == _laws.end()) {
            continue;
        }

        _statement.add_instance(Compiler::KernelInstance {
            transfer.name,
            static_cast<size_t>(position - _laws.begin()),
            transfer.stated,
            &transfer.terms,
            transfer.carriers,
            transfer.at_carriers,
            transfer.at_type,
            transfer.handed,
            component != _plan.component.end() && !transfer.obligation ? std::optional(component->second) : std::nullopt
        });
    }
}

void Compiler::LawChecker::Certifying::refuse_unreached_targets()
{
    for (size_t i = 0; i < _laws.size(); i++) {
        const Entry &entry = _checker._entries.at(_laws[i]);
        const std::set<Proof::function_id_t> reached = _statement.reached(i);

        // an obligation is about the value its producer leaves, which one that writes no field never reaches
        if (refuting(_laws[i]) || _laws[i]->owed_invariant != nullptr) {
            continue;
        }

        for (const AST::FunctionDeclNode *target : entry.targets) {
            const std::optional<Proof::function_id_t> id = _checker._translator.function_id(target);

            if (!id.has_value() || !reached.contains(*id)) {
                _checker.report<AST::Issue::LawTargetNotReached>(
                    entry.site(),
                    entry.name,
                    target->func_name()
                );
                _checker._entries.at(_laws[i]).for_kernel = false;
                _checker._entries.at(_laws[i]).verdict = LawVerdict::t_not_proven;
                _verdicts[_laws[i]] = LawVerdict::t_not_proven;
            }
        }
    }
}

void Compiler::LawChecker::Certifying::state_models()
{
    for (AST::LawTranslator::Domain &domain : _checker._translator.model_domains()) {
        _statement.add_domain(domain.function, std::move(domain.premises));
    }

    for (const AST::LawTranslator::SequenceShape &shape : _checker._translator.sequence_shapes()) {
        Compiler::KernelStatement::Sequence sequence;
        sequence.datatype = shape.datatype;
        sequence.element = shape.element;
        sequence.length = shape.length;
        sequence.roles = {
            { "count", shape.count }, { "fits", shape.fits }, { "get", shape.at }, { "set", shape.set }, { "mismatch", shape.mismatch },
            { "grow", shape.grow }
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

        _statement.add_sequence(std::move(sequence));
    }
}

void Compiler::LawChecker::Certifying::state_loops()
{
    for (const AST::LawTranslator::LoopLemma &lemma : _checker._translator.loop_lemmas()) {
        std::vector<Proof::term_id_t> premises = lemma.premises;
        premises.insert(premises.end(), lemma.entry.begin(), lemma.entry.end());
        std::vector<std::pair<std::vector<term_id_t>, term_id_t>> stages;

        for (const AST::LawTranslator::LoopStage &stage : lemma.stages) {
            std::vector<term_id_t> given = stage.premises;
            given.insert(given.end(), lemma.entry.begin(), lemma.entry.end());
            stages.emplace_back(std::move(given), stage.claim);
        }

        auto [before, blind] = _checker.lemma_slot(_plan, lemma.function);
        _statement.add_loop_lemma(
            lemma.function,
            std::move(premises),
            lemma.claim,
            lemma.measures,
            before,
            std::move(blind),
            std::move(stages)
        );
    }
}

void Compiler::LawChecker::Certifying::state_related_loops()
{
    std::set<std::pair<Proof::function_id_t, std::vector<size_t>>> alike;

    for (const auto &[function, order, relation] : _checker.related_loop_calls(_laws)) {
        const AST::LawTranslator::LoopLemma &loop = *std::find_if(
            _checker._translator.loop_lemmas().begin(), _checker._translator.loop_lemmas().end(), [&](const auto &lemma) {
                return lemma.function == function;
            }
        );

        const std::vector<term_id_t> params = _checker._store.function(function).params;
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
            premises.push_back(_checker._store.substitute(premises[k], permute));
        }

        // that the two answer alike, and where the claim relates them otherwise, that relation too: one
        // lemma line each
        auto [before, blind] = _checker.lemma_slot(_plan, function);
        const term_id_t same = _checker._store.eq(_checker._store.app(function, params), _checker._store.app(function, permuted));
        std::vector<term_id_t> claims;

        if (alike.emplace(function, order).second) {
            claims.push_back(same);
        }

        if (relation.has_value() && *relation != same) {
            claims.push_back(*relation);
        }

        for (term_id_t claim : claims) {
            _statement.add_loop_lemma(function, premises, claim, loop.measures, before, blind);
        }
    }
}

void Compiler::LawChecker::Certifying::offer_proofs()
{
    _offered.resize(_laws.size());

    // one written beside the module is offered in place of the one the builder would find
    for (size_t i = 0; i < _laws.size(); i++) {
        const Entry &entry = _checker._entries.at(_laws[i]);

        if (entry.module == nullptr || entry.module->proofs_directory.empty()) {
            continue;
        }

        _offered[i] = read_offered(entry.module->proofs_directory / certificate_file(entry.name));

        if (_offered[i].has_value() && _offered[i]->readable) {
            _statement.add_certificate(_statement.position_of(i), _offered[i]->proof);
        }
    }
}

std::optional<std::string> Compiler::LawChecker::Certifying::values_of(const Entry &entry, const Proof::Assignment &assignment)
{
    std::string out;

    for (term_id_t parameter : entry.terms->parameters) {
        const auto given = std::find_if(assignment.begin(), assignment.end(), [&](const auto &pair) {
            return pair.first == parameter;
        });

        const std::optional<term_id_t> value = given != assignment.end()
            ? std::optional<term_id_t>(given->second)
            : _checker._prover.some_value(_checker._store.at(parameter).sort);

        if (!value.has_value()) {
            return std::nullopt;
        }

        out += (out.empty() ? "" : " ") + _statement.value(*value);
    }

    return "(" + out + ")";
}

void Compiler::LawChecker::Certifying::offer_values()
{
    // the search's counterexamples and witnesses, each judged by the kernel's evaluator
    for (size_t i = 0; i < _laws.size(); i++) {
        const Entry &entry = _checker._entries.at(_laws[i]);

        if (refuting(_laws[i])) {
            if (const std::optional<std::string> values = values_of(entry, *entry.counterexample)) {
                _statement.add_refute(_statement.position_of(i), *values);
            }
        }
        else if (_run.witnesses && !entry.terms->premises.empty() && !entry.suspect_vacuous) {
            const std::optional<Proof::Assignment> found = _checker._prover.witness(entry.terms->premises);
            const std::optional<std::string> values = found.has_value() ? values_of(entry, *found) : std::nullopt;

            if (values.has_value()) {
                _statement.add_witness(_statement.position_of(i), *values);
            }
        }
    }

    // premises the search found never all hold are a warning once the kernel shows they cannot
    for (size_t i = 0; i < _laws.size(); i++) {
        if (_checker._entries.at(_laws[i]).suspect_vacuous && !refuting(_laws[i])) {
            _statement.add_vacuous(_statement.position_of(i));
        }
    }
}

void Compiler::LawChecker::Certifying::offer_cached()
{
    std::vector<std::string> verifications;

    for (const AST::FunctionDeclNode *law : _laws) {
        const auto identity = _identities.find(law);
        verifications.push_back(identity != _identities.end() ? identity->second.verification : "");
    }

    _cache.offer(_statement, _rendered, verifications);
}

Compiler::KernelAnswer Compiler::LawChecker::Certifying::ask()
{
    // the certificates found are wanted where someone reads them
    const bool certificates = !_run.emit_obligations.empty() || _cache.is_open();
    const std::string stated = _rendered.text();
    _stated = stated.size();
    _text = stated + _rendered.explains + _rendered.contracts + _statement.extras_text();

    const std::string asked = fmt::format(
        "{}{}{}\n{} {} {}",
        stated, _rendered.explains, _rendered.contracts, certificates, _run.witnesses, _run.checker_memory
    );

    return answer_once(Compiler::blake3_hex(asked), [&]() {
        return Compiler::run_law_kernel(
            _text + Compiler::law_store_line(_run.proof_store),
            _statement.kernel_owners().size(),
            certificates,
            _cache.recall(),
            _run.checker_memory
        );
    });
}

void Compiler::LawChecker::Certifying::note_unshown_stages(const Compiler::KernelAnswer &raw)
{
    if (!raw.failure.empty()) {
        return;
    }

    // which stage of each loop the kernel did not take, where it said which it took
    std::set<Proof::function_id_t> shown;

    for (size_t line = 0; line < _rendered.lemma_loops.size(); line++) {
        if (_rendered.lemma_loops[line].has_value() && raw.lemmas.contains(line)) {
            shown.insert(*_rendered.lemma_loops[line]);
        }
    }

    for (size_t line = 0; line < _rendered.lemma_stages.size(); line++) {
        const auto &stage = _rendered.lemma_stages[line];

        if (stage.has_value() && !shown.contains(stage->first) && !raw.lemmas.contains(line)) {
            _checker._unshown_stages[stage->first].push_back(stage->second);
        }
    }
}

void Compiler::LawChecker::Certifying::read_answer(const Compiler::KernelAnswer &raw)
{
    _answer.failure = raw.failure;
    _stops.resize(_laws.size());

    if (!raw.failure.empty()) {
        return;
    }

    const std::vector<size_t> owners = _statement.kernel_owners();
    _answer.halts = raw.halts;

    for (const Compiler::KernelHalt &halt : raw.halts) {
        if (halt.kind == Compiler::KernelHalt::Kind::t_law && halt.index < owners.size()) {
            _halted.emplace(owners[halt.index], halt.how);
        }
    }

    // a law is proven when its own line and every premise's definedness are
    _answer.proven.assign(_laws.size(), true);
    _answer.certificates.assign(_laws.size(), "");
    _answer.refuted.assign(_laws.size(), false);
    _answer.witnessed.assign(_laws.size(), false);
    _answer.vacuous.assign(_laws.size(), false);
    _answer.reasons.assign(_laws.size(), "");

    for (size_t k = 0; k < owners.size(); k++) {
        _answer.proven[owners[k]] = _answer.proven[owners[k]] && raw.proven[k];
        _stops[owners[k]].push_back(raw.stops[k]);
    }

    for (size_t i = 0; i < _laws.size(); i++) {
        _answer.certificates[i] = raw.certificates[_statement.position_of(i)];
        _answer.refuted[i] = raw.refuted[_statement.position_of(i)];
        _answer.witnessed[i] = raw.witnessed[_statement.position_of(i)];
        _answer.vacuous[i] = raw.vacuous[_statement.position_of(i)];
        _answer.reasons[i] = raw.reasons[_statement.position_of(i)];
    }
}

void Compiler::LawChecker::Certifying::emit_obligations()
{
    std::error_code error;
    std::filesystem::create_directories(_run.emit_obligations, error);
    std::ofstream(_run.emit_obligations / "statement.core", std::ios::binary) << _text.substr(0, _stated);
    // what the builder is offered beside it, untrusted: the statement then this is the checker's input
    std::ofstream(_run.emit_obligations / "search.core", std::ios::binary) << _text.substr(_stated);
    std::ofstream(_run.emit_obligations / "certificate.grammar", std::ios::binary) << k_certificate_grammar;

    for (size_t i = 0; i < _laws.size() && i < _answer.certificates.size(); i++) {
        const auto identity = _identities.find(_laws[i]);

        if (_answer.certificates[i].empty() || identity == _identities.end()) {
            continue;
        }

        std::ofstream(_run.emit_obligations / certificate_file(_checker._entries.at(_laws[i]).name), std::ios::binary)
            << fmt::format("(verification {})\n{}\n", identity->second.verification, _answer.certificates[i]);
    }
}

void Compiler::LawChecker::Certifying::report_unconfirmed(const AST::FunctionDeclNode *law)
{
    // the search's counterexample stands only once the kernel has evaluated it
    const Entry &entry = _checker._entries.at(law);
    _checker.report<AST::Issue::LawRefutationUnconfirmed>(entry.site(), entry.name, entry.counterexample_text);
}

void Compiler::LawChecker::Certifying::report_no_checker()
{
    _checker.report<AST::Issue::LawCheckerUnavailable>(run_site(), _answer.failure);

    for (const AST::FunctionDeclNode *law : _laws) {
        if (refuting(law)) {
            report_unconfirmed(law);
        }

        _checker.settle(_verdicts, law, LawVerdict::t_no_kernel);
    }
}

void Compiler::LawChecker::Certifying::report_halts()
{
    // a search the checker stopped in that belongs to no one law: what it was for, by the function it is about
    for (const Compiler::KernelHalt &halt : _answer.halts) {
        const auto function = [&](size_t index) {
            return index < _rendered.functions.size() ? _rendered.functions[index] : fmt::format("function {}", index);
        };

        std::string what;

        switch (halt.kind) {
            case Compiler::KernelHalt::Kind::t_law:
                continue;

            case Compiler::KernelHalt::Kind::t_lemma:
                what = halt.index < _rendered.lemma_functions.size()
                    ? fmt::format("the lemma about '{}'", function(_rendered.lemma_functions[halt.index]))
                    : "a lemma";

                if (halt.index < _rendered.lemma_stages.size() && _rendered.lemma_stages[halt.index].has_value()) {
                    what = fmt::format(
                        "a round of '{}' keeping its invariant {}",
                        function(_rendered.lemma_functions[halt.index]),
                        _rendered.lemma_stages[halt.index]->second + 1
                    );
                }

                break;

            case Compiler::KernelHalt::Kind::t_scoped_lemma:
                what = halt.index < _rendered.lemma_functions.size()
                    ? fmt::format("the lemma about '{}' under a law's assumptions", function(_rendered.lemma_functions[halt.index]))
                    : "a lemma under a law's assumptions";
                break;

            case Compiler::KernelHalt::Kind::t_totality:
                what = fmt::format("a proof that '{}' always ends", function(halt.index));
                break;

            case Compiler::KernelHalt::Kind::t_fits:
                what = fmt::format("a proof that what '{}' answers fits", function(halt.index));
                break;

            case Compiler::KernelHalt::Kind::t_instance:
                what = halt.index < _transfers.size()
                    ? fmt::format("what '{}' assumes of its type", _transfers[halt.index].name)
                    : "what a generic law assumes of a type";
                break;

            case Compiler::KernelHalt::Kind::t_vacuous:
                what = "whether a law's premises can all hold";

                for (size_t i = 0; i < _laws.size(); i++) {
                    if (_statement.position_of(i) == halt.index) {
                        what = fmt::format("whether the premises of '{}' can all hold", _checker._entries.at(_laws[i]).name);
                    }
                }

                break;
        }

        _checker.report<AST::Issue::LawCheckerStoppedSearch>(run_site(), what, halt.how);
    }
}

void Compiler::LawChecker::Certifying::report_law(size_t i)
{
    Entry &tried = _checker._entries.at(_laws[i]);

    // a counterexample the kernel confirmed is reported whatever a waiver says
    if (refuting(_laws[i])) {
        if (_answer.refuted[i] && tried.invariant != nullptr) {
            _checker.report<AST::Issue::InvariantBroken>(
                tried.site(),
                AST::invariant_producer_words(*tried.invariant),
                tried.invariant->type->name.value_or("<anonymous>"),
                AST::law_display_name(*tried.invariant->invariant),
                tried.counterexample_text
            );
        }
        else if (_answer.refuted[i]) {
            _checker.report<AST::Issue::LawRefuted>(tried.site(), tried.name, tried.counterexample_text);
        }
        else if (_checker.waiver_of(_laws[i]) != nullptr) {
            _checker.settle(_verdicts, _laws[i], LawVerdict::t_waived);
        }
        else {
            report_unconfirmed(_laws[i]);
            _checker.settle(_verdicts, _laws[i], LawVerdict::t_not_proven);
        }

        return;
    }

    // one whose target it never reaches was reported already
    if (!tried.for_kernel) {
        return;
    }

    if (_answer.vacuous[i]) {
        _checker.report<AST::Issue::LawPremisesUnsatisfiable>(tried.site(), tried.name);
        tried.vacuity = LawVacuity::t_vacuous;
    }
    else if (_run.witnesses && !tried.terms->premises.empty()) {
        tried.vacuity = _answer.witnessed[i] ? LawVacuity::t_satisfiable : LawVacuity::t_unknown;
    }

    // costs its own law and no other, proven or not
    if (_offered[i].has_value() && !_offered[i]->readable) {
        _checker.report<AST::Issue::GenericError>(tried.site(), fmt::format(
            "The certificate '{}' offered for the law '{}' does not read: it is a '(verification HASH)' line and one "
            "certificate on the next. Remove it to let echoc build one.",
            certificate_file(tried.name),
            tried.name
        ));
        tried.rejection = "its certificate does not read";
        _checker.settle(_verdicts, _laws[i], LawVerdict::t_rejected);
        return;
    }

    if (_answer.proven[i]) {
        _checker.settle(_verdicts, _laws[i], LawVerdict::t_proven);
        return;
    }

    if (_offered[i].has_value()) {
        const auto identity = _identities.find(_laws[i]);
        const bool stale = identity != _identities.end() && _offered[i]->verification != identity->second.verification;
        _checker.report<AST::Issue::LawCertificateRejected>(tried.site(), tried.name, stale, _answer.reasons[i]);
        tried.rejection = _answer.reasons[i];
        _checker.settle(_verdicts, _laws[i], stale ? LawVerdict::t_stale : LawVerdict::t_rejected);
        return;
    }

    // a waiver accepts what is not proven, never a counterexample the kernel confirmed
    _checker.settle(_verdicts, _laws[i], _checker.waiver_of(_laws[i]) != nullptr ? LawVerdict::t_waived : LawVerdict::t_not_proven);

    if (_checker.waiver_of(_laws[i]) != nullptr) {
        return;
    }

    if (const auto stopped = _halted.find(i); stopped != _halted.end()) {
        _checker.report<AST::Issue::LawCheckerStopped>(tried.site(), tried.name, stopped->second);
    }
    else {
        _checker.report_stops(_laws[i], _stops[i], _answer.reasons[i], _rendered);
    }

    // a loop it reaches whose rounds were not shown to keep an invariant, which is likely why
    if (const auto reached = _plan.reaches.find(_laws[i]); reached != _plan.reaches.end()) {
        _checker._module = tried.module;

        for (const Proof::function_id_t function : reached->second) {
            if (tried.name_token.has_value() && _checker.report_unshown_stage(tried.name, *tried.name_token, function)) {
                break;
            }
        }
    }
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
    const std::vector<std::optional<Compiler::KernelStop>> &lines,
    const std::string &refused,
    const Compiler::KernelStatement::Rendered &rendered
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

        // the search ran out of its steps: where it was says nothing about what holds
        if (stop.what == "spent") {
            report<AST::Issue::LawSearchSpent>(entry.site(), entry.name);
            continue;
        }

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
            report<AST::Issue::LawNotCertified>(entry.site(), entry.name, refused);
        }
    }

    // the search ended without saying where: at its deadline, or with a certificate the checker refused
    if (!said) {
        report<AST::Issue::LawNotCertified>(entry.site(), entry.name, refused);
    }

    for (const std::optional<Compiler::KernelStop> &stop : lines) {
        if (stop.has_value()) {
            report_stop_context(entry, *stop, rendered);
        }
    }
}

void Compiler::LawChecker::report_stop_context(
    const Entry &entry,
    const Compiler::KernelStop &stop,
    const Compiler::KernelStatement::Rendered &rendered
)
{
    if (stop.goal.empty()) {
        return;
    }

    const std::optional<std::string> goal = Compiler::kernel_atom_text(_store, stop.goal, rendered, entry.terms->parameters);

    if (!goal.has_value()) {
        return;
    }

    // the facts the branch reached last first: those are what the steps before the stop added
    std::vector<std::string> known;

    for (auto fact = stop.known.rbegin(); fact != stop.known.rend() && known.size() < k_stop_facts; ++fact) {
        const std::optional<std::string> text = Compiler::kernel_atom_text(_store, *fact, rendered, entry.terms->parameters);

        if (text.has_value() && *text != "true" && std::find(known.begin(), known.end(), *text) == known.end()) {
            known.push_back(*text);
        }
    }

    // with nothing known, what is left is the claim as the law states it, which the stop already names
    if (known.empty()) {
        return;
    }

    report<AST::Issue::LawStoppedWith>(entry.site(), entry.name, known, *goal);
}
