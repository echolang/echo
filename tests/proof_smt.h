#ifndef TESTS_PROOF_SMT_H
#define TESTS_PROOF_SMT_H

#pragma once

#include <Proof/ProofTerm.h>

#include <map>
#include <set>
#include <string>
#include <vector>

// what a kernel term means, written without the kernel: SMT-LIB over bit-vectors and datatypes, for z3
namespace EchoTests
{
    class SmtEncoder
    {
    public:
        explicit SmtEncoder(const Proof::TermStore &store) :
            _store(&store)
        {};

        // forget what the last query named
        void begin();

        // a name for the term's value
        std::string value(Proof::term_id_t term);

        // a name for "every partial operation on this term's path is defined", as require_defined says
        std::string defined(Proof::term_id_t term);

        // everything named since begin(), then the assertions, as one self-contained query
        std::string query(const std::vector<std::string> &assertions);

        // the query reached a recursive function, where z3 may answer unknown
        bool recursive() const { return _recursive; }

        // one `name = value` per variable of a model z3 printed for the last query
        std::string read_model(const std::string &model) const;

    private:
        typedef std::map<Proof::term_id_t, std::string> Bound;

        std::string expr(Proof::term_id_t term, const Bound *bound);
        std::string def(Proof::term_id_t term, const Bound *bound);
        std::string build_expr(Proof::term_id_t term, const Bound *bound);
        std::string build_def(Proof::term_id_t term, const Bound *bound);

        // a function body with each shared subterm named once by a `let`, its value or where it is defined
        std::string let_body(Proof::term_id_t root, const Bound &params, bool defined);
        std::string sort(const Proof::Sort &sort) const;
        std::string datatypes() const;
        std::string pretty_data(const std::string &value) const;
        void emit_function(Proof::function_id_t function, std::set<Proof::function_id_t> &active, std::string &out);

        const Proof::TermStore *_store;
        std::set<Proof::term_id_t> _vars;
        std::set<Proof::term_id_t> _named;
        std::set<Proof::term_id_t> _named_def;
        std::vector<Proof::function_id_t> _functions;
        std::set<Proof::function_id_t> _emitted;
        std::map<Proof::function_id_t, std::vector<Proof::Sort>> _param_sorts;
        std::string _defs;
        const Bound *_def_names = nullptr;
        bool _recursive = false;
    };

    // one question for z3, and the answer the kernel's claim needs
    struct SmtQuery
    {
        std::string text;
        std::string expected;
        bool recursive = false;
    };

    // z3's version line, empty when z3 is not on PATH
    std::string z3_version();

    // one answer per query, in order: `sat`, `unsat`, `unknown`, or what z3 printed instead
    std::vector<std::string> run_z3(const std::vector<SmtQuery> &queries);

    // the model z3 finds for one query, which it must find satisfiable
    std::string z3_model(const std::string &text);
};

#endif
