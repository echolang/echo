#ifndef PROOFTERM_H
#define PROOFTERM_H

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Proof
{
    typedef uint32_t term_id_t;
    typedef uint32_t function_id_t;
    typedef uint32_t datatype_id_t;

    constexpr term_id_t k_no_term = UINT32_MAX;
    constexpr uint32_t k_no_structural = UINT32_MAX;

    enum class SortKind
    {
        t_bool,
        t_int,
        t_data
    };

    // what a term ranges over. an integer is its width and signedness, a datatype its table index
    struct Sort
    {
        SortKind kind = SortKind::t_bool;
        uint8_t bits = 0;
        bool is_signed = false;
        datatype_id_t datatype = 0;

        static Sort boolean() { return Sort {}; }
        static Sort integer(uint8_t bits, bool is_signed) { return Sort { SortKind::t_int, bits, is_signed, 0 }; }
        static Sort data(datatype_id_t datatype) { return Sort { SortKind::t_data, 0, false, datatype }; }

        bool operator==(const Sort &other) const {
            return kind == other.kind && bits == other.bits && is_signed == other.is_signed
                && datatype == other.datatype;
        }

        bool is_bool() const { return kind == SortKind::t_bool; }
        bool is_int() const { return kind == SortKind::t_int; }
        bool is_data() const { return kind == SortKind::t_data; }

        // the bits a value of this integer sort keeps
        uint64_t mask() const { return bits >= 64 ? ~uint64_t(0) : ((uint64_t(1) << bits) - 1); }

        // a value's bits read as two's complement at this width
        int64_t as_signed(uint64_t value) const {
            if (bits >= 64) {
                return static_cast<int64_t>(value);
            }

            const uint64_t sign = uint64_t(1) << (bits - 1);

            return (value & sign) != 0 ? static_cast<int64_t>(value | ~mask()) : static_cast<int64_t>(value);
        }

        // `a < b` for two constants of this sort, by its signedness
        bool less(uint64_t a, uint64_t b) const { return is_signed ? as_signed(a) < as_signed(b) : a < b; }
    };

    struct Constructor
    {
        std::string name;
        std::vector<Sort> fields;
        std::vector<std::string> field_names;
    };

    // a free datatype: an enum is its cases, a struct is one constructor
    struct Datatype
    {
        std::string name;
        std::vector<Constructor> constructors;
    };

    enum class Op
    {
        t_add,
        t_sub,
        t_mul,
        t_neg,
        t_bit_and,
        t_bit_or,
        t_bit_xor,
        t_bit_not,

        // defined only for some operands. the translator owes an obligation for each, so the kernel
        // folds a defined constant and leaves an undefined one unfolded
        t_div,
        t_rem,
        t_shl,
        t_shr,

        t_cast,
        t_eq,
        t_lt,
        t_le,
        t_not,
        t_and,
        t_or
    };

    enum class TermKind
    {
        t_var,
        t_int,
        t_bool,
        t_ctor,
        t_proj,
        t_app,
        t_match,
        t_ite,
        t_op
    };

    // `value` is the variable, the constant, the constructor, the field, the function or the Op,
    // by kind. `aux` is a projection's constructor
    struct Term
    {
        TermKind kind = TermKind::t_bool;
        Sort sort;
        uint64_t value = 0;
        uint32_t aux = 0;
        std::vector<term_id_t> args;

        bool operator==(const Term &other) const {
            return kind == other.kind && sort == other.sort && value == other.value
                && aux == other.aux && args == other.args;
        }

        bool is_op(Op op) const { return kind == TermKind::t_op && static_cast<Op>(value) == op; }
    };

    struct TermHash
    {
        size_t operator()(const Term &term) const {
            size_t h = std::hash<uint8_t>{}(static_cast<uint8_t>(term.kind));
            const auto mix = [&](size_t piece) {
                h ^= piece + 0x9e3779b9 + (h << 6) + (h >> 2);
            };

            mix(std::hash<uint8_t>{}(static_cast<uint8_t>(term.sort.kind)));
            mix(std::hash<uint8_t>{}(term.sort.bits));
            mix(std::hash<uint8_t>{}(term.sort.is_signed ? 1 : 0));
            mix(std::hash<uint32_t>{}(term.sort.datatype));
            mix(std::hash<uint64_t>{}(term.value));
            mix(std::hash<uint32_t>{}(term.aux));

            for (term_id_t arg : term.args) {
                mix(std::hash<term_id_t>{}(arg));
            }

            return h;
        }
    };

    struct Function
    {
        std::string name;
        std::vector<term_id_t> params;
        Sort result;
        term_id_t body = k_no_term;

        // a recursive function unfolds only where the argument it descends on is a constructor, or,
        // when it descends on none, where every argument is a value
        bool recursive = false;
        uint32_t structural = k_no_structural;

        // a call that stops the program: it has no value, where an intrinsic has one nobody knows
        bool stops = false;

        // `define_function` was asked, with a body or, for one nobody knows, without
        bool defined = false;
    };

    typedef std::unordered_map<term_id_t, term_id_t> Substitution;

    // every term, hash-consed: two terms are the same term exactly when their ids are equal
    class TermStore
    {
    public:
        TermStore();

        datatype_id_t add_datatype(Datatype datatype);
        const Datatype &datatype(datatype_id_t id) const { return _datatypes[id]; }
        Datatype &datatype(datatype_id_t id) { return _datatypes[id]; }

        // declared first so a body can call itself, defined once the body is built
        function_id_t declare_function(const std::string &name, Sort result, bool stops = false);
        void define_function(
            function_id_t id,
            std::vector<term_id_t> params,
            term_id_t body,
            bool recursive = false,
            uint32_t structural = k_no_structural
        );
        const Function &function(function_id_t id) const { return _functions[id]; }

        // the first thing these reach that was begun and never finished, in words: a function declared and never
        // defined, or a datatype with no constructors, of which everything holds
        std::optional<std::string> read_in_part(const std::vector<term_id_t> &terms);

        // a datatype this one reaches of which there is no value, no constructor being one whose fields all have
        // one. the checker takes no law of a program with such a type: everything holds of nothing
        std::optional<datatype_id_t> without_value(datatype_id_t root) const;

        const Term &at(term_id_t id) const { return _terms[id]; }
        size_t size() const { return _terms.size(); }

        term_id_t var(const std::string &name, Sort sort);

        // the variable a case split names a constructor's field by. a projection would hold its
        // own subject, and a fact may not rewrite a term into one that contains it. one per
        // projection, never shared by name: two subjects may render alike
        term_id_t field_variable(term_id_t subject, uint32_t constructor, uint32_t field);
        term_id_t integer(uint64_t value, Sort sort);
        term_id_t boolean(bool value);
        term_id_t ctor(datatype_id_t datatype, uint32_t index, std::vector<term_id_t> args);
        term_id_t proj(term_id_t subject, uint32_t constructor, uint32_t field);
        term_id_t app(function_id_t function, std::vector<term_id_t> args);

        // `arms` has one term per constructor, in the datatype's order
        term_id_t match(term_id_t subject, std::vector<term_id_t> arms, Sort sort);
        term_id_t ite(term_id_t condition, term_id_t then_term, term_id_t else_term);
        term_id_t op(Op op, Sort sort, std::vector<term_id_t> args);

        term_id_t eq(term_id_t a, term_id_t b) { return op(Op::t_eq, Sort::boolean(), { a, b }); }
        term_id_t negate(term_id_t a) { return op(Op::t_not, Sort::boolean(), { a }); }

        term_id_t true_term() const { return _true; }
        term_id_t false_term() const { return _false; }

        bool is_constant(term_id_t id) const {
            const TermKind kind = _terms[id].kind;
            return kind == TermKind::t_int || kind == TermKind::t_bool;
        }

        // a literal, or a constructor of literals: a value evaluation has finished with
        bool is_value(term_id_t id) const;

        const std::string &variable_name(term_id_t id) const { return _variable_names[_terms[id].value]; }

        term_id_t substitute(term_id_t term, const Substitution &replace);

        // `function`'s body over `args`, or k_no_term when it has none or is recursive and `args` do not
        // say how far: its structural argument is not a constructor, or, with none, an argument is not a value
        term_id_t unfold(const Function &function, const std::vector<term_id_t> &args);

        // every variable under `term`, in first-seen order
        void collect_variables(term_id_t term, std::vector<term_id_t> &into) const;

        bool contains(term_id_t term, term_id_t part) const;

        // is `argument` a part of `parameter` reached through at least one field: a structural step
        bool descends_into(term_id_t argument, term_id_t parameter) const;

        // is `argument` an integer `parameter` with a number other than zero taken off
        bool counts_down(term_id_t argument, term_id_t parameter) const;

        // is `argument` an integer `parameter` with a number other than zero added
        bool counts_up(term_id_t argument, term_id_t parameter) const;

        // is `argument` an unsigned `parameter` divided by a number past one
        bool divides_down(term_id_t argument, term_id_t parameter) const;

        // a term as a reader is shown it, cut off where the text grows past what one is
        std::string render(term_id_t term) const;

        // `bool`, `uint32`, or a datatype's name: what a sort is written as, in a render and in a datatype's name
        std::string spelling(const Sort &sort) const;

    private:
        // the characters a render keeps
        static constexpr size_t k_max_rendered = 4096;

        void write(term_id_t term, std::string &out) const;
        term_id_t intern(Term term);
        term_id_t substitute(term_id_t term, const Substitution &replace, Substitution &done);

        std::vector<Term> _terms;
        std::unordered_map<Term, term_id_t, TermHash> _index;
        std::vector<Datatype> _datatypes;
        std::vector<Function> _functions;
        std::vector<std::string> _variable_names;
        std::map<std::string, uint64_t> _variable_ids;
        std::unordered_map<term_id_t, term_id_t> _field_variables;

        // what `read_in_part` found whole, which stays so
        std::unordered_set<term_id_t> _whole_terms;
        std::unordered_set<function_id_t> _whole_functions;
        std::unordered_set<datatype_id_t> _whole_datatypes;
        term_id_t _true = k_no_term;
        term_id_t _false = k_no_term;
    };
};

#endif
