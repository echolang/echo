#ifndef KERNELSTATEMENT_H
#define KERNELSTATEMENT_H

#pragma once

#include "Proof/ProofTerm.h"

#include <cstddef>
#include <map>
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

        // the law a `use` applies
        const AST::FunctionDeclNode *law = nullptr;
        std::vector<Proof::term_id_t> terms;

        // what follows: one for most steps, two for an `if`, one per constructor for a `match`
        std::vector<KernelHint> next;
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

        // a partial function the builder is asked to show defined wherever `premises` hold over its
        // parameters. untrusted: the lemma is checked like a law, and one that fails costs a search
        void add_domain(Proof::function_id_t function, std::vector<Proof::term_id_t> premises);

        // a loop's function, and what holds of its value wherever `premises` hold over its parameters,
        // which the builder proves by induction on one of `measures` and then uses at every call
        // untrusted, as a domain is
        void add_loop_lemma(
            Proof::function_id_t function,
            std::vector<Proof::term_id_t> premises,
            Proof::term_id_t claim,
            std::vector<Proof::term_id_t> measures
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

            // the `(explain ...)` lines, read after the statement and not part of it
            std::string explains;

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
        void add_unproven_lemma(size_t lemma);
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
        };

        typedef std::map<Proof::term_id_t, size_t> Scope;

        void reach_sort(const Proof::Sort &sort, Numbering &numbering) const;
        void reach_term(Proof::term_id_t term, Numbering &numbering) const;
        void reach_function(Proof::function_id_t id, Numbering &numbering) const;
        void reach_hint(const KernelHint &hint, Numbering &numbering) const;
        void reach_terms(const AST::LawTerms &terms, Numbering &numbering) const;

        // does every variable, function and datatype of `term` have a number here
        bool renders(Proof::term_id_t term, const Scope &scope, const Numbering &numbering) const;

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
        };

        // a law's numbering, with the axioms about what it reaches
        Numbering numbering_of(size_t law, bool bodies) const;

        std::string sort(const Proof::Sort &sort, const Numbering &numbering) const;
        std::string term(Proof::term_id_t term, const Scope &scope, const Numbering &numbering) const;
        std::string law_line(const char *kind, const std::string &name, const AST::LawTerms &terms, const Numbering &numbering) const;
        std::string datatype_line(Proof::datatype_id_t id, const Numbering &numbering) const;
        std::string function_line(Proof::function_id_t id, const Numbering &numbering) const;
        std::string hint(const KernelHint &hint, const Scope &scope, const Numbering &numbering) const;
        std::string quoted(const std::string &text) const;

        // the definitions a numbering reached, as lines
        std::string definitions(const Numbering &numbering) const;

        const Proof::TermStore *_store;
        std::vector<Axiom> _axioms;
        std::vector<KernelLaw> _laws;
        std::vector<Domain> _domains;
        std::vector<Sequence> _sequences;
        std::vector<LoopLemma> _loop_lemmas;
        std::vector<std::string> _extras;
    };
};

#endif
