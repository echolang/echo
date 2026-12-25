#include <catch2/catch_test_macros.hpp>

#include <AST/ASTBundle.h>
#include <AST/ASTFile.h>
#include <AST/ASTLaw.h>
#include <AST/ASTLawTerm.h>
#include <AST/FunctionDeclNode.h>
#include <Proof/ProofContext.h>
#include <Proof/ProofTerm.h>

#include <fmt/core.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "law_front_end.h"
#include "proof_smt.h"
#include "subprocess.h"

// every generated function's law term against what the compiled program prints. hidden: `"[law_translation]"`

using Proof::Sort;
using Proof::TermStore;
using Proof::term_id_t;

namespace
{
    enum class Type
    {
        t_int8,
        t_int16,
        t_int32,
        t_int64,
        t_uint8,
        t_uint16,
        t_uint32,
        t_uint64,
        t_bool,
        t_color,
        t_shape,
        t_status,
        t_nat,
        t_pair,
        t_span
    };

    struct IntType
    {
        const char *name;
        uint8_t bits;
        bool is_signed;
    };

    const IntType k_ints[] = {
        { "int8", 8, true },    { "int16", 16, true },   { "int32", 32, true },   { "int64", 64, true },
        { "uint8", 8, false },  { "uint16", 16, false }, { "uint32", 32, false }, { "uint64", 64, false },
    };

    const char *k_type_names[] = {
        "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64",
        "bool", "Color", "Shape", "Status", "Nat", "Pair", "Span",
    };

    bool is_int(Type type) { return static_cast<int>(type) < static_cast<int>(Type::t_bool); }

    const IntType &int_of(Type type) { return k_ints[static_cast<int>(type)]; }

    const char *name_of(Type type) { return k_type_names[static_cast<int>(type)]; }

    Sort sort_of(Type type)
    {
        return type == Type::t_bool ? Sort::boolean() : Sort::integer(int_of(type).bits, int_of(type).is_signed);
    }

    // what a generated function reached, so a run can say what it covered
    enum class Feature
    {
        t_arrive,
        t_reassign,
        t_branch,
        t_early_return,
        t_die,
        t_partial,
        t_cast,
        t_struct,
        t_field_write,
        t_copy,
        t_constructor,
        t_match,
        t_binding,
        t_enum_value,
        t_recursion,
        t_recursive_definedness,
        t_helper,
        t_narrow_argument,
        t_count
    };

    const char *k_feature_names[] = {
        "arrive", "reassign", "branch", "early return", "die", "partial op", "cast", "struct", "field write",
        "copy", "constructor", "match", "binding", "enum value", "recursion", "recursive definedness",
        "helper call", "narrow argument",
    };

    // the declarations every batch shares
    const char *k_prelude = R"(enum Color { case red; case green; case blue; }
enum Shape { case dot; case box(int16 $w, int16 $h); }
enum Status : int32 { case ok = 200; case missing = 404; case gone = 410; }
enum Nat { case zero; indirect case succ(Nat $pred); }
struct Pair { int16 $x; int16 $y; }

struct Span
{
    int32 $whole;
    int32 $part;

    constructor(int32 $whole, int32 $part)
    {
        int32 $carry = $part / 10;
        int32 $rest = $part % 10;

        if ($rest < 0) {
            $rest = $rest + 10;
            $carry = $carry - 1;
        }

        $this->whole = $whole + $carry;
        $this->part = $rest;
    }
}

function count(Nat $n) : int32
{
    return match ($n) {
        Nat::zero => 0,
        Nat::succ($p) => 1 + count($p),
    };
}

function shares(Nat $n, int32 $d) : int32
{
    return match ($n) {
        Nat::zero => 0,
        Nat::succ($p) => 100 / $d + shares($p, $d),
    };
}

)";

    struct Parameter
    {
        std::string name;
        Type type;
    };

    struct Function
    {
        std::string name;
        std::vector<Parameter> params;
        Type result = Type::t_int32;

        // top-level statements, each whole, so a shrink can drop one
        std::vector<std::string> statements;
        std::string returned;
        std::vector<size_t> helpers;
        std::array<bool, static_cast<size_t>(Feature::t_count)> features {};

        // how deep its calls nest: the translator's work doubles with every level
        size_t call_depth = 0;

        std::string source() const
        {
            std::string out = "function " + name + "(";

            for (size_t i = 0; i < params.size(); i++) {
                out += fmt::format("{}{} {}", i == 0 ? "" : ", ", name_of(params[i].type), params[i].name);
            }

            out += fmt::format(") : {}\n{{\n", name_of(result));

            for (const std::string &statement : statements) {
                out += statement + "\n";
            }

            return out + "    return " + returned + ";\n}\n";
        }
    };

    // a callee's obligations are copied into each call, so a law's grow as 2^depth
    constexpr size_t k_max_call_depth = 2;
    constexpr size_t k_max_calls = 2;

    // writes functions inside the provable fragment that type-check by construction
    class Generator
    {
    public:
        explicit Generator(uint64_t seed) :
            _random(seed)
        {};

        Function function(const std::string &name, const std::vector<Function> &earlier)
        {
            Function out;
            out.name = name;
            _out = &out;
            _earlier = &earlier;
            _scope.clear();
            _fresh = 0;
            _calls = 0;

            const size_t ints = 1 + below(3);

            for (size_t i = 0; i < ints; i++) {
                out.params.push_back({ fmt::format("$a{}", out.params.size()), int_type() });
            }

            for (Type extra : { Type::t_bool, Type::t_color, Type::t_shape, Type::t_status, Type::t_nat, Type::t_pair }) {
                if (below(3) == 0) {
                    out.params.push_back({ fmt::format("$a{}", out.params.size()), extra });
                }
            }

            for (const Parameter &param : out.params) {
                _scope.push_back({ param.name, param.type, false });
            }

            out.result = below(5) == 0 ? Type::t_bool : int_type();

            for (size_t n = 1 + below(6); n > 0; n--) {
                out.statements.push_back(statement(1, out.result));
            }

            out.returned = value_of(out.result, 3);
            return out;
        }

    private:
        struct Variable
        {
            std::string name;
            Type type;
            bool assignable;
        };

        size_t below(size_t n) { return static_cast<size_t>(_random() % n); }

        void mark(Feature feature) { _out->features[static_cast<size_t>(feature)] = true; }

        Type int_type() { return static_cast<Type>(below(8)); }

        std::string fresh(const char *prefix) { return fmt::format("${}{}", prefix, _fresh++); }

        std::vector<const Variable *> variables(Type type, bool assignable_only = false) const
        {
            std::vector<const Variable *> out;

            for (const Variable &variable : _scope) {
                if (variable.type == type && (!assignable_only || variable.assignable)) {
                    out.push_back(&variable);
                }
            }

            return out;
        }

        const Variable *pick(Type type)
        {
            const std::vector<const Variable *> found = variables(type);
            return found.empty() ? nullptr : found[below(found.size())];
        }

        // a type whose value arrives at `type` with no cast written
        Type arriving_at(Type type)
        {
            std::vector<Type> narrower { type };

            for (int i = 0; i < 8; i++) {
                const IntType &from = k_ints[i];
                const IntType &to = int_of(type);

                if (from.bits < to.bits && (from.is_signed == to.is_signed || (!from.is_signed && to.is_signed))) {
                    narrower.push_back(static_cast<Type>(i));
                }
            }

            return narrower[below(narrower.size())];
        }

        std::string constant(Type type)
        {
            const IntType &of = int_of(type);

            if (below(6) == 0) {
                return fmt::format("~(0 as {})", of.name);
            }

            static const int64_t small[] = { 0, 1, 2, 3, 7, 100, -1, -7, -100 };
            int64_t value = small[below(of.is_signed ? 9 : 6)];

            if (of.bits == 8 && (value == 100 || value == -100)) {
                value = of.is_signed ? 127 : 255;
            }

            return fmt::format("({} as {})", value, of.name);
        }

        std::string int_leaf(Type type)
        {
            std::vector<std::string> options;

            for (const Variable *variable : variables(type)) {
                options.push_back(variable->name);
            }

            if (type == Type::t_int16) {
                for (const Variable *pair : variables(Type::t_pair)) {
                    options.push_back(pair->name + (below(2) == 0 ? "->x" : "->y"));
                    mark(Feature::t_struct);
                }
            }

            if (type == Type::t_int32) {
                for (const Variable *span : variables(Type::t_span)) {
                    options.push_back(span->name + (below(2) == 0 ? "->whole" : "->part"));
                }

                if (const Variable *status = pick(Type::t_status); status != nullptr && below(2) == 0) {
                    mark(Feature::t_enum_value);
                    options.push_back(status->name + "->value()");
                }

                if (const Variable *nat = pick(Type::t_nat); nat != nullptr && below(2) == 0) {
                    mark(Feature::t_recursion);
                    options.push_back("count(" + nat->name + ")");
                }
            }

            if (options.empty() || below(4) == 0) {
                return constant(type);
            }

            return options[below(options.size())];
        }

        // a right operand of `/ % << >>` that cannot fold, since an undefined constant one is refused
        std::string unfoldable(Type type)
        {
            if (const Variable *same = pick(type); same != nullptr && below(3) != 0) {
                return same->name;
            }

            std::vector<const Variable *> ints;

            for (int i = 0; i < 8; i++) {
                for (const Variable *variable : variables(static_cast<Type>(i))) {
                    ints.push_back(variable);
                }
            }

            return fmt::format("({} as {})", ints[below(ints.size())]->name, int_of(type).name);
        }

        std::string int_expr(Type type, int depth)
        {
            if (depth <= 0 || below(3) == 0) {
                return int_leaf(type);
            }

            const IntType &of = int_of(type);
            const size_t kind = below(12);

            if (kind < 4) {
                static const char *total[] = { "+", "-", "*", "&", "|", "^" };
                return fmt::format("({} {} {})", int_expr(type, depth - 1), total[below(6)], int_expr(type, depth - 1));
            }

            switch (kind) {
                case 4:
                case 5: {
                    static const char *partial[] = { "/", "%", "<<", ">>" };
                    // a variable on the left as well, so an edge row reaches the lowest value over -1
                    mark(Feature::t_partial);
                    const std::string left = below(2) == 0 ? unfoldable(type) : int_expr(type, depth - 1);
                    return fmt::format("({} {} {})", left, partial[below(4)], unfoldable(type));
                }

                case 6:
                    return of.is_signed && below(2) == 0
                        ? fmt::format("(-{})", int_expr(type, depth - 1))
                        : fmt::format("~{}", int_expr(type, depth - 1));

                case 7: {
                    // a constant operand would fold, and a negative one cast to an unsigned type is refused
                    const Type from = int_type();
                    mark(Feature::t_cast);
                    return fmt::format("(({} + {}) as {})", unfoldable(from), int_expr(from, depth - 1), of.name);
                }

                case 8:
                    if (const Variable *color = pick(Type::t_color)) {
                        // copied: generating the arms may grow the scope this points into
                        const std::string subject = color->name;
                        const std::string red = int_expr(type, depth - 1);
                        const std::string green = int_expr(type, depth - 1);
                        const std::string blue = int_expr(type, depth - 1);
                        mark(Feature::t_match);

                        return fmt::format(
                            "match ({}) {{ Color::red => {}, Color::green => {}, Color::blue => {}, }}",
                            subject, red, green, blue
                        );
                    }

                    break;

                case 9:
                    if (const Variable *shape = pick(Type::t_shape)) {
                        const std::string subject = shape->name;
                        mark(Feature::t_match);
                        mark(Feature::t_binding);

                        const std::string dot = int_expr(type, depth - 1);
                        const std::string w = fresh("w");
                        const std::string h = fresh("h");
                        const size_t mark_at = _scope.size();
                        _scope.push_back({ w, Type::t_int16, false });
                        _scope.push_back({ h, Type::t_int16, false });
                        const std::string box = int_expr(type, depth - 1);
                        _scope.resize(mark_at);

                        return fmt::format(
                            "match ({}) {{ Shape::dot => {}, Shape::box({}, {}) => {}, }}",
                            subject, dot, w, h, box
                        );
                    }

                    break;

                case 10:
                    if (std::optional<std::string> called = call(type, depth)) {
                        return *called;
                    }

                    break;

                default:
                    if (const Variable *nat = pick(Type::t_nat); nat != nullptr && type == Type::t_int32) {
                        const std::string subject = nat->name;
                        mark(Feature::t_recursive_definedness);
                        return fmt::format("shares({}, {})", subject, int_expr(Type::t_int32, depth - 1));
                    }

                    break;
            }

            return fmt::format("({} + {})", int_expr(type, depth - 1), int_leaf(type));
        }

        std::string bool_expr(int depth)
        {
            if (depth <= 0 || below(4) == 0) {
                if (const Variable *color = pick(Type::t_color); color != nullptr && below(2) == 0) {
                    static const char *cases[] = { "red", "green", "blue" };
                    return fmt::format("({} == Color::{})", color->name, cases[below(3)]);
                }

                if (const Variable *flag = pick(Type::t_bool)) {
                    return flag->name;
                }

                return below(2) == 0 ? "true" : "false";
            }

            switch (below(6)) {
                case 0:
                    return fmt::format("(!{})", bool_expr(depth - 1));
                case 1:
                    return fmt::format("({} {} {})", bool_expr(depth - 1), below(2) == 0 ? "&&" : "||", bool_expr(depth - 1));
                case 2:
                    if (std::optional<std::string> called = call(Type::t_bool, depth)) {
                        return *called;
                    }

                    [[fallthrough]];
                default: {
                    static const char *relations[] = { "<", "<=", "==", "!=", ">", ">=" };
                    const Type type = int_type();

                    return fmt::format("({} {} {})", int_expr(type, depth - 1), relations[below(6)], int_expr(type, depth - 1));
                }
            }
        }

        std::string value_of(Type type, int depth)
        {
            return type == Type::t_bool ? bool_expr(depth) : int_expr(type, depth);
        }

        // a value of a declared type, from scope or built on the spot
        std::string argument(Type type, int depth)
        {
            if (is_int(type)) {
                const Type from = arriving_at(type);

                if (from != type) {
                    mark(Feature::t_narrow_argument);
                }

                return int_expr(from, depth - 1);
            }

            if (type == Type::t_bool) {
                return bool_expr(depth - 1);
            }

            if (const Variable *variable = pick(type); variable != nullptr && below(3) != 0) {
                return std::string(variable->name);
            }

            switch (type) {
                case Type::t_color: return "Color::green";
                case Type::t_shape: return fmt::format("Shape::box({}, {})", int_expr(Type::t_int16, 0), int_expr(Type::t_int16, 0));
                case Type::t_status: return "Status::missing";
                case Type::t_nat: return "Nat::succ(Nat::zero)";
                case Type::t_pair: return fmt::format("Pair({}, {})", int_expr(Type::t_int16, 0), int_expr(Type::t_int16, 0));
                default: return "true";
            }
        }

        std::optional<std::string> call(Type result, int depth)
        {
            std::vector<size_t> candidates;

            if (_calls >= k_max_calls) {
                return std::nullopt;
            }


            for (size_t i = 0; i < _earlier->size(); i++) {
                if ((*_earlier)[i].result == result && (*_earlier)[i].call_depth < k_max_call_depth) {
                    candidates.push_back(i);
                }
            }

            if (candidates.empty()) {
                return std::nullopt;
            }

            const size_t index = candidates[below(candidates.size())];
            const Function &helper = (*_earlier)[index];
            std::string out = helper.name + "(";

            for (size_t i = 0; i < helper.params.size(); i++) {
                out += (i == 0 ? "" : ", ") + argument(helper.params[i].type, depth);
            }

            mark(Feature::t_helper);
            _calls++;
            _out->call_depth = std::max(_out->call_depth, helper.call_depth + 1);

            if (std::find(_out->helpers.begin(), _out->helpers.end(), index) == _out->helpers.end()) {
                _out->helpers.push_back(index);
            }

            return out + ")";
        }

        std::string indent(int depth) const { return std::string(static_cast<size_t>(depth) * 4, ' '); }

        std::string statement(int depth, Type result)
        {
            const std::string at = indent(depth);

            switch (below(depth > 1 ? 8 : 11)) {
                case 0:
                case 1: {
                    const Type type = int_type();
                    const Type from = arriving_at(type);
                    const std::string name = fresh("l");

                    if (from != type) {
                        mark(Feature::t_arrive);
                    }

                    const std::string text = fmt::format("{}{} {} = {};", at, name_of(type), name, int_expr(from, 3));
                    _scope.push_back({ name, type, true });
                    return text;
                }

                case 2: {
                    std::vector<const Variable *> locals;

                    for (int i = 0; i < 8; i++) {
                        for (const Variable *variable : variables(static_cast<Type>(i), true)) {
                            locals.push_back(variable);
                        }
                    }

                    if (locals.empty()) {
                        break;
                    }

                    const Variable target = *locals[below(locals.size())];
                    mark(Feature::t_reassign);
                    return fmt::format("{}{} = {};", at, target.name, int_expr(target.type, 3));
                }

                case 3: {
                    const std::string name = fresh("b");
                    const std::string text = fmt::format("{}bool {} = {};", at, name, bool_expr(3));
                    _scope.push_back({ name, Type::t_bool, true });
                    return text;
                }

                case 4:
                case 5: {
                    mark(Feature::t_branch);
                    const std::string condition = bool_expr(3);
                    const size_t mark_at = _scope.size();
                    std::string then_body;

                    for (size_t n = 1 + below(3); n > 0; n--) {
                        then_body += statement(depth + 1, result) + "\n";
                    }

                    if (below(3) == 0) {
                        mark(Feature::t_early_return);
                        then_body += fmt::format("{}    return {};\n", at, value_of(result, 2));
                    }

                    _scope.resize(mark_at);
                    std::string else_body;

                    for (size_t n = below(3); n > 0; n--) {
                        else_body += statement(depth + 1, result) + "\n";
                    }

                    _scope.resize(mark_at);

                    return else_body.empty()
                        ? fmt::format("{0}if ({1}) {{\n{2}{0}}}", at, condition, then_body)
                        : fmt::format("{0}if ({1}) {{\n{2}{0}}}\n{0}else {{\n{3}{0}}}", at, condition, then_body, else_body);
                }

                case 6: {
                    mark(Feature::t_die);
                    return fmt::format("{0}if ({1}) {{\n{0}    die('stop');\n{0}}}", at, bool_expr(2));
                }

                case 7: {
                    const std::vector<const Variable *> pairs = variables(Type::t_pair, true);

                    if (pairs.empty()) {
                        break;
                    }

                    mark(Feature::t_field_write);
                    const std::string target = pairs[below(pairs.size())]->name;

                    return fmt::format("{}{}->{} = {};", at, target, below(2) == 0 ? "x" : "y", int_expr(Type::t_int16, 2));
                }

                case 8: {
                    mark(Feature::t_struct);
                    const std::string name = fresh("p");
                    const std::string text = fmt::format(
                        "{}Pair {} = Pair({}, {});",
                        at, name, int_expr(Type::t_int16, 2), int_expr(Type::t_int16, 2)
                    );

                    _scope.push_back({ name, Type::t_pair, true });
                    return text;
                }

                case 9: {
                    const Variable *source = pick(Type::t_pair);

                    if (source == nullptr) {
                        break;
                    }

                    mark(Feature::t_copy);
                    const std::string from = source->name;
                    const std::string name = fresh("p");
                    const std::string text = fmt::format(
                        "{0}Pair {1} = {2};\n{0}{1}->{3} = {4};",
                        at, name, from, below(2) == 0 ? "x" : "y", int_expr(Type::t_int16, 2)
                    );

                    _scope.push_back({ name, Type::t_pair, true });
                    return text;
                }

                default: {
                    mark(Feature::t_constructor);
                    const std::string name = fresh("s");
                    const std::string text = fmt::format(
                        "{}Span {} = Span({}, {});",
                        at, name, int_expr(Type::t_int32, 2), int_expr(Type::t_int32, 2)
                    );

                    _scope.push_back({ name, Type::t_span, false });
                    return text;
                }
            }

            // what the chosen statement needed was not in scope
            const Type type = int_type();
            const std::string name = fresh("l");
            const std::string text = fmt::format("{}{} {} = {};", at, name_of(type), name, int_expr(type, 2));
            _scope.push_back({ name, type, true });

            return text;
        }

        std::mt19937_64 _random;
        Function *_out = nullptr;
        const std::vector<Function> *_earlier = nullptr;
        std::vector<Variable> _scope;
        size_t _fresh = 0;
        size_t _calls = 0;
    };

    // one argument value, written as Echo and built as a term
    struct Value
    {
        Type type = Type::t_int32;
        uint64_t bits = 0;
        size_t variant = 0;
        std::vector<Value> fields;
    };

    std::string spelled(const Value &value)
    {
        if (is_int(value.type)) {
            const IntType &of = int_of(value.type);
            const uint64_t mask = of.bits == 64 ? ~uint64_t(0) : (uint64_t(1) << of.bits) - 1;
            const uint64_t top = uint64_t(1) << (of.bits - 1);

            if (!of.is_signed || (value.bits & top) == 0) {
                return fmt::format("{}", value.bits & mask);
            }

            if (of.bits == 64 && value.bits == top) {
                return "(-9223372036854775807) - 1";
            }

            return fmt::format("-{}", ((~value.bits) & mask) + 1);
        }

        switch (value.type) {
            case Type::t_bool: return value.bits != 0 ? "true" : "false";
            case Type::t_color: return std::string("Color::") + (value.variant == 0 ? "red" : value.variant == 1 ? "green" : "blue");
            case Type::t_status: return std::string("Status::") + (value.variant == 0 ? "ok" : value.variant == 1 ? "missing" : "gone");
            case Type::t_shape:
                return value.variant == 0 ? "Shape::dot"
                    : fmt::format("Shape::box({}, {})", spelled(value.fields[0]), spelled(value.fields[1]));
            case Type::t_nat:
                return value.variant == 0 ? "Nat::zero" : fmt::format("Nat::succ({})", spelled(value.fields[0]));
            case Type::t_pair:
                return fmt::format("Pair({}, {})", spelled(value.fields[0]), spelled(value.fields[1]));
            default:
                return "?";
        }
    }

    term_id_t term_of(TermStore &store, const Value &value, const Sort &sort)
    {
        if (is_int(value.type)) {
            return store.integer(value.bits, sort);
        }

        if (value.type == Type::t_bool) {
            return store.boolean(value.bits != 0);
        }

        // copied, because building the fields may move the table
        const std::vector<Sort> fields = store.datatype(sort.datatype).constructors[value.variant].fields;
        std::vector<term_id_t> parts;

        for (size_t i = 0; i < value.fields.size(); i++) {
            parts.push_back(term_of(store, value.fields[i], fields[i]));
        }

        return store.ctor(sort.datatype, static_cast<uint32_t>(value.variant), std::move(parts));
    }

    class Rows
    {
    public:
        explicit Rows(uint64_t seed) :
            _random(seed)
        {};

        // an integer at its lowest value or at -1, anything else as `of` makes it
        Value edge(Type type, bool lowest)
        {
            Value out = of(type);

            if (is_int(type)) {
                const IntType &integer = int_of(type);
                const uint64_t mask = integer.bits == 64 ? ~uint64_t(0) : (uint64_t(1) << integer.bits) - 1;
                out.bits = lowest && integer.is_signed ? uint64_t(1) << (integer.bits - 1) : mask;
            }

            return out;
        }

        Value of(Type type)
        {
            Value out;
            out.type = type;

            if (is_int(type)) {
                const IntType &of = int_of(type);
                const uint64_t mask = of.bits == 64 ? ~uint64_t(0) : (uint64_t(1) << of.bits) - 1;
                const uint64_t top = uint64_t(1) << (of.bits - 1);
                const uint64_t edges[] = { 0, 1, 2, 3, 10, mask, mask - 1, top, top - 1, _random() };

                out.bits = edges[_random() % 10] & mask;
                return out;
            }

            switch (type) {
                case Type::t_bool: out.bits = _random() % 2; break;
                case Type::t_color: out.variant = _random() % 3; break;
                case Type::t_status: out.variant = _random() % 3; break;
                case Type::t_shape:
                    out.variant = _random() % 2;

                    if (out.variant == 1) {
                        out.fields = { of(Type::t_int16), of(Type::t_int16) };
                    }

                    break;
                case Type::t_nat: {
                    Value *at = &out;

                    for (size_t depth = _random() % 4; depth > 0; depth--) {
                        at->variant = 1;
                        at->fields = { Value { Type::t_nat } };
                        at = &at->fields[0];
                    }

                    break;
                }
                case Type::t_pair: out.fields = { of(Type::t_int16), of(Type::t_int16) }; break;
                default: break;
            }

            return out;
        }

    private:
        std::mt19937_64 _random;
    };

    // one call of one function, and what each side said about it
    struct Row
    {
        size_t function = 0;
        std::vector<Value> args;
        std::string id;

        term_id_t call = Proof::k_no_term;
        term_id_t defined = Proof::k_no_term;
        std::optional<bool> translator_defined;
        std::string printed;
        bool stopped = false;
    };

    std::string call_text(const Function &function, const Row &row)
    {
        std::string out = function.name + "(";

        for (size_t i = 0; i < row.args.size(); i++) {
            out += (i == 0 ? "" : ", ") + spelled(row.args[i]);
        }

        return out + ")";
    }

    // a block that seats the integer arguments at their declared type, so each literal is typed there
    std::string row_block(const Function &function, const Row &row)
    {
        std::string out = "{\n";
        std::string args;

        for (size_t i = 0; i < row.args.size(); i++) {
            if (is_int(row.args[i].type) || row.args[i].type == Type::t_bool) {
                out += fmt::format("    {} $x{} = {};\n", name_of(row.args[i].type), i, spelled(row.args[i]));
                args += fmt::format("{}$x{}", i == 0 ? "" : ", ", i);
            }
            else {
                args += (i == 0 ? "" : ", ") + spelled(row.args[i]);
            }
        }

        return out + fmt::format("    echo '{}';\n    echo {}({});\n}}\n", row.id, function.name, args);
    }

    std::string program(const std::vector<Function> &functions, bool laws)
    {
        std::string out = k_prelude;

        for (const Function &function : functions) {
            out += function.source() + "\n";
        }

        if (!laws) {
            return out;
        }

        for (const Function &function : functions) {
            std::string params;
            std::string names;

            for (size_t i = 0; i < function.params.size(); i++) {
                params += fmt::format("{}{} {}", i == 0 ? "" : ", ", name_of(function.params[i].type), function.params[i].name);
                names += (i == 0 ? "" : ", ") + function.params[i].name;
            }

            out += fmt::format(
                "law obs_{0}({1}) => {0}({2}) == {0}({2});\n",
                function.name, params, names
            );
        }

        return out;
    }

    // what a run of the generated batch found
    struct Outcome
    {
        size_t functions = 0;
        size_t refused = 0;
        size_t rows = 0;
        size_t value_checked = 0;
        size_t value_confirmed = 0;
        size_t value_unconfirmed = 0;
        size_t most_conditions = 0;
        size_t most_distinct_conditions = 0;
        size_t needed_checked = 0;
        size_t needed_confirmed = 0;
        std::vector<std::string> value_failures;
        std::vector<std::string> needed_failures;
        std::vector<std::string> harness;
        std::vector<std::string> refusals;
        std::array<size_t, static_cast<size_t>(Feature::t_count)> features {};
    };

    std::string with_numbers(const std::string &source)
    {
        std::string out;
        size_t line = 1;
        size_t start = 0;

        while (start < source.size()) {
            size_t end = source.find('\n', start);
            end = end == std::string::npos ? source.size() : end;
            out += fmt::format("    {:4} | {}\n", line++, source.substr(start, end - start));
            start = end + 1;
        }

        return out;
    }

    // the functions a function reaches, itself last
    std::vector<Function> closure_of(const std::vector<Function> &functions, size_t index)
    {
        std::vector<size_t> order;

        const auto visit = [&](size_t at, const auto &self) -> void {
            if (std::find(order.begin(), order.end(), at) != order.end()) {
                return;
            }

            for (size_t helper : functions[at].helpers) {
                self(helper, self);
            }

            order.push_back(at);
        };

        visit(index, visit);

        std::vector<Function> out;

        for (size_t at : order) {
            out.push_back(functions[at]);
        }

        return out;
    }

    // runs one batch: translate, decide definedness with z3, run the program, decide values with z3
    void run_batch(const std::vector<Function> &functions, std::vector<Row> &rows, Outcome &outcome, size_t needed_budget)
    {
        EchoTests::ScopedProject project("law_translation", "batch");
        const std::filesystem::path laws_file = project.root() / "laws.eco";

        {
            std::ofstream file(laws_file);
            file << program(functions, true);
        }

        EchoTests::LawFrontEnd front_end;
        std::string error;

        if (!front_end.open({}, { laws_file }, true, error)) {
            outcome.harness.push_back("a generated program did not compile:\n" + error + with_numbers(program(functions, true)));
            return;
        }

        // the probe laws, by the function they call
        std::map<std::string, const AST::FunctionDeclNode *> probes;

        for (auto &module : front_end.bundle().modules) {
            for (AST::File &file : module->files()) {
                for (const AST::NodeReference &child : file.root->children) {
                    if (child.has_type<AST::FunctionDeclNode>() && child.get<AST::FunctionDeclNode>().is_law()) {
                        const AST::FunctionDeclNode &law = child.get<AST::FunctionDeclNode>();
                        probes.emplace(law.func_name(), &law);
                    }
                }
            }
        }

        TermStore store;
        AST::Bundle &bundle = front_end.bundle();
        AST::LawTranslator translator(store, AST::axiom_vouched_functions(bundle), bundle.collector);
        std::vector<std::optional<AST::LawTerms>> terms(functions.size());

        for (size_t i = 0; i < functions.size(); i++) {
            // the law's name token reads `law$obs_<function>`
            const std::string wanted = "obs_" + functions[i].name;
            const auto probe = std::find_if(probes.begin(), probes.end(), [&](const auto &entry) {
                return entry.first == wanted || entry.first == "law$" + wanted;
            });

            if (probe == probes.end()) {
                outcome.harness.push_back("no probe law for " + functions[i].name);
                continue;
            }

            terms[i] = translator.translate(*probe->second);

            if (!terms[i].has_value()) {
                outcome.refused++;

                if (outcome.refusals.size() < 5) {
                    outcome.refusals.push_back(functions[i].name + ": " + translator.refusal().what);
                }
            }
        }

        // the call and its obligations, at each row's values
        EchoTests::SmtEncoder encoder(store);
        std::vector<EchoTests::SmtQuery> defined_queries;
        std::vector<size_t> defined_rows;

        for (size_t r = 0; r < rows.size(); r++) {
            Row &row = rows[r];

            if (!terms[row.function].has_value()) {
                continue;
            }

            const AST::LawTerms &law = *terms[row.function];
            Proof::Substitution replace;

            for (size_t i = 0; i < law.parameters.size(); i++) {
                replace.emplace(law.parameters[i], term_of(store, row.args[i], store.at(law.parameters[i]).sort));
            }

            row.call = store.substitute(store.at(law.claim).args[0], replace);
            term_id_t all = store.true_term();
            std::set<term_id_t> required;

            // a callee's obligations are required again at every call, so most repeat
            for (const AST::DefinednessCondition &condition : law.conditions) {
                if (required.insert(condition.holds).second) {
                    all = store.op(Proof::Op::t_and, Sort::boolean(), { all, store.substitute(condition.holds, replace) });
                }
            }

            row.defined = all;

            if (law.conditions.size() > outcome.most_conditions) {
                std::set<term_id_t> distinct;

                for (const AST::DefinednessCondition &condition : law.conditions) {
                    distinct.insert(condition.holds);
                }

                outcome.most_conditions = law.conditions.size();
                outcome.most_distinct_conditions = distinct.size();
            }
            outcome.rows++;

            encoder.begin();
            defined_queries.push_back({ encoder.query({ fmt::format("(not {})", encoder.value(all)) }), "unsat", encoder.recursive() });
            defined_rows.push_back(r);
        }

        const std::vector<std::string> defined_answers = EchoTests::run_z3(defined_queries);

        for (size_t i = 0; i < defined_rows.size(); i++) {
            Row &row = rows[defined_rows[i]];

            if (defined_answers[i] == "unsat") {
                row.translator_defined = true;
            }
            else if (defined_answers[i] == "sat") {
                row.translator_defined = false;
            }
            else if (defined_answers[i] != "unknown") {
                outcome.harness.push_back(fmt::format("z3 could not read the obligations of {}: {}", row.id, defined_answers[i]));
            }
        }

        // every row the translator calls defined, in one program. a stop is that row's finding, and the
        // rows after it get a program of their own
        std::vector<size_t> pending;

        for (size_t r = 0; r < rows.size(); r++) {
            if (rows[r].translator_defined == true) {
                pending.push_back(r);
            }
        }

        for (size_t round = 0; !pending.empty() && round < 8; round++) {
            std::string text = program(functions, false);

            for (size_t r : pending) {
                text += row_block(functions[rows[r].function], rows[r]);
            }

            {
                std::ofstream file(project.root() / "run.eco");
                file << text;
            }

            const EchoTests::ProcessResult result = project.echoc("run run.eco");
            std::map<std::string, size_t> by_id;

            for (size_t r : pending) {
                by_id.emplace(rows[r].id, r);
            }

            std::optional<size_t> current;
            size_t start = 0;

            while (start < result.output.size()) {
                size_t end = result.output.find('\n', start);
                end = end == std::string::npos ? result.output.size() : end;
                const std::string line = result.output.substr(start, end - start);
                start = end + 1;

                if (const auto found = by_id.find(line); found != by_id.end()) {
                    current = found->second;
                }
                else if (current.has_value() && rows[*current].printed.empty() && !rows[*current].stopped) {
                    if (line.rfind("fatal error", 0) == 0) {
                        rows[*current].stopped = true;
                        rows[*current].printed = line;
                    }
                    else {
                        rows[*current].printed = line;
                    }
                }
            }

            if (result.exit_code != 0 && !current.has_value()) {
                outcome.harness.push_back("the generated program did not run:\n" + result.output.substr(0, 3000));
                return;
            }

            std::vector<size_t> next;

            for (size_t r : pending) {
                if (rows[r].printed.empty() && !rows[r].stopped) {
                    next.push_back(r);
                }
            }

            // the row that stopped the program printed its marker and then the stop
            if (result.exit_code != 0 && current.has_value() && !rows[*current].stopped) {
                rows[*current].stopped = true;
                rows[*current].printed = result.output.substr(result.output.rfind('\n', result.output.size() - 2) + 1);
            }

            pending = std::move(next);
        }

        // the values the program printed, against the terms
        std::vector<EchoTests::SmtQuery> value_queries;
        std::vector<size_t> value_rows;

        for (size_t r = 0; r < rows.size(); r++) {
            Row &row = rows[r];

            if (row.translator_defined != true || row.printed.empty()) {
                continue;
            }

            const Function &function = functions[row.function];

            if (row.stopped) {
                outcome.value_checked++;
                outcome.value_failures.push_back(fmt::format(
                    "the translator says every operation is defined, but the program stopped\n  call: {}\n  the program: {}\n{}",
                    call_text(function, row), row.printed, with_numbers(function.source())
                )
                );
                continue;
            }

            Proof::term_id_t printed = Proof::k_no_term;

            try {
                if (function.result == Type::t_bool) {
                    printed = store.boolean(row.printed == "1");
                }
                else {
                    const IntType &of = int_of(function.result);
                    const uint64_t bits = of.is_signed ? static_cast<uint64_t>(std::stoll(row.printed)) : std::stoull(row.printed);
                    printed = store.integer(bits, sort_of(function.result));
                }
            }
            catch (const std::exception &) {
                outcome.harness.push_back(fmt::format("{} printed '{}', which is no value", call_text(function, row), row.printed));
                continue;
            }

            encoder.begin();
            const std::string equal = fmt::format("(= {} {})", encoder.value(row.call), encoder.value(printed));
            value_queries.push_back({ encoder.query({ "(not " + equal + ")" }), "unsat", encoder.recursive() });
            value_rows.push_back(r);
        }

        const std::vector<std::string> value_answers = EchoTests::run_z3(value_queries);

        for (size_t i = 0; i < value_rows.size(); i++) {
            const Row &row = rows[value_rows[i]];
            const Function &function = functions[row.function];
            outcome.value_checked++;

            if (value_answers[i] == "unsat") {
                outcome.value_confirmed++;
            }
            else if (value_answers[i] == "unknown") {
                outcome.value_unconfirmed++;
            }
            else if (value_answers[i] == "sat") {
                Proof::Context context(store);

                outcome.value_failures.push_back(fmt::format(
                    "the translator's term has another value than the program computes\n  call: {}\n  the program printed: {}\n"
                    "  the term reads: {}\n{}",
                    call_text(function, row), row.printed, store.render(context.normalize(row.call)),
                    with_numbers(function.source())
                )
                );
            }
            else {
                outcome.harness.push_back(fmt::format("z3 could not read the value of {}: {}", row.id, value_answers[i]));
            }
        }

        // a row the translator calls undefined must stop the program on its own
        for (size_t r = 0; r < rows.size() && needed_budget > 0; r++) {
            Row &row = rows[r];

            if (row.translator_defined != false) {
                continue;
            }

            needed_budget--;
            outcome.needed_checked++;
            const Function &function = functions[row.function];

            {
                std::ofstream file(project.root() / "one.eco");
                file << program(closure_of(functions, row.function), false) << row_block(function, row);
            }

            const EchoTests::ProcessResult result = project.echoc("run one.eco");

            if (result.exit_code != 0 && result.output.find("fatal error") != std::string::npos) {
                outcome.needed_confirmed++;
            }
            else if (result.exit_code == 0) {
                outcome.needed_failures.push_back(fmt::format(
                    "the translator says an operation is undefined, but the program completed\n  call: {}\n  the program: {}\n{}",
                    call_text(function, row), result.output.substr(result.output.find('\n') + 1), with_numbers(function.source())
                )
                );
            }
            else {
                outcome.harness.push_back(fmt::format(
                    "{} did not run on its own:\n{}",
                    call_text(function, row), result.output.substr(0, 2000)
                ));
            }
        }
    }

    // one function per obligation, so an edge row meets each one with nothing else in the way
    std::vector<Function> obligation_probes()
    {
        std::vector<Function> out;

        const auto probe = [&](const std::string &name, Type type, const std::string &returned, Feature feature) {
            Function function;
            function.name = name;
            function.params = { { "$a0", type }, { "$a1", type } };
            function.result = type;
            function.returned = returned;
            function.features[static_cast<size_t>(feature)] = true;
            out.push_back(std::move(function));
        };

        for (int i = 0; i < 8; i++) {
            const Type type = static_cast<Type>(i);
            const std::string width = int_of(type).name;

            probe("q_div_" + width, type, "$a0 / $a1", Feature::t_partial);
            probe("q_rem_" + width, type, "$a0 % $a1", Feature::t_partial);
            probe("q_shl_" + width, type, "$a0 << $a1", Feature::t_partial);
            probe("q_shr_" + width, type, "$a0 >> $a1", Feature::t_partial);
        }

        // a narrower value arriving at a wider local and a wider return, signed and unsigned
        const std::pair<Type, Type> widenings[] = {
            { Type::t_int8, Type::t_int16 }, { Type::t_int8, Type::t_int64 }, { Type::t_int16, Type::t_int32 },
            { Type::t_int32, Type::t_int64 }, { Type::t_uint8, Type::t_int16 }, { Type::t_uint32, Type::t_uint64 },
        };

        for (const auto &[from, to] : widenings) {
            const std::string pair = fmt::format("{}_{}", int_of(from).name, int_of(to).name);

            Function local;
            local.name = "q_arrive_local_" + pair;
            local.params = { { "$a0", from }, { "$a1", from } };
            local.result = to;
            local.statements = { fmt::format("    {} $l0 = $a0;", int_of(to).name) };
            local.returned = "$l0";
            local.features[static_cast<size_t>(Feature::t_arrive)] = true;
            out.push_back(std::move(local));

            Function returned;
            returned.name = "q_arrive_return_" + pair;
            returned.params = { { "$a0", from }, { "$a1", from } };
            returned.result = to;
            returned.returned = "$a1";
            returned.features[static_cast<size_t>(Feature::t_arrive)] = true;
            out.push_back(std::move(returned));
        }

        Function stops;
        stops.name = "q_die";
        stops.params = { { "$a0", Type::t_int32 }, { "$a1", Type::t_int32 } };
        stops.statements = { "    if ($a0 < $a1) {\n        die('stop');\n    }" };
        stops.returned = "$a0 - $a1";
        stops.features[static_cast<size_t>(Feature::t_die)] = true;
        out.push_back(std::move(stops));

        return out;
    }

    size_t setting(const char *name, size_t fallback)
    {
        const char *text = std::getenv(name);
        return text == nullptr ? fallback : static_cast<size_t>(std::stoull(text));
    }
};

TEST_CASE("every generated function's law term computes what the compiled program prints", "[.smt][law_translation]")
{
    if (EchoTests::z3_version().empty()) {
        SKIP("z3 is not on PATH");
    }

    const auto started = std::chrono::steady_clock::now();
    const uint64_t seed = setting("ECO_LAW_GEN_SEED", 20261124);
    const size_t count = setting("ECO_LAW_GEN_COUNT", 300);
    const size_t batch_size = 100;

    Generator generator(seed);
    Rows values(seed + 1);
    Outcome outcome;

    std::cout << fmt::format("[smt] law translation: seed {} count {}\n", seed, count);

    for (size_t first = 0; first < count; first += batch_size) {
        std::vector<Function> functions = first == 0 ? obligation_probes() : std::vector<Function> {};

        for (size_t i = first; i < std::min(count, first + batch_size); i++) {
            functions.push_back(generator.function(fmt::format("f_{}", i), functions));

            for (size_t f = 0; f < static_cast<size_t>(Feature::t_count); f++) {
                outcome.features[f] += functions.back().features[f] ? 1 : 0;
            }
        }

        std::vector<Row> rows;

        for (size_t f = 0; f < functions.size(); f++) {
            for (size_t n = 0; n < 8; n++) {
                Row row;
                row.function = f;
                row.id = fmt::format("r{}_{}", f, n);

                // four edge rows first: all lowest, all -1, then the two alternations
                for (size_t i = 0; i < functions[f].params.size(); i++) {
                    const Type type = functions[f].params[i].type;
                    row.args.push_back(n >= 4 ? values.of(type) : values.edge(type, n == 0 || (n == 2 && i % 2 == 0) || (n == 3 && i % 2 == 1)));
                }

                rows.push_back(std::move(row));
            }
        }

        outcome.functions += functions.size();
        run_batch(functions, rows, outcome, 25);
    }

    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::string covered;

    for (size_t f = 0; f < static_cast<size_t>(Feature::t_count); f++) {
        covered += fmt::format("{}{} {}", f == 0 ? "" : ", ", k_feature_names[f], outcome.features[f]);
    }

    std::cout << fmt::format(
        "[smt] law translation coverage: {} functions, {} refused, {} rows, at most {} obligations ({} distinct); {}\n",
        outcome.functions, outcome.refused, outcome.rows, outcome.most_conditions, outcome.most_distinct_conditions, covered
    );
    std::cout << fmt::format(
        "[smt] law translation: values: {} claims, {} confirmed by z3, {} unconfirmed (z3 gave up), {} failed, {:.1f}s\n",
        outcome.value_checked, outcome.value_confirmed, outcome.value_unconfirmed, outcome.value_failures.size(), seconds
    );
    std::cout << fmt::format(
        "[smt] law translation: obligations needed: {} claims, {} confirmed by the program, {} failed\n",
        outcome.needed_checked, outcome.needed_confirmed, outcome.needed_failures.size()
    );

    std::string report;

    for (const std::string &refusal : outcome.refusals) {
        report += "refused: " + refusal + "\n";
    }

    for (const auto *list : { &outcome.harness, &outcome.value_failures, &outcome.needed_failures }) {
        for (size_t i = 0; i < list->size() && i < 4; i++) {
            report += (*list)[i] + "\n";
        }

        if (list->size() > 4) {
            report += fmt::format("and {} more like these\n", list->size() - 4);
        }
    }

    INFO(report);
    CHECK(outcome.harness.empty());
    CHECK(outcome.value_failures.empty());
    CHECK(outcome.needed_failures.empty());
}
