#include "Compiler/KernelStatement.h"

#include "AST/ASTLawTerm.h"
#include "Compiler/LawLock.h"

#include <atomic>
#include <fmt/core.h>

#include <algorithm>

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Sort Sort;
    typedef Proof::TermKind TermKind;
    typedef Proof::term_id_t term_id_t;

    // what an unknown variable is written as: the kernel finds it in no scope and refuses the law
    constexpr size_t k_unscoped = 1000000;

    // the most of a line's conditions a search that stops puts in words, counted as written out
    constexpr size_t k_longest_explained = 100000;

    // the most terms a line an identity is hashed over writes out. a longer one, which names a value twice in
    // the value the next names twice, is hashed with its shared values written once
    constexpr size_t k_longest_identified = 4000000;

    const char *operator_name(Op op)
    {
        switch (op) {
            case Op::t_add: return "add";
            case Op::t_sub: return "sub";
            case Op::t_mul: return "mul";
            case Op::t_neg: return "neg";
            case Op::t_bit_and: return "and";
            case Op::t_bit_or: return "or";
            case Op::t_bit_xor: return "xor";
            case Op::t_bit_not: return "not";
            case Op::t_div: return "div";
            case Op::t_rem: return "rem";
            case Op::t_shl: return "shl";
            case Op::t_shr: return "shr";
            case Op::t_cast: return "cast";
            case Op::t_eq: return "eq";
            case Op::t_lt: return "lt";
            case Op::t_le: return "le";
            case Op::t_not: return "lnot";
            case Op::t_and:
            case Op::t_or:
                break;
        }

        return "";
    }

    // the functions a term names directly, without reading their bodies
    void named_functions(const Proof::TermStore &store, term_id_t term, std::set<Proof::function_id_t> &into)
    {
        const Proof::Term &node = store.at(term);

        if (node.kind == TermKind::t_app) {
            into.insert(static_cast<Proof::function_id_t>(node.value));
        }

        for (term_id_t arg : node.args) {
            named_functions(store, arg, into);
        }
    }
};

void Compiler::KernelStatement::add_axiom(const std::string &name, const AST::FunctionDeclNode *decl, const AST::LawTerms &terms)
{
    _axioms.push_back(Axiom { name, decl, &terms });
}

void Compiler::KernelStatement::add_instance(Compiler::KernelInstance instance)
{
    _instances.push_back(std::move(instance));
}

void Compiler::KernelStatement::add_law(Compiler::KernelLaw law)
{
    _laws.push_back(std::move(law));
}

void Compiler::KernelStatement::reach_sort(const Proof::Sort &sort, Numbering &numbering) const
{
    if (!sort.is_data() || numbering.datatype_index.contains(sort.datatype)) {
        return;
    }

    numbering.datatype_index.emplace(sort.datatype, numbering.datatypes.size());
    numbering.datatypes.push_back(sort.datatype);

    for (const Proof::Constructor &constructor : _store->datatype(sort.datatype).constructors) {
        for (const Sort &field : constructor.fields) {
            reach_sort(field, numbering);
        }
    }
}

void Compiler::KernelStatement::reach_term(Proof::term_id_t term, Numbering &numbering) const
{
    if (!numbering.reached.insert(term).second) {
        return;
    }

    const Proof::Term &node = _store->at(term);
    reach_sort(node.sort, numbering);

    for (term_id_t arg : node.args) {
        reach_term(arg, numbering);
    }

    if (node.kind == TermKind::t_app) {
        reach_function(static_cast<Proof::function_id_t>(node.value), numbering);
    }
}

void Compiler::KernelStatement::reach_function(Proof::function_id_t id, Numbering &numbering) const
{
    const Proof::Function &function = _store->function(id);

    if (function.stops || numbering.function_index.contains(id)) {
        return;
    }

    numbering.function_index.emplace(id, numbering.functions.size());
    numbering.functions.push_back(id);

    for (term_id_t param : function.params) {
        reach_sort(_store->at(param).sort, numbering);
    }

    if (function.body != Proof::k_no_term && !numbering.stop_at.contains(id)) {
        reach_term(function.body, numbering);
    }
}

void Compiler::KernelStatement::reach_hint(const Compiler::KernelHint &hint, Numbering &numbering) const
{
    for (term_id_t term : hint.terms) {
        reach_term(term, numbering);
    }

    for (const KernelHint &next : hint.next) {
        reach_hint(next, numbering);
    }
}

void Compiler::KernelStatement::reach_terms(const AST::LawTerms &terms, Numbering &numbering) const
{
    for (term_id_t parameter : terms.parameters) {
        reach_term(parameter, numbering);
    }

    for (term_id_t premise : terms.premises) {
        reach_term(premise, numbering);
    }

    reach_term(terms.claim, numbering);
}

Compiler::KernelStatement::Numbering Compiler::KernelStatement::numbering_of(size_t law, bool bodies) const
{
    Numbering numbering;

    if (!bodies) {
        numbering.stop_at = _laws[law].targets;
    }

    reach_terms(*_laws[law].terms, numbering);

    for (const AST::LawTerms *assumed : _laws[law].assumed) {
        reach_terms(*assumed, numbering);
    }

    // an axiom about a function the law reaches constrains it, and may reach further
    std::vector<bool> taken(_axioms.size(), false);

    for (bool grew = true; grew;) {
        grew = false;

        for (size_t i = 0; i < _axioms.size(); i++) {
            if (taken[i]) {
                continue;
            }

            std::set<Proof::function_id_t> named;
            named_functions(*_store, _axioms[i].terms->claim, named);

            for (term_id_t premise : _axioms[i].terms->premises) {
                named_functions(*_store, premise, named);
            }

            const bool about = std::any_of(named.begin(), named.end(), [&](Proof::function_id_t id) {
                return numbering.function_index.contains(id);
            });

            if (about) {
                taken[i] = true;
                grew = true;
                numbering.axioms.push_back(i);
                reach_terms(*_axioms[i].terms, numbering);
            }
        }
    }

    return numbering;
}

std::string Compiler::KernelStatement::quoted(const std::string &text) const
{
    std::string out = "\"";

    for (char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
        }

        // one statement per line, so a name never spans two
        out += c == '\n' ? ' ' : c;
    }

    return out + "\"";
}

std::string Compiler::KernelStatement::sort(const Proof::Sort &sort, const Numbering &numbering) const
{
    switch (sort.kind) {
        case Proof::SortKind::t_bool:
            return "b";
        case Proof::SortKind::t_int:
            return fmt::format("(i {} {})", sort.bits, sort.is_signed ? "s" : "u");
        case Proof::SortKind::t_data: {
            const auto known = numbering.datatype_index.find(sort.datatype);
            return fmt::format("(d {})", known != numbering.datatype_index.end() ? known->second : k_unscoped);
        }
    }

    return "b";
}

namespace
{
    size_t next_scope()
    {
        static std::atomic<size_t> last = 0;

        return ++last;
    }
}

Compiler::KernelStatement::Scope::Scope() :
    id(next_scope())
{};

std::string Compiler::KernelStatement::shared_line(const std::function<std::string(Sharing *)> &make)
{
    Sharing sharing;
    make(&sharing);
    sharing.counting = false;
    sharing.scope = 0;
    const std::string entry = make(&sharing);

    if (sharing.definitions.empty()) {
        return entry;
    }

    std::string definitions;

    for (const std::string &definition : sharing.definitions) {
        definitions += (definitions.empty() ? "" : " ") + definition;
    }

    return fmt::format("(shared ({}) {})", definitions, entry);
}

std::string Compiler::KernelStatement::term(
    Proof::term_id_t id,
    const Scope &scope,
    const Numbering &numbering,
    Sharing *sharing
) const
{
    // a variable is written by the scope it is read in, so only terms of one scope are shared
    if (sharing == nullptr || (sharing->scope != 0 && sharing->scope != scope.id)) {
        return term_node(id, scope, numbering, nullptr);
    }

    sharing->scope = scope.id;

    if (sharing->counting) {
        if (sharing->uses[id]++ == 0) {
            term_node(id, scope, numbering, sharing);
        }

        return {};
    }

    // a leaf is no longer than a reference to it
    const auto uses = sharing->uses.find(id);

    if (uses == sharing->uses.end() || uses->second < 2 || _store->at(id).args.empty()) {
        return term_node(id, scope, numbering, sharing);
    }

    auto found = sharing->index.find(id);

    if (found == sharing->index.end()) {
        std::string text = term_node(id, scope, numbering, sharing);
        found = sharing->index.emplace(id, sharing->definitions.size()).first;
        sharing->definitions.push_back(std::move(text));
    }

    return fmt::format("(@ {})", found->second);
}

std::string Compiler::KernelStatement::term_node(
    Proof::term_id_t id,
    const Scope &scope,
    const Numbering &numbering,
    Sharing *sharing
) const
{
    const Proof::Term &node = _store->at(id);
    const std::string type = sort(node.sort, numbering);

    const auto arg = [&](size_t index) {
        return term(node.args[index], scope, numbering, sharing);
    };

    const auto args = [&]() {
        std::string out;

        for (term_id_t part : node.args) {
            out += " " + term(part, scope, numbering, sharing);
        }

        return out;
    };

    switch (node.kind) {
        case TermKind::t_var: {
            const auto known = scope.find(id);
            return fmt::format("(v {} {})", known != scope.end() ? known->second : k_unscoped + node.value, type);
        }

        case TermKind::t_int:
            return fmt::format("(n {} {})", type, node.value);

        case TermKind::t_bool:
            return node.value != 0 ? "true" : "false";

        case TermKind::t_ctor:
            return fmt::format("(c {} {}{})", numbering.datatype_index.at(node.sort.datatype), node.value, args());

        case TermKind::t_proj: {
            // the field of the one constructor it names; any other has no value there
            const Sort subject = _store->at(node.args[0]).sort;
            std::string arms;

            for (size_t ctor = 0; ctor < _store->datatype(subject.datatype).constructors.size(); ctor++) {
                arms += ctor == node.aux ? fmt::format(" (f 0 {} {})", node.value, type) : fmt::format(" (stop {})", type);
            }

            return fmt::format("(m {} {}{})", type, arg(0), arms);
        }

        case TermKind::t_app: {
            const auto function = static_cast<Proof::function_id_t>(node.value);

            if (_store->function(function).stops) {
                return fmt::format("(stop {})", type);
            }

            return fmt::format("(a {} {}{})", numbering.function_index.at(function), type, args());
        }

        case TermKind::t_match: {
            std::string arms;

            for (size_t i = 1; i < node.args.size(); i++) {
                arms += " " + arg(i);
            }

            return fmt::format("(m {} {}{})", type, arg(0), arms);
        }

        case TermKind::t_ite:
            return fmt::format("(if {} {} {})", arg(0), arg(1), arg(2));

        case TermKind::t_op:
            break;
    }

    const auto op = static_cast<Op>(node.value);
    const std::string operand = node.args.empty() ? type : sort(_store->at(node.args[0]).sort, numbering);

    switch (op) {
        case Op::t_and:
            return fmt::format("(if {} {} false)", arg(0), arg(1));
        case Op::t_or:
            return fmt::format("(if {} true {})", arg(0), arg(1));
        case Op::t_neg:
        case Op::t_bit_not:
        case Op::t_cast:
        case Op::t_not:
            return fmt::format("(u {} {} {} {})", operator_name(op), type, operand, arg(0));
        default:
            return fmt::format("(o {} {} {} {} {})", operator_name(op), type, operand, arg(0), arg(1));
    }
}

std::string Compiler::KernelStatement::law_line(
    const char *kind,
    const std::string &name,
    const AST::LawTerms &terms,
    const Numbering &numbering,
    Sharing *sharing
) const
{
    Scope scope;
    std::string params;

    for (size_t i = 0; i < terms.parameters.size(); i++) {
        scope.emplace(terms.parameters[i], i);
        params += fmt::format("{}({} {})", i == 0 ? "" : " ", i, sort(_store->at(terms.parameters[i]).sort, numbering));
    }

    std::string premises;

    for (size_t i = 0; i < terms.premises.size(); i++) {
        premises += (i == 0 ? "" : " ") + term(terms.premises[i], scope, numbering, sharing);
    }

    return fmt::format("({} {} ({}) ({}) {}", kind, quoted(name), params, premises, term(terms.claim, scope, numbering, sharing));
}

std::string Compiler::KernelStatement::assumed_text(
    const std::vector<const AST::LawTerms *> &assumed,
    const Numbering &numbering,
    Sharing *sharing
) const
{
    if (assumed.empty()) {
        return "";
    }

    std::string out = " (assume";

    for (const AST::LawTerms *terms : assumed) {
        Scope scope;
        std::string params;

        for (size_t i = 0; i < terms->parameters.size(); i++) {
            scope.emplace(terms->parameters[i], i);
            params += fmt::format("{}({} {})", i == 0 ? "" : " ", i, sort(_store->at(terms->parameters[i]).sort, numbering));
        }

        std::string premises;

        for (size_t i = 0; i < terms->premises.size(); i++) {
            premises += (i == 0 ? "" : " ") + term(terms->premises[i], scope, numbering, sharing);
        }

        out += fmt::format(" (({}) ({}) {})", params, premises, term(terms->claim, scope, numbering, sharing));
    }

    return out + ")";
}

std::string Compiler::KernelStatement::datatype_line(Proof::datatype_id_t id, const Numbering &numbering) const
{
    const Proof::Datatype &datatype = _store->datatype(id);
    std::string out = "(data " + quoted(datatype.name);

    for (const Proof::Constructor &constructor : datatype.constructors) {
        out += " (" + quoted(constructor.name);

        for (const Sort &field : constructor.fields) {
            out += " " + sort(field, numbering);
        }

        out += ")";
    }

    return out + ")";
}

std::string Compiler::KernelStatement::function_line(Proof::function_id_t id, const Numbering &numbering, Sharing *sharing) const
{
    const Proof::Function &function = _store->function(id);
    Scope scope;
    std::string params;

    for (size_t i = 0; i < function.params.size(); i++) {
        scope.emplace(function.params[i], i);
        params += fmt::format("{}({} {})", i == 0 ? "" : " ", i, sort(_store->at(function.params[i]).sort, numbering));
    }

    // a target is part of the specification by its signature alone
    // one nobody knows was defined as such. no reader takes `undefined`, so a statement naming a function
    // read only in part is no statement
    std::string body = function.defined ? "opaque" : "undefined";

    if (numbering.stop_at.contains(id)) {
        body = "target";
    }
    else if (function.body != Proof::k_no_term) {
        body = term(function.body, scope, numbering, sharing);
    }

    return fmt::format("(fn {} ({}) {} {})", quoted(function.name), params, sort(function.result, numbering), body);
}

std::string Compiler::KernelStatement::hint(
    const Compiler::KernelHint &hint,
    const Scope &scope,
    const Numbering &numbering,
    Sharing *sharing
) const
{
    const auto terms = [&]() {
        std::string out;

        for (size_t i = 0; i < hint.terms.size(); i++) {
            out += (i == 0 ? "" : " ") + term(hint.terms[i], scope, numbering, sharing);
        }

        return out;
    };

    const auto next = [&](size_t index) {
        return index < hint.next.size() ? this->hint(hint.next[index], scope, numbering, sharing) : std::string("done");
    };

    switch (hint.kind) {
        case KernelHint::Kind::t_done:
            return "done";

        case KernelHint::Kind::t_use: {
            if (hint.assumption.has_value()) {
                return fmt::format("(assumed {} ({}) {})", *hint.assumption, terms(), next(0));
            }

            // axioms first, then laws, as the statement lists them
            size_t index = k_unscoped;

            for (size_t i = 0; i < _laws.size(); i++) {
                if (_laws[i].decl == hint.law) {
                    index = _axioms.size() + position_of(i);
                }
            }

            for (size_t i = 0; i < _axioms.size(); i++) {
                if (_axioms[i].decl == hint.law) {
                    index = i;
                }
            }

            // a generic law at a type: its instance line, numbered after every law line
            if (index == k_unscoped && !_laws.empty()) {
                size_t written = 0;

                for (const KernelInstance &instance : _instances) {
                    if (instance.generic >= _laws.size()) {
                        continue;
                    }

                    if (instance.stated == hint.law) {
                        index = _axioms.size() + position_of(_laws.size() - 1) + 1 + written;
                        break;
                    }

                    written++;
                }
            }

            return fmt::format("(use {} ({}) {})", index, terms(), next(0));
        }

        case KernelHint::Kind::t_self:
            return fmt::format("(self ({}) {})", terms(), next(0));

        case KernelHint::Kind::t_assert:
            return fmt::format("(assert {} {})", terms(), next(0));

        case KernelHint::Kind::t_induct:
            return fmt::format("(induct {} {})", terms(), next(0));

        case KernelHint::Kind::t_if:
            return fmt::format("(if {} {} {})", terms(), next(0), next(1));

        case KernelHint::Kind::t_match: {
            std::string arms;

            for (size_t i = 0; i < hint.next.size(); i++) {
                arms += " (arm " + next(i) + ")";
            }

            return fmt::format("(match {}{})", terms(), arms);
        }
    }

    return "done";
}

std::string Compiler::KernelStatement::definitions(const Numbering &numbering, bool identified) const
{
    std::string out;

    for (Proof::datatype_id_t id : numbering.datatypes) {
        out += datatype_line(id, numbering) + "\n";
    }

    for (Proof::function_id_t id : numbering.functions) {
        out += identified
            ? identified_function(id, numbering)
            : shared_line([&](Sharing *sharing) { return function_line(id, numbering, sharing); }) + "\n";
    }

    return out;
}

void Compiler::KernelStatement::add_certificate(size_t position, const std::string &proof)
{
    _extras.push_back(fmt::format("(certificate {} {})\n", position, proof));
}

void Compiler::KernelStatement::add_cached(size_t index, const std::string &proof)
{
    _extras.push_back(fmt::format("(cached {} {})\n", index, proof));
}

void Compiler::KernelStatement::add_refute(size_t position, const std::string &values)
{
    _extras.push_back(fmt::format("(refute {} {})\n", position, values));
}

void Compiler::KernelStatement::add_witness(size_t position, const std::string &values)
{
    _extras.push_back(fmt::format("(witness {} {})\n", position, values));
}

void Compiler::KernelStatement::add_cached_lemma(size_t lemma, const std::string &proof)
{
    _extras.push_back(fmt::format("(cached-lemma {} {})\n", lemma, proof));
}

void Compiler::KernelStatement::add_unproven_lemma(size_t lemma, const std::string &hash)
{
    _extras.push_back(hash.empty() ? fmt::format("(unproven-lemma {})\n", lemma) : fmt::format("(unproven-lemma {} {})\n", lemma, hash));
}

void Compiler::KernelStatement::add_cached_scoped_lemma(size_t lemma, size_t law, const std::string &proof)
{
    _extras.push_back(fmt::format("(cached-scoped-lemma {} {} {})\n", lemma, law, proof));
}

void Compiler::KernelStatement::add_unproven_scoped_lemma(size_t lemma, size_t law, const std::string &hash)
{
    _extras.push_back(fmt::format("(unproven-scoped-lemma {} {} {})\n", lemma, law, hash));
}

void Compiler::KernelStatement::add_exhausted(size_t index, const std::string &hash)
{
    _extras.push_back(fmt::format("(exhausted {} {})\n", index, hash));
}

void Compiler::KernelStatement::add_aside(const std::string &hash, const std::string &proof)
{
    _extras.push_back(proof.empty() ? fmt::format("(aside {})\n", hash) : fmt::format("(aside {} {})\n", hash, proof));
}

void Compiler::KernelStatement::add_cached_fits(size_t index, const std::string &proof)
{
    _extras.push_back(fmt::format("(cached-fits {} {})\n", index, proof));
}

void Compiler::KernelStatement::add_cached_bounded(size_t index, const std::string &proof)
{
    _extras.push_back(fmt::format("(cached-bounded {} {})\n", index, proof));
}

void Compiler::KernelStatement::add_vacuous(size_t position)
{
    _extras.push_back(fmt::format("(vacuous {})\n", position));
}

bool Compiler::KernelStatement::renders(term_id_t id, const Scope &scope, const Numbering &numbering) const
{
    std::map<term_id_t, bool> known;
    return renders(id, scope, numbering, known);
}

bool Compiler::KernelStatement::renders(
    term_id_t id,
    const Scope &scope,
    const Numbering &numbering,
    std::map<term_id_t, bool> &known
) const
{
    if (const auto seen = known.find(id); seen != known.end()) {
        return seen->second;
    }

    const Proof::Term &node = _store->at(id);
    bool answer = true;

    if (node.kind == TermKind::t_var && !scope.contains(id)) {
        answer = false;
    }
    else if (node.kind == TermKind::t_app && !_store->function(static_cast<Proof::function_id_t>(node.value)).stops
        && !numbering.function_index.contains(static_cast<Proof::function_id_t>(node.value))) {
        answer = false;
    }
    else if (node.sort.is_data() && !numbering.datatype_index.contains(node.sort.datatype)) {
        answer = false;
    }
    else {
        answer = std::all_of(node.args.begin(), node.args.end(), [&](term_id_t part) {
            return renders(part, scope, numbering, known);
        });
    }

    known.emplace(id, answer);
    return answer;
}

size_t Compiler::KernelStatement::written_size(term_id_t id, size_t cap, std::map<term_id_t, size_t> &known) const
{
    if (const auto seen = known.find(id); seen != known.end()) {
        return seen->second;
    }

    size_t total = 1;

    for (term_id_t part : _store->at(id).args) {
        total = std::min(cap, total + written_size(part, cap, known));
    }

    known.emplace(id, total);
    return total;
}

bool Compiler::KernelStatement::writes_out(const std::vector<Proof::term_id_t> &terms) const
{
    std::map<term_id_t, size_t> known;
    size_t total = 0;

    for (term_id_t term : terms) {
        if (term != Proof::k_no_term) {
            total += written_size(term, k_longest_identified + 1, known);
        }

        if (total > k_longest_identified) {
            return false;
        }
    }

    return true;
}

std::string Compiler::KernelStatement::identified_law(
    const char *kind,
    const std::string &name,
    const AST::LawTerms &terms,
    const std::vector<const AST::LawTerms *> &assumed,
    const Numbering &numbering
) const
{
    std::vector<term_id_t> written;

    const auto add = [&](const AST::LawTerms &part) {
        written.insert(written.end(), part.premises.begin(), part.premises.end());
        written.push_back(part.claim);
    };

    add(terms);

    for (const AST::LawTerms *part : assumed) {
        add(*part);
    }

    const auto line = [&](Sharing *sharing) {
        return law_line(kind, name, terms, numbering, sharing) + assumed_text(assumed, numbering, sharing) + ")";
    };

    return (writes_out(written) ? line(nullptr) : shared_line(line)) + "\n";
}

std::string Compiler::KernelStatement::identified_function(Proof::function_id_t id, const Numbering &numbering) const
{
    const auto line = [&](Sharing *sharing) {
        return function_line(id, numbering, sharing);
    };

    const bool whole = numbering.stop_at.contains(id) || writes_out({ _store->function(id).body });

    return (whole ? line(nullptr) : shared_line(line)) + "\n";
}

std::string Compiler::KernelStatement::extras_text() const
{
    std::string out;

    for (const std::string &line : _extras) {
        out += line;
    }

    return out;
}

void Compiler::KernelStatement::add_domain(Proof::function_id_t function, std::vector<Proof::term_id_t> premises)
{
    _domains.push_back(Domain { function, std::move(premises) });
}

void Compiler::KernelStatement::add_sequence(Sequence sequence)
{
    _sequences.push_back(std::move(sequence));
}

void Compiler::KernelStatement::add_loop_lemma(
    Proof::function_id_t function,
    std::vector<Proof::term_id_t> premises,
    Proof::term_id_t claim,
    std::vector<Proof::term_id_t> measures,
    std::optional<size_t> before,
    std::vector<size_t> blind,
    std::vector<std::pair<std::vector<Proof::term_id_t>, Proof::term_id_t>> stages
)
{
    _loop_lemmas.push_back(LoopLemma {
        function, std::move(premises), claim, std::move(measures), before, std::move(blind), std::move(stages)
    });
}

Compiler::KernelStatement::Rendered Compiler::KernelStatement::render() const
{
    Rendered rendered;
    Numbering numbering;

    for (const Axiom &axiom : _axioms) {
        reach_terms(*axiom.terms, numbering);
    }

    for (const KernelLaw &law : _laws) {
        reach_terms(*law.terms, numbering);
        reach_hint(law.hint, numbering);

        for (const AST::LawTerms *assumed : law.assumed) {
            reach_terms(*assumed, numbering);
        }
    }

    for (const KernelInstance &instance : _instances) {
        reach_terms(*instance.terms, numbering);
        reach_function(instance.at_carriers, numbering);
        reach_function(instance.at_type, numbering);

        for (const KernelHandedSort &sort : instance.handed) {
            reach_sort(sort.sort, numbering);

            for (term_id_t premise : sort.premises) {
                reach_term(premise, numbering);
            }
        }

        for (const auto &[datatype, sort] : instance.carriers) {
            reach_sort(Proof::Sort::data(datatype), numbering);
            reach_sort(sort, numbering);
        }
    }

    // a loop's lemma speaks of what its function's body reaches already, so this numbers nothing new
    for (const LoopLemma &lemma : _loop_lemmas) {
        if (!numbering.function_index.contains(lemma.function)) {
            continue;
        }

        for (term_id_t premise : lemma.premises) {
            reach_term(premise, numbering);
        }

        reach_term(lemma.claim, numbering);

        for (term_id_t measure : lemma.measures) {
            reach_term(measure, numbering);
        }

        for (const auto &[premises, claim] : lemma.stages) {
            for (term_id_t premise : premises) {
                reach_term(premise, numbering);
            }

            reach_term(claim, numbering);
        }
    }

    // the theory's facts about one of a sequence's functions may speak of the others
    std::vector<const Sequence *> sequences;

    for (const Sequence &sequence : _sequences) {
        const bool reached = std::any_of(sequence.roles.begin(), sequence.roles.end(), [&](const auto &role) {
            return numbering.function_index.contains(role.second);
        });

        if (reached) {
            for (const auto &role : sequence.roles) {
                reach_function(role.second, numbering);
            }

            sequences.push_back(&sequence);
        }
    }

    rendered.head = fmt::format("({})\n", k_core_semantics) + definitions(numbering, false);

    for (Proof::function_id_t function : numbering.functions) {
        rendered.functions.push_back(_store->function(function).name);
    }

    rendered.function_ids = numbering.functions;
    rendered.datatype_ids = numbering.datatypes;

    for (const Sequence *sequence : sequences) {
        std::string roles;

        for (const auto &[role, function] : sequence->roles) {
            roles += fmt::format(" ({} {})", role, numbering.function_index.at(function));
        }

        rendered.head += fmt::format(
            "(sequence ({} {} {}{}))\n",
            numbering.datatype_index.at(sequence->datatype), sort(sequence->element, numbering), sequence->length.bits, roles
        );
    }

    for (const Axiom &axiom : _axioms) {
        rendered.head += shared_line([&](Sharing *sharing) {
            return law_line("axiom", axiom.name, *axiom.terms, numbering, sharing) + ")";
        }) + "\n";
    }

    std::vector<std::string> &lines = rendered.laws;

    // the line each law's lines start at, a lemma placed before it being proven ahead of them
    std::vector<size_t> first_line;

    for (const KernelLaw &law : _laws) {
        first_line.push_back(lines.size());
        Scope scope;
        std::string params;

        for (size_t i = 0; i < law.terms->parameters.size(); i++) {
            scope.emplace(law.terms->parameters[i], i);
            params += fmt::format(
                "{}({} {})",
                i == 0 ? "" : " ", i, sort(_store->at(law.terms->parameters[i]).sort, numbering)
            );
        }

        // each premise defined where the ones before it hold: `p == p` has a value exactly where p does.
        // one saying only where the law's subject answers owes nothing, a line holding in its place
        const size_t answered_from = law.terms->premises.size() - std::min(law.terms->answered, law.terms->premises.size());

        for (size_t k = 0; k < law.terms->premises.size(); k++) {
            if (k >= answered_from) {
                const std::string name = quoted(fmt::format("{}$answers${}", law.name, k));
                lines.push_back(fmt::format("(law {} ({}) () true done)\n", name, params));
                continue;
            }

            lines.push_back(shared_line([&](Sharing *sharing) {
                std::string given;

                for (size_t i = 0; i < k; i++) {
                    given += (i == 0 ? "" : " ") + term(law.terms->premises[i], scope, numbering, sharing);
                }

                const std::string premise = term(law.terms->premises[k], scope, numbering, sharing);

                return fmt::format(
                    "(law {} ({}) ({}) (o eq b b {} {}) done)",
                    quoted(fmt::format("{}$defined${}", law.name, k)), params, given, premise, premise
                );
            }) + "\n");
        }

        lines.push_back(shared_line([&](Sharing *sharing) {
            return law_line("law", law.name, *law.terms, numbering, sharing)
                + " " + hint(law.hint, scope, numbering, sharing) + assumed_text(law.assumed, numbering, sharing) + ")";
        }) + "\n");

        // a contract is read at the calls of its one target, which has a number wherever the law reaches it
        if (law.contract.has_value() && law.targets.size() == 1 && numbering.function_index.contains(*law.targets.begin())) {
            rendered.contracts += fmt::format(
                "(contract {} {} {}{})\n",
                lines.size() - 1, numbering.function_index.at(*law.targets.begin()), *law.contract,
                law.open_contract ? " open" : ""
            );
        }

        // what the target's answer is handed with, each part that has a reading here
        if (law.contract.has_value() && law.handed.has_value() && law.targets.size() == 1
            && numbering.function_index.contains(*law.targets.begin())) {
            Scope over;

            for (size_t i = 0; i < law.handed->parameters.size(); i++) {
                over.emplace(law.handed->parameters[i], i);
            }

            // a premise left out makes the lemma claim more, never something false
            rendered.contracts += shared_line([&](Sharing *sharing) {
                const auto listed = [&](const std::vector<term_id_t> &terms) {
                    std::string out;

                    for (term_id_t holds : terms) {
                        if (renders(holds, over, numbering)) {
                            out += (out.empty() ? "" : " ") + term(holds, over, numbering, sharing);
                        }
                    }

                    return out;
                };

                return fmt::format(
                    "(handed {} ({}) ({}) ({}))",
                    lines.size() - 1, listed(law.handed->premises), listed(law.handed->handed), listed(law.handed->fitting)
                );
            }) + "\n";
        }

        // what the target answers is handed wherever the bound this law puts on its length lies below half
        if (law.contract.has_value() && law.bounded.has_value() && law.targets.size() == 1
            && numbering.function_index.contains(*law.targets.begin())) {
            // written only with every premise: the bound left out, the lemma would not hold
            const bool whole = std::all_of(law.bounded->premises.begin(), law.bounded->premises.end(), [&](term_id_t holds) {
                return renders(holds, scope, numbering);
            });

            if (whole) {
                rendered.contracts += shared_line([&](Sharing *sharing) {
                    const auto listed = [&](const std::vector<term_id_t> &terms) {
                        std::string out;

                        for (term_id_t holds : terms) {
                            if (renders(holds, scope, numbering)) {
                                out += (out.empty() ? "" : " ") + term(holds, scope, numbering, sharing);
                            }
                        }

                        return out;
                    };

                    return fmt::format(
                        "(bounded {} ({}) ({}))",
                        lines.size() - 1, listed(law.bounded->premises), listed(law.bounded->handed)
                    );
                }) + "\n";
            }
        }

        if (!law.blind.empty()) {
            std::string blind;

            for (size_t component : law.blind) {
                blind += (blind.empty() ? "" : " ") + std::to_string(component);
            }

            for (size_t line = lines.size() - law.terms->premises.size() - 1; line < lines.size(); line++) {
                rendered.contracts += fmt::format("(component {} ({}))\n", line, blind);
            }
        }

        // a condition that reaches what the statement does not stands in as one always shown, and so
        // does one too large to put in words: over a value the law computes, every read of it is written
        std::map<term_id_t, size_t> sizes;

        for (size_t line = 0; line < law.conditions.size(); line++) {
            const size_t position = lines.size() - law.terms->premises.size() - 1 + line;

            rendered.explains += shared_line([&](Sharing *sharing) {
                std::string conditions;
                size_t budget = k_longest_explained;

                for (term_id_t condition : law.conditions[line]) {
                    const size_t size = written_size(condition, k_longest_explained, sizes);
                    const bool worded = size < budget && renders(condition, scope, numbering);
                    budget -= worded ? size : 0;
                    conditions += (conditions.empty() ? "" : " ")
                        + (worded ? term(condition, scope, numbering, sharing) : std::string("true"));
                }

                return fmt::format("(explain {} ({}))", position, conditions);
            }) + "\n";
        }
    }

    // each generic law read at a type, beside the law line it reads: the generic law's own, after its premises'
    for (size_t k = 0; k < _instances.size(); k++) {
        const KernelInstance &instance = _instances[k];

        if (instance.generic >= _laws.size()) {
            continue;
        }

        const size_t line = first_line[instance.generic] + _laws[instance.generic].terms->premises.size();
        Scope scope;
        std::string params;

        for (size_t i = 0; i < instance.terms->parameters.size(); i++) {
            scope.emplace(instance.terms->parameters[i], i);
            params += fmt::format("{}({} {})", i == 0 ? "" : " ", i, sort(_store->at(instance.terms->parameters[i]).sort, numbering));
        }

        std::string carriers;

        for (const auto &[datatype, stands] : instance.carriers) {
            carriers += fmt::format("{}({} {})", carriers.empty() ? "" : " ", numbering.datatype_index.at(datatype), sort(stands, numbering));
        }

        rendered.instances.push_back(shared_line([&](Sharing *sharing) {
            // each handed sort's premises over a variable of their own, numbered 0
            std::string handed;

            for (const KernelHandedSort &each : instance.handed) {
                Scope own;
                own.emplace(each.value, 0);
                std::string holds;

                for (size_t i = 0; i < each.premises.size(); i++) {
                    holds += (i == 0 ? "" : " ") + term(each.premises[i], own, numbering, sharing);
                }

                handed += fmt::format("{}({} 0 ({}))", handed.empty() ? "" : " ", sort(each.sort, numbering), holds);
            }

            std::string premises;

            for (size_t i = 0; i < instance.terms->premises.size(); i++) {
                premises += (i == 0 ? "" : " ") + term(instance.terms->premises[i], scope, numbering, sharing);
            }

            return fmt::format(
                "(instance {} {} ({}) ({}) {} (map ({}) () (({} {})){}))",
                quoted(instance.name), line, params, premises, term(instance.terms->claim, scope, numbering, sharing), carriers,
                numbering.function_index.at(instance.at_carriers), numbering.function_index.at(instance.at_type),
                handed.empty() ? std::string() : fmt::format(" ({})", handed)
            );
        }) + "\n");

        if (instance.contract.has_value()) {
            rendered.contracts += fmt::format(
                "(instance-contract {} {} {})\n",
                rendered.instances.size() - 1, numbering.function_index.at(instance.at_type), *instance.contract
            );
        }
    }

    // only a function some law reaches has a number
    for (const Domain &domain : _domains) {
        const auto index = numbering.function_index.find(domain.function);

        if (index == numbering.function_index.end()) {
            continue;
        }

        Scope scope;
        const std::vector<term_id_t> &params = _store->function(domain.function).params;

        for (size_t i = 0; i < params.size(); i++) {
            scope.emplace(params[i], i);
        }

        rendered.lemmas.push_back(shared_line([&](Sharing *sharing) {
            std::string premises;

            for (size_t k = 0; k < domain.premises.size(); k++) {
                premises += (k == 0 ? "" : " ") + term(domain.premises[k], scope, numbering, sharing);
            }

            return fmt::format("(domain {} ({}))", index->second, premises);
        }) + "\n");
        rendered.lemma_functions.push_back(index->second);
        rendered.lemma_stages.push_back(std::nullopt);
        rendered.lemma_loops.push_back(std::nullopt);
    }

    for (const LoopLemma &lemma : _loop_lemmas) {
        const auto index = numbering.function_index.find(lemma.function);

        if (index == numbering.function_index.end()) {
            continue;
        }

        Scope scope;
        const std::vector<term_id_t> &params = _store->function(lemma.function).params;

        for (size_t i = 0; i < params.size(); i++) {
            scope.emplace(params[i], i);
        }

        const auto spelled = [&](const std::vector<term_id_t> &terms, Sharing *sharing) {
            std::string out;

            for (size_t k = 0; k < terms.size(); k++) {
                out += (k == 0 ? "" : " ") + term(terms[k], scope, numbering, sharing);
            }

            return out;
        };

        // where it is proven, as the lemma it comes before is
        const auto place = [&]() {
            if (!lemma.before.has_value()) {
                return;
            }

            std::string blind;

            for (size_t component : lemma.blind) {
                blind += (blind.empty() ? "" : " ") + std::to_string(component);
            }

            const size_t line = *lemma.before < first_line.size() ? first_line[*lemma.before] : lines.size();
            rendered.contracts += fmt::format("(lemma-at {} {} ({}))\n", rendered.lemmas.size() - 1, line, blind);
        };

        // the lemma, then where it is not proven its stages and the lemma again with them known
        const auto whole = [&](const char *staged) {
            rendered.lemmas.push_back(shared_line([&](Sharing *sharing) {
                return fmt::format(
                    "(invariant {} ({}) {} ({}){})",
                    index->second,
                    spelled(lemma.premises, sharing),
                    term(lemma.claim, scope, numbering, sharing),
                    spelled(lemma.measures, sharing),
                    staged
                );
            }) + "\n");
            rendered.lemma_functions.push_back(index->second);
            rendered.lemma_stages.push_back(std::nullopt);
            rendered.lemma_loops.push_back(lemma.stages.empty() ? std::nullopt : std::optional(lemma.function));
            place();
        };

        whole("");

        for (size_t k = 0; k < lemma.stages.size(); k++) {
            const auto &[premises, claim] = lemma.stages[k];
            rendered.lemmas.push_back(shared_line([&](Sharing *sharing) {
                return fmt::format(
                    "(stage {} ({}) {})",
                    index->second, spelled(premises, sharing), term(claim, scope, numbering, sharing)
                );
            }) + "\n");
            rendered.lemma_functions.push_back(index->second);
            rendered.lemma_stages.push_back(std::pair(lemma.function, k));
            rendered.lemma_loops.push_back(std::nullopt);
            place();
        }

        if (!lemma.stages.empty()) {
            whole(" staged");
        }
    }

    return rendered;
}

std::string Compiler::KernelStatement::Rendered::text() const
{
    std::string out = head;

    for (const std::string &line : laws) {
        out += line;
    }

    for (const std::string &line : instances) {
        out += line;
    }

    for (const std::string &line : lemmas) {
        out += line;
    }

    return out;
}

std::vector<std::string> Compiler::KernelStatement::lemma_keys(const Rendered &rendered)
{
    // the definitions it is checked against and its own line: a certificate names functions by index
    const std::string definitions = Compiler::blake3_hex(rendered.head);
    std::vector<std::string> keys;

    for (const std::string &line : rendered.lemmas) {
        keys.push_back(Compiler::blake3_hex(fmt::format("{}\n{}", definitions, line)));
    }

    return keys;
}

// what is kept beside each law line, `kind` telling one such file from another
static std::vector<std::string> law_line_keys(const Compiler::KernelStatement::Rendered &rendered, const char *kind)
{
    const std::string definitions = Compiler::blake3_hex(rendered.head);
    std::vector<std::string> keys;

    for (const std::string &line : rendered.laws) {
        keys.push_back(Compiler::blake3_hex(fmt::format("{}\n{}\n{}", kind, definitions, line)));
    }

    return keys;
}

std::vector<std::string> Compiler::KernelStatement::fits_keys(const Rendered &rendered)
{
    return law_line_keys(rendered, "fits");
}

std::vector<std::string> Compiler::KernelStatement::scoped_lemma_keys(const Rendered &rendered)
{
    return law_line_keys(rendered, "scoped");
}

std::vector<std::string> Compiler::KernelStatement::bounded_keys(const Rendered &rendered)
{
    return law_line_keys(rendered, "bounded");
}

std::vector<std::string> Compiler::KernelStatement::unproven_lemma_keys(
    const Rendered &rendered,
    const std::string &checker
)
{
    std::string seen = fmt::format("{}\n{}", checker, rendered.head);
    std::vector<std::string> keys;

    for (const std::string &line : rendered.lemmas) {
        seen += line;
        keys.push_back(Compiler::blake3_hex(seen));
    }

    return keys;
}

std::vector<std::string> Compiler::KernelStatement::certificate_keys(
    const Rendered &rendered,
    const std::vector<std::string> &verifications
) const
{
    const std::vector<size_t> owners = kernel_owners();
    std::vector<std::string> keys;

    for (size_t k = 0; k < rendered.laws.size(); k++) {
        keys.push_back(Compiler::blake3_hex(verifications[owners[k]] + "\n" + rendered.laws[k]));
    }

    return keys;
}

std::string Compiler::KernelStatement::value(Proof::term_id_t id) const
{
    const Proof::Term &node = _store->at(id);

    switch (node.kind) {
        case TermKind::t_bool:
            return node.value != 0 ? "true" : "false";

        case TermKind::t_int:
            return fmt::format("{}", node.value & node.sort.mask());

        case TermKind::t_ctor: {
            std::string out = fmt::format("({}", node.value);

            for (term_id_t field : node.args) {
                out += " " + value(field);
            }

            return out + ")";
        }

        default:
            return "()";
    }
}

size_t Compiler::KernelStatement::position_of(size_t law) const
{
    size_t position = 0;

    for (size_t i = 0; i < law; i++) {
        position += _laws[i].terms->premises.size() + 1;
    }

    return position + _laws[law].terms->premises.size();
}

std::vector<size_t> Compiler::KernelStatement::kernel_owners() const
{
    std::vector<size_t> owners;

    for (size_t i = 0; i < _laws.size(); i++) {
        owners.insert(owners.end(), _laws[i].terms->premises.size() + 1, i);
    }

    return owners;
}

Compiler::KernelStatement::SpecificationParts Compiler::KernelStatement::specification_parts(size_t law) const
{
    const Numbering numbering = numbering_of(law, false);
    SpecificationParts parts;
    std::string definitions;
    std::string targets;

    for (Proof::datatype_id_t id : numbering.datatypes) {
        definitions += datatype_line(id, numbering) + "\n";
    }

    // a target's identity is its name and signature, which its line holds with no body
    for (Proof::function_id_t id : numbering.functions) {
        (numbering.stop_at.contains(id) ? targets : definitions) += identified_function(id, numbering);
    }

    std::string axioms;

    for (size_t axiom : numbering.axioms) {
        axioms += identified_law("axiom", _axioms[axiom].name, *_axioms[axiom].terms, {}, numbering);
    }

    parts.statement = Compiler::blake3_hex(identified_law("law", _laws[law].name, *_laws[law].terms, _laws[law].assumed, numbering));
    parts.definitions = Compiler::blake3_hex(definitions);
    parts.targets = Compiler::blake3_hex(targets);
    parts.axioms = Compiler::blake3_hex(axioms);
    parts.identity = Compiler::blake3_hex(fmt::format(
        "{}\n{}\n{}\n{}\n{}\n",
        k_core_semantics, parts.statement, parts.definitions, parts.targets, parts.axioms
    )
    );

    return parts;
}

std::string Compiler::KernelStatement::verification_identity(size_t law, const std::string &kernel) const
{
    const Numbering numbering = numbering_of(law, true);
    std::string text = fmt::format("{}\n{}\n", k_core_semantics, kernel) + definitions(numbering, true);

    for (size_t axiom : numbering.axioms) {
        text += identified_law("axiom", _axioms[axiom].name, *_axioms[axiom].terms, {}, numbering);
    }

    return Compiler::blake3_hex(text + identified_law("law", _laws[law].name, *_laws[law].terms, _laws[law].assumed, numbering));
}

std::vector<std::string> Compiler::KernelStatement::axioms_of(size_t law) const
{
    std::vector<std::string> names;

    for (size_t axiom : numbering_of(law, false).axioms) {
        names.push_back(_axioms[axiom].name);
    }

    return names;
}

std::set<Proof::function_id_t> Compiler::KernelStatement::reached(size_t law) const
{
    Numbering numbering;
    reach_terms(*_laws[law].terms, numbering);

    return std::set<Proof::function_id_t>(numbering.functions.begin(), numbering.functions.end());
}

std::string Compiler::KernelStatement::closed_term(Proof::term_id_t term) const
{
    Numbering numbering;
    reach_term(term, numbering);

    return this->term(term, {}, numbering);
}
