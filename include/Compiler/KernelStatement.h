#ifndef KERNELSTATEMENT_H
#define KERNELSTATEMENT_H

#pragma once

#include "Proof/ProofTerm.h"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace AST
{
    class FunctionDeclNode;
    struct LawTerms;
};

namespace Compiler
{
    // the steps a proof body takes, read by the kernel's builder to find a certificate. never trusted:
    // a wrong hint costs the law its proof, never makes a false one
    struct KernelHint
    {
        enum class Kind
        {
            t_done,
            t_use,
            t_self,
            t_assert,
            t_if,
            t_match,

            // an induction on the measure in `terms`, which every later `self` makes smaller
            t_induct
        };

        Kind kind = Kind::t_done;

        // the law a `use` applies, or the position among the law's own assumptions of the one it applies
        const AST::FunctionDeclNode *law = nullptr;
        std::optional<size_t> assumption;
        std::vector<Proof::term_id_t> terms;

        // what follows: one for most steps, two for an `if`, one per constructor for a `match`
        std::vector<KernelHint> next;
    };

    // what a call of a contract's function is handed with, over the function's own parameters: the
    // builder's lemmas that its answer is handed as a law's argument is, or only fits. never trusted
    struct KernelHanded
    {
        std::vector<Proof::term_id_t> parameters;
        std::vector<Proof::term_id_t> premises;
        std::vector<Proof::term_id_t> handed;
        std::vector<Proof::term_id_t> fitting;
    };

    // what a law bounding its target's answer's length says of the answer: handed as a law's argument
    // is, wherever the bound lies below half the address space. over the law's own parameters, never trusted
    struct KernelBounded
    {
        std::vector<Proof::term_id_t> premises;
        std::vector<Proof::term_id_t> handed;
    };

    struct KernelLaw
    {
        std::string name;
        const AST::FunctionDeclNode *decl = nullptr;
        const AST::LawTerms *terms = nullptr;
        KernelHint hint;

        // the functions whose bodies the law verifies, and so the only ones outside its specification
        std::set<Proof::function_id_t> targets;

        // what keeps each of its lines defined, one list per premise and then the claim's: where the
        // kernel stops, it names the first it did not show. never part of the statement
        std::vector<std::vector<Proof::term_id_t>> conditions;

        // the component this law is its target's contract in, once proven. none for a law of no target
        std::optional<size_t> contract;

        // read at a call without keeping the call as it stands: what the target's body gives as well
        bool open_contract = false;

        // of a contract, what its target's answer is handed with
        std::optional<KernelHanded> handed;

        // of a contract bounding its target's answer's length, that the answer is then handed
        std::optional<KernelBounded> bounded;

        // the components whose contracts this law does not read
        std::vector<size_t> blind;

        // the laws of its carriers' constraints it holds under, known to its proof and to no other
        std::vector<const AST::LawTerms *> assumed;
    };

    // a generic law, proven at its carriers, read at one type of the program: the law stated there, each
    // carrier's datatype and the sort standing for it, and the generic law's target beside the instance
    // the stated law is about. the builder finds the rest of the map; the kernel checks it
    struct KernelHandedSort
    {
        Proof::Sort sort;
        Proof::term_id_t value = Proof::k_no_term;
        std::vector<Proof::term_id_t> premises;
    };

    struct KernelInstance
    {
        std::string name;

        // the generic law, by its position among the laws added, and the law at the type a proof applies
        size_t generic = 0;
        const AST::FunctionDeclNode *stated = nullptr;
        const AST::LawTerms *terms = nullptr;
        std::vector<std::pair<Proof::datatype_id_t, Proof::Sort>> carriers;
        Proof::function_id_t at_carriers = 0;
        Proof::function_id_t at_type = 0;

        // what a value of each instance sort is handed with, where it is anything: premises over `value`
        std::vector<KernelHandedSort> handed;

        // the component it is the target's contract in, once taken
        std::optional<size_t> contract;
    };

    // the version of what echo-core text means. a change to Core's semantics changes every identity
    constexpr const char *k_core_semantics = "echo-core 1";

    // **the statement the kernel checks, and its one writer.** what AST::LawTranslator read, as echo-core
    // text: every function and datatype a law reaches, numbered in the order first reached, a projection
    // written as a match, `&&` and `||` as an `if`. two runs over one program write the same bytes
    class KernelStatement
    {
    public:
        explicit KernelStatement(const Proof::TermStore &store) :
            _store(&store)
        {};

        void add_axiom(const std::string &name, const AST::FunctionDeclNode *decl, const AST::LawTerms &terms);
        void add_law(KernelLaw law);
        void add_instance(KernelInstance instance);

        // a partial function the builder is asked to show defined wherever `premises` hold over its
        // parameters. untrusted: the lemma is checked like a law, and one that fails costs a search
        void add_domain(Proof::function_id_t function, std::vector<Proof::term_id_t> premises);

        // a loop's function, and what holds of its value wherever `premises` hold over its parameters,
        // which the builder proves by induction on one of `measures` and then uses at every call
        // untrusted, as a domain is
        // `before` the law it is proven just ahead of, with the contracts proven by then outside the
        // `blind` components; none for one proven ahead of every law
        // `stages`: one round keeping each invariant, premises and claim, proven in order just before it
        void add_loop_lemma(
            Proof::function_id_t function,
            std::vector<Proof::term_id_t> premises,
            Proof::term_id_t claim,
            std::vector<Proof::term_id_t> measures,
            std::optional<size_t> before = std::nullopt,
            std::vector<size_t> blind = {},
            std::vector<std::pair<std::vector<Proof::term_id_t>, Proof::term_id_t>> stages = {}
        );

        // a sequence and the functions minted over it, each by its role in the kernel's sequence theory,
        // which takes every fact about them once they have its bodies. a line names only the functions
        // some law reaches, and reaches the rest of them when it reaches one
        struct Sequence
        {
            Proof::datatype_id_t datatype = 0;
            Proof::Sort element;
            Proof::Sort length;
            std::vector<std::pair<std::string, Proof::function_id_t>> roles;
        };

        void add_sequence(Sequence sequence);

        const std::vector<KernelLaw> &laws() const { return _laws; }

        // the statement in its three parts: what precedes the laws, one line per law, and the domain,
        // model and loop lemma lines after them, in that order: the order the checker proves them in
        struct Rendered
        {
            std::string head;
            std::vector<std::string> laws;
            std::vector<std::string> lemmas;

            // one `(instance ...)` line per generic law read at a type
            std::vector<std::string> instances;

            // the `(explain ...)` lines, read after the statement and not part of it
            std::string explains;

            // the `(contract ...)`, `(component ...)` and `(lemma-at ...)` lines, read after the statement and not part of it
            std::string contracts;

            // each function's name by the kernel's index of it, and the function each lemma line is about
            std::vector<std::string> functions;
            std::vector<size_t> lemma_functions;

            // the loop and the invariant, by its position, each stage line is about, and the loop each line
            // of a staged loop's own lemma is about; none for any other line
            std::vector<std::optional<std::pair<Proof::function_id_t, size_t>>> lemma_stages;
            std::vector<std::optional<Proof::function_id_t>> lemma_loops;

            // what each of the kernel's function and datatype indices stands for, to read its terms back
            std::vector<Proof::function_id_t> function_ids;
            std::vector<Proof::datatype_id_t> datatype_ids;

            std::string text() const;
        };

        // laws in the order added. a law with premises is preceded by one obligation per premise,
        // that it is defined where the ones before it hold
        Rendered render() const;

        std::string text() const { return render().text(); }

        // the hash a certificate for each lemma line is cached under, by the line's position: what
        // the definitions it is checked against are part of
        static std::vector<std::string> lemma_keys(const Rendered &rendered);

        // the hash a search the checker ran out of for each lemma line is recorded under: the checker,
        // the definitions, and every lemma line up to it, the ones before being what it may use
        static std::vector<std::string> unproven_lemma_keys(const Rendered &rendered, const std::string &checker);

        // the hash a certificate for each law line is cached under: what its owner's verification
        // identity covers, and the line itself, hint included
        std::vector<std::string> certificate_keys(const Rendered &rendered, const std::vector<std::string> &verifications) const;

        // a ground value as the kernel reads one in a `refute` or `witness` line
        std::string value(Proof::term_id_t term) const;

        // which added law each law of `text()` belongs to: a law is proven when all of its are
        std::vector<size_t> kernel_owners() const;

        // where a law's own line is among the laws of `text()`
        size_t position_of(size_t law) const;

        // what a law means, in the four parts a change is reported by. each a BLAKE3 hash, in hex
        struct SpecificationParts
        {
            // the law's parameters, premises and claim
            std::string statement;

            // every definition it reaches, a target's body excepted
            std::string definitions;

            // each target's name and signature
            std::string targets;

            // the axioms about what it reaches
            std::string axioms;

            // all four, and the semantics version
            std::string identity;
        };

        SpecificationParts specification_parts(size_t law) const;

        // the same with every body, the targets' and what they call included
        std::string verification_identity(size_t law, const std::string &kernel) const;

        // the axioms a law's specification includes
        std::vector<std::string> axioms_of(size_t law) const;

        // every function a law's statement reaches, through every body
        std::set<Proof::function_id_t> reached(size_t law) const;

        // a closed term that calls nothing, as an `(eval ...)` line reads it
        std::string closed_term(Proof::term_id_t term) const;

        // extra lines the kernel reads after the statement: offered certificates, cached ones,
        // a search's counterexample or witness. not part of the specification
        void add_certificate(size_t position, const std::string &proof);
        void add_cached(size_t index, const std::string &proof);
        void add_refute(size_t position, const std::string &values);
        void add_witness(size_t position, const std::string &values);
        // asks whether the premises of the law at `position` never all hold
        void add_vacuous(size_t position);
        void add_cached_lemma(size_t lemma, const std::string &proof);
        // the lemma at `lemma` found nothing before, on what `hash` names: on none, whatever it searches with
        void add_unproven_lemma(size_t lemma, const std::string &hash = "");

        // the same for the lemma at `lemma` searched under the assumptions of the law line `law`
        void add_cached_scoped_lemma(size_t lemma, size_t law, const std::string &proof);
        void add_unproven_scoped_lemma(size_t lemma, size_t law, const std::string &hash);

        // the law at `index` ran to the end of its counts before, on what `hash` names
        void add_exhausted(size_t index, const std::string &hash);

        // what a run before found of a search for a fact no line asks for: a certificate, or nothing when empty
        void add_aside(const std::string &hash, const std::string &proof);

        // the certificate a run before took that what the contract at `index` is about answers fits
        void add_cached_fits(size_t index, const std::string &proof);

        // the certificate a run before took that what the contract at `index` bounds is handed
        void add_cached_bounded(size_t index, const std::string &proof);

        // the hash that certificate is cached under, by the contract's law line
        static std::vector<std::string> fits_keys(const Rendered &rendered);
        static std::vector<std::string> bounded_keys(const Rendered &rendered);

        // the hash the lemmas searched under each law line's assumptions are cached under, by that line
        static std::vector<std::string> scoped_lemma_keys(const Rendered &rendered);
        std::string extras_text() const;

    private:
        struct Axiom
        {
            std::string name;
            const AST::FunctionDeclNode *decl;
            const AST::LawTerms *terms;
        };

        // the kernel's index of each function and datatype in one rendering, in first-reached order
        struct Numbering
        {
            std::map<Proof::function_id_t, size_t> function_index;
            std::map<Proof::datatype_id_t, size_t> datatype_index;
            std::vector<Proof::function_id_t> functions;
            std::vector<Proof::datatype_id_t> datatypes;
            std::vector<size_t> axioms;

            // a target's body is not read, so what it alone calls is not reached
            std::set<Proof::function_id_t> stop_at;

            // the terms already walked: one shared by many places is reached once
            std::set<Proof::term_id_t> reached;
        };

        // each variable's number in one binding list. told apart by number and never by address, which a
        // later one of the same block may be given again
        struct Scope : std::map<Proof::term_id_t, size_t>
        {
            const size_t id;

            Scope();
            Scope(const Scope &) = delete;
            Scope &operator=(const Scope &) = delete;
        };

        void reach_sort(const Proof::Sort &sort, Numbering &numbering) const;
        void reach_term(Proof::term_id_t term, Numbering &numbering) const;
        void reach_function(Proof::function_id_t id, Numbering &numbering) const;
        void reach_hint(const KernelHint &hint, Numbering &numbering) const;
        void reach_terms(const AST::LawTerms &terms, Numbering &numbering) const;

        // does every variable, function and datatype of `term` have a number here
        bool renders(Proof::term_id_t term, const Scope &scope, const Numbering &numbering) const;
        bool renders(Proof::term_id_t term, const Scope &scope, const Numbering &numbering, std::map<Proof::term_id_t, bool> &known) const;

        // how many terms `term` is written out as, a shared one at each of its places, at most `cap`
        size_t written_size(Proof::term_id_t term, size_t cap, std::map<Proof::term_id_t, size_t> &known) const;

        struct Domain
        {
            Proof::function_id_t function;
            std::vector<Proof::term_id_t> premises;
        };

        struct LoopLemma
        {
            Proof::function_id_t function;
            std::vector<Proof::term_id_t> premises;
            Proof::term_id_t claim;
            std::vector<Proof::term_id_t> measures;
            std::optional<size_t> before;
            std::vector<size_t> blind;
            std::vector<std::pair<std::vector<Proof::term_id_t>, Proof::term_id_t>> stages;
        };

        // a law's numbering, with the axioms about what it reaches
        Numbering numbering_of(size_t law, bool bodies) const;

        // one line's values met more than once, each written once as a `(@ k)` definition. the line
        // is made twice: a first walk counts each term's places, the second writes. what a line states
        // is its expansion, so the identities are hashed over lines made without one wherever that fits
        struct Sharing
        {
            bool counting = true;
            // the scope the shared values are read in, 0 before the first
            size_t scope = 0;
            std::map<Proof::term_id_t, size_t> uses;
            std::map<Proof::term_id_t, size_t> index;
            std::vector<std::string> definitions;
        };

        // the line `make` writes, its shared values defined ahead of it
        static std::string shared_line(const std::function<std::string(Sharing *)> &make);

        std::string sort(const Proof::Sort &sort, const Numbering &numbering) const;
        std::string term(Proof::term_id_t term, const Scope &scope, const Numbering &numbering, Sharing *sharing = nullptr) const;
        std::string term_node(Proof::term_id_t term, const Scope &scope, const Numbering &numbering, Sharing *sharing) const;
        std::string law_line(
            const char *kind,
            const std::string &name,
            const AST::LawTerms &terms,
            const Numbering &numbering,
            Sharing *sharing = nullptr
        ) const;
        // ` (assume (PARAMS PREMISES CLAIM)...)` after a law's hint, or nothing for a law with none
        std::string assumed_text(
            const std::vector<const AST::LawTerms *> &assumed,
            const Numbering &numbering,
            Sharing *sharing = nullptr
        ) const;

        // the lines an identity is hashed over: each value written out wherever it stands, short of a line that
        // would be too long for it, whose shared values are written once
        std::string identified_law(
            const char *kind,
            const std::string &name,
            const AST::LawTerms &terms,
            const std::vector<const AST::LawTerms *> &assumed,
            const Numbering &numbering
        ) const;
        std::string identified_function(Proof::function_id_t id, const Numbering &numbering) const;
        bool writes_out(const std::vector<Proof::term_id_t> &terms) const;
        std::string datatype_line(Proof::datatype_id_t id, const Numbering &numbering) const;
        std::string function_line(Proof::function_id_t id, const Numbering &numbering, Sharing *sharing = nullptr) const;
        std::string hint(const KernelHint &hint, const Scope &scope, const Numbering &numbering, Sharing *sharing = nullptr) const;
        std::string quoted(const std::string &text) const;

        // the definitions a numbering reached, as lines, as an identity is hashed over them when `identified`
        std::string definitions(const Numbering &numbering, bool identified) const;

        const Proof::TermStore *_store;
        std::vector<Axiom> _axioms;
        std::vector<KernelLaw> _laws;
        std::vector<KernelInstance> _instances;
        std::vector<Domain> _domains;
        std::vector<Sequence> _sequences;
        std::vector<LoopLemma> _loop_lemmas;
        std::vector<std::string> _extras;
    };
};

#endif
