#include <catch2/catch_test_macros.hpp>

#include <Compiler/HostTool.h>
#include <Compiler/KernelStatement.h>
#include <Compiler/LawCertification.h>
#include <Proof/ProofContext.h>
#include <Proof/ProofTerm.h>

#include <fmt/core.h>

#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "subprocess.h"
#include "test_lane.h"

// the program echoc emits is the first account of what an integer operation computes. the C++
// prover's folds are a second, and Core's evaluator in echo-checker (the semantics the law kernel's
// soundness theorem is about) is the third. every operator, at every width, over the edges of the
// range: all three must print the same thing

using Proof::Op;
using Proof::Sort;
using Proof::TermStore;
using Proof::term_id_t;

namespace
{
    struct Width
    {
        const char *name;
        Sort sort;
    };

    const std::vector<Width> k_widths = {
        { "int8", Sort::integer(8, true) },     { "uint8", Sort::integer(8, false) },
        { "int16", Sort::integer(16, true) },   { "uint16", Sort::integer(16, false) },
        { "int32", Sort::integer(32, true) },   { "uint32", Sort::integer(32, false) },
        { "int64", Sort::integer(64, true) },   { "uint64", Sort::integer(64, false) },
    };

    std::vector<uint64_t> edges_of(const Sort &sort)
    {
        const uint64_t mask = sort.mask();
        const uint64_t top_bit = uint64_t(1) << (sort.bits - 1);

        return { 0, 1, 2, mask, mask - 1, top_bit, top_bit - 1 };
    }

    // the value as an Echo expression of that type
    std::string spelled(TermStore &store, uint64_t value, const Sort &sort)
    {
        const std::string text = store.render(store.integer(value, sort));

        // the lowest int64 has no literal of its own
        if (sort.is_signed && sort.bits == 64 && value == (uint64_t(1) << 63)) {
            return "(-9223372036854775807) - 1";
        }

        return text;
    }

    // what echo-checker prints for a value of this sort, as the program prints it
    std::string as_printed(const std::string &kernel, const Sort &sort)
    {
        if (sort.is_bool()) {
            return kernel == "true" ? "1" : kernel == "false" ? "0" : kernel;
        }

        const uint64_t bits = std::stoull(kernel);

        if (sort.is_signed && sort.bits < 64 && (bits >> (sort.bits - 1)) != 0) {
            return std::to_string(static_cast<int64_t>(bits) - (int64_t(1) << sort.bits));
        }

        return sort.is_signed ? std::to_string(static_cast<int64_t>(bits)) : std::to_string(bits);
    }

    std::string printed(TermStore &store, term_id_t term)
    {
        Proof::Context context(store);
        const term_id_t value = context.normalize(term);

        REQUIRE(store.is_constant(value));

        if (store.at(value).sort.is_bool()) {
            return value == store.true_term() ? "1" : "0";
        }

        return store.render(value);
    }

    // the rows `row_0()` .. as the compiled program prints them, then as laws: each value the program
    // printed is proven, and each of them plus one is refuted
    void agrees_with_the_kernel(const std::string &rows, size_t count, const char *name)
    {
        EchoTests::ScopedProject project("proof", name);

        {
            std::ofstream source(project.root() / "rows.eco");
            source << rows;

            std::ofstream main(project.root() / "main.eco");

            for (size_t row = 0; row < count; row++) {
                main << fmt::format("echo row_{}();\n", row);
            }
        }

        const EchoTests::ProcessResult ran = project.echoc("run main.eco rows.eco");

        INFO(ran.output.substr(0, 2000));
        REQUIRE(ran.exit_code == 0);

        std::vector<std::string> printed;
        std::string line;

        for (char c : ran.output) {
            if (c == '\n') {
                printed.push_back(line);
                line.clear();
            }
            else if (c != '\r') {
                line += c;
            }
        }

        REQUIRE(printed.size() == count);

        // what the program printed, as laws the kernel proves by evaluating the model
        {
            std::ofstream laws(project.root() / "laws.eco");

            for (size_t row = 0; row < count; row++) {
                laws << fmt::format("law row_{0}_agrees() => row_{0}() == {1};\n", row, printed[row]);
            }
        }

        const EchoTests::ProcessResult proven = project.echoc("prove rows.eco laws.eco");

        INFO(proven.output.substr(0, 4000));
        REQUIRE(proven.exit_code == 0);
        REQUIRE(proven.output.find(fmt::format("{} laws proven", count)) != std::string::npos);

        // and one off, which the kernel's evaluator refutes
        {
            std::ofstream laws(project.root() / "laws.eco");

            for (size_t row = 0; row < count; row++) {
                laws << fmt::format("law row_{0}_agrees() => row_{0}() == {1} + 1;\n", row, printed[row]);
            }
        }

        const EchoTests::ProcessResult refuted = project.echoc("prove rows.eco laws.eco");
        size_t refutations = 0;

        for (size_t at = refuted.output.find("LawRefuted"); at != std::string::npos; at = refuted.output.find("LawRefuted", at + 1)) {
            refutations++;
        }

        INFO(refuted.output.substr(0, 4000));
        REQUIRE(refuted.exit_code != 0);
        REQUIRE(refutations == count);
    }
}

TEST_CASE("the kernel folds an integer operation to what the compiled program prints", "[proof][differential]")
{
    TermStore store;
    std::string program;
    std::vector<std::string> expected;
    std::vector<term_id_t> evaluated;

    const auto expect = [&](term_id_t term) {
        evaluated.push_back(term);
        expected.push_back(printed(store, term));
    };

    const std::vector<std::pair<Op, const char *>> binary = {
        { Op::t_add, "+" },     { Op::t_sub, "-" },    { Op::t_mul, "*" },
        { Op::t_bit_and, "&" }, { Op::t_bit_or, "|" }, { Op::t_bit_xor, "^" },
        { Op::t_eq, "==" },     { Op::t_lt, "<" },     { Op::t_le, "<=" },
    };

    const Sort wide = Sort::integer(64, true);
    const Sort narrow = Sort::integer(8, false);

    for (const Width &width : k_widths) {
        program += fmt::format("function pair_{0}({0} $a, {0} $b) : void\n{{\n", width.name);

        for (const auto &[op, symbol] : binary) {
            program += fmt::format("    echo $a {} $b;\n", symbol);
        }

        // defined only for some operands, so called only with those: `run` is a debug build and the
        // rest stop the program
        program += fmt::format(
            "}}\n\nfunction partial_{0}({0} $a, {0} $b) : void\n{{\n    echo $a / $b;\n    echo $a % $b;\n"
            "}}\n\nfunction shifted_{0}({0} $a, {0} $b) : void\n{{\n    echo $a << $b;\n    echo $a >> $b;\n",
            width.name
        );

        program += fmt::format(
            "}}\n\nfunction single_{0}({0} $a) : void\n{{\n"
            "    echo -$a;\n    echo ~$a;\n    echo $a as int64;\n    echo $a as uint8;\n}}\n\n",
            width.name
        );
    }

    for (const Width &width : k_widths) {
        const std::vector<uint64_t> edges = edges_of(width.sort);

        for (uint64_t a : edges) {
            const term_id_t left = store.integer(a, width.sort);

            for (uint64_t b : edges) {
                const term_id_t right = store.integer(b, width.sort);

                program += fmt::format(
                    "{{ {0} $a = {1}; {0} $b = {2}; pair_{0}($a, $b); }}\n",
                    width.name, spelled(store, a, width.sort), spelled(store, b, width.sort)
                );

                for (const auto &[op, symbol] : binary) {
                    const bool compares = op == Op::t_eq || op == Op::t_lt || op == Op::t_le;

                    expect(store.op(op, compares ? Sort::boolean() : width.sort, { left, right }));
                }

                const uint64_t lowest = uint64_t(1) << (width.sort.bits - 1);
                const bool overflows = width.sort.is_signed && a == lowest && b == width.sort.mask();

                if (b != 0 && !overflows) {
                    program += fmt::format(
                        "{{ {0} $a = {1}; {0} $b = {2}; partial_{0}($a, $b); }}\n",
                        width.name, spelled(store, a, width.sort), spelled(store, b, width.sort)
                    );

                    expect(store.op(Op::t_div, width.sort, { left, right }));
                    expect(store.op(Op::t_rem, width.sort, { left, right }));
                }
            }

            for (uint64_t count : { uint64_t(0), uint64_t(1), uint64_t(width.sort.bits - 1) }) {
                const term_id_t by = store.integer(count, width.sort);

                program += fmt::format(
                    "{{ {0} $a = {1}; {0} $b = {2}; shifted_{0}($a, $b); }}\n",
                    width.name, spelled(store, a, width.sort), spelled(store, count, width.sort)
                );

                expect(store.op(Op::t_shl, width.sort, { left, by }));
                expect(store.op(Op::t_shr, width.sort, { left, by }));
            }

            program += fmt::format(
                "{{ {0} $a = {1}; single_{0}($a); }}\n", width.name, spelled(store, a, width.sort));

            expect(store.op(Op::t_neg, width.sort, { left }));
            expect(store.op(Op::t_bit_not, width.sort, { left }));
            expect(store.op(Op::t_cast, wide, { left }));
            expect(store.op(Op::t_cast, narrow, { left }));
        }
    }

    EchoTests::ScopedProject project("proof", "differential");

    {
        std::ofstream source(project.root() / "main.eco");
        source << program;
    }

    const EchoTests::ProcessResult result = project.echoc("run main.eco");

    INFO(result.output.substr(0, 2000));
    REQUIRE(result.exit_code == 0);

    std::vector<std::string> lines;
    std::string line;

    for (char c : result.output) {
        if (c == '\n') {
            lines.push_back(line);
            line.clear();
        }
        else if (c != '\r') {
            line += c;
        }
    }

    REQUIRE(lines.size() == expected.size());

    for (size_t i = 0; i < expected.size(); i++) {
        INFO("line " << i);
        REQUIRE(lines[i] == expected[i]);
    }

    // the third account: Core's own evaluator, on the same closed terms
    const std::filesystem::path kernel = Compiler::law_kernel_path();
    REQUIRE_FALSE(kernel.empty());

    Compiler::KernelStatement statement(store);
    std::string evals = "(echo-core 1)\n";

    for (term_id_t term : evaluated) {
        evals += "(eval " + statement.closed_term(term) + ")\n";
    }

    const Compiler::CapturedProcess answered = Compiler::run_captured({ kernel.string(), "eval" }, 0, {}, {}, evals);
    REQUIRE(answered.exit_code == 0);

    std::vector<std::string> values;
    std::string value;

    for (char c : answered.stdout_text) {
        if (c == '\n') {
            values.push_back(value);
            value.clear();
        }
        else if (c != '\r') {
            value += c;
        }
    }

    REQUIRE(values.size() == evaluated.size());

    for (size_t i = 0; i < evaluated.size(); i++) {
        INFO("value " << i << ": " << statement.closed_term(evaluated[i]));
        REQUIRE(as_printed(values[i], store.at(evaluated[i]).sort) == lines[i]);
    }
}

// a container is read through its model, which is trusted. every row builds one by a random run of the
// operations the stdlib marks, and reads one value back: the compiled program prints it, and the kernel
// has to prove a law that says so, and refute one that says something else
TEST_CASE("the model of a container answers what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261202);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };
    const auto element = [&]() { return static_cast<int64_t>(pick(41)) - 20; };

    std::string rows;
    size_t count = 0;

    for (size_t row = 0; row < 24; row++) {
        std::string body;
        size_t length = pick(4);

        if (length == 0 && pick(2) == 0) {
            body += "    array<int32> $a = array<int32>();\n";
        }
        else {
            body += "    array<int32> $a = [";

            for (size_t i = 0; i < length; i++) {
                body += fmt::format("{}{}", i == 0 ? "" : ", ", element());
            }

            body += length == 0 ? "1];\n    $a->pop();\n" : "];\n";
        }

        for (size_t step = 0, steps = 3 + pick(6); step < steps; step++) {
            switch (pick(6)) {
                case 0: body += fmt::format("    $a->push({});\n", element()); length++; break;
                case 1: body += fmt::format("    $a[] = {};\n", element()); length++; break;
                case 2: if (length > 0) { body += "    $a->pop();\n"; length--; } break;
                case 3:
                case 4: if (length > 0) { body += fmt::format("    $a[{}] = {};\n", pick(length), element()); } break;
                default:
                    if (pick(4) == 0) {
                        body += "    $a->clear();\n";
                        length = 0;
                    }
                    else {
                        body += fmt::format("    $a->reserve({});\n", length + 4);
                    }
                    break;
            }
        }

        if (length == 0) {
            body += "    return $a->count() as int32;\n";
        }
        else {
            switch (pick(3)) {
                case 0: body += fmt::format("    return $a[{}];\n", pick(length)); break;
                case 1: body += "    return $a->pop();\n"; break;
                default: body += fmt::format("    return $a->get({}) + ($a->count() as int32);\n", pick(length)); break;
            }
        }

        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    for (size_t row = 0; row < 8; row++) {
        std::string body = "    fixed_array<int32, 4> $f = fixed_array<int32, 4>();\n";

        for (size_t step = 0, steps = 2 + pick(4); step < steps; step++) {
            body += fmt::format("    $f[{}] = {};\n", pick(4), element());
        }

        body += fmt::format("    return $f[{}] + ($f->count() as int32);\n", pick(4));
        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    agrees_with_the_kernel(rows, count, "containers");
}

// text is read as its bytes: every row starts from a literal, runs pushes, appends, concatenations,
// substrings, reserves and clears, and reads one value back, a byte, the size, `==` or `<`, which the kernel has
// to prove the program prints
TEST_CASE("the model of text answers what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261208);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };
    const auto word = [&]() {
        std::string text;

        for (size_t i = 0, n = pick(4); i < n; i++) {
            text += static_cast<char>('a' + pick(6));
        }

        return text;
    };

    std::string rows;
    size_t count = 0;

    for (size_t row = 0; row < 24; row++) {
        std::string bytes = word();
        std::string body = fmt::format("    string $s = '{}';\n", bytes);

        for (size_t step = 0, steps = 2 + pick(5); step < steps; step++) {
            switch (pick(6)) {
                case 0: {
                    const char b = static_cast<char>('a' + pick(6));
                    body += fmt::format("    $s->push({});\n", static_cast<int>(b));
                    bytes += b;
                    break;
                }
                case 1: {
                    const std::string tail = word();
                    body += fmt::format("    $s->append('{}');\n", tail);
                    bytes += tail;
                    break;
                }
                case 2: {
                    const std::string tail = word();
                    body += fmt::format("    $s = $s->concat('{}');\n", tail);
                    bytes += tail;
                    break;
                }
                case 3:
                case 4: {
                    const size_t from = pick(bytes.size() + 1);
                    const size_t n = pick(bytes.size() - from + 1);
                    body += fmt::format("    $s = $s->sub({}, {});\n", from, n);
                    bytes = bytes.substr(from, n);
                    break;
                }
                default:
                    if (pick(4) == 0) {
                        body += "    $s->clear();\n";
                        bytes.clear();
                    }
                    else {
                        body += fmt::format("    $s->reserve({});\n", bytes.size() + 8);
                    }
                    break;
            }
        }

        switch (bytes.empty() ? 1 + pick(3) : pick(4)) {
            case 0: body += fmt::format("    return $s->byte({}) as int32;\n", pick(bytes.size())); break;
            case 1: body += "    return $s->size() as int32;\n"; break;
            case 2: {
                const std::string against = pick(2) == 0 ? bytes : word();
                body += fmt::format("    if ($s == '{}') {{\n        return 1;\n    }}\n    return 0;\n", against);
                break;
            }
            default: {
                // the order, from either side: the same bytes, a prefix or another word
                const std::string against = pick(3) == 0 ? bytes : pick(2) == 0 ? bytes.substr(0, pick(bytes.size() + 1)) : word();
                const std::string test = pick(2) == 0 ? fmt::format("$s < '{}'", against) : fmt::format("'{}' < $s", against);
                body += fmt::format("    if ({}) {{\n        return 1;\n    }}\n    return 0;\n", test);
                break;
            }
        }

        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    agrees_with_the_kernel(rows, count, "text");
}

TEST_CASE("the reading of a loop answers what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261203);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };
    const auto small = [&]() { return static_cast<int64_t>(pick(21)) - 10; };
    const char *ops[] = { "+", "-", "^" };

    // a helper that writes through its parameter, so a row can change a local by lending it
    std::string rows = "function nudge(int32& $x, int32 $k) : void\n{\n    $x = $x * 2 - $k;\n}\n\n";
    size_t count = 0;

    for (size_t row = 0; row < 24; row++) {
        const size_t rounds = pick(10);
        const bool counted = pick(2) == 0;
        std::string round;

        if (pick(3) == 0) {
            round += fmt::format("        if ($i == {}) {{\n            break;\n        }}\n", pick(rounds + 2));
        }

        if (counted && pick(3) == 0) {
            round += fmt::format("        if ($i % 3 == {}) {{\n            continue;\n        }}\n", pick(3));
        }

        round += fmt::format("        $a = $a {} ($b + $i);\n", ops[pick(3)]);

        if (pick(2) == 0) {
            round += "        nudge($b, $i);\n";
        }

        if (pick(4) == 0) {
            round += fmt::format("        if ($a > {}) {{\n            return $a - $b;\n        }}\n", pick(40));
        }

        std::string body = fmt::format("    int32 $a = {};\n    int32 $b = {};\n", small(), small());

        if (counted) {
            body += fmt::format("\n    for (int32 $i = 0; $i < {}; $i = $i + 1) {{\n{}    }}\n", rounds, round);
        }
        else {
            body += fmt::format("    int32 $i = 0;\n\n    while ($i < {}) {{\n{}        $i = $i + 1;\n    }}\n", rounds, round);
        }

        body += "\n    return $a + $b;\n";
        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    for (size_t row = 0; row < 8; row++) {
        std::string body = "    array<int32> $xs = [";

        for (size_t i = 0, length = 1 + pick(4); i < length; i++) {
            body += fmt::format("{}{}", i == 0 ? "" : ", ", small());
        }

        body += fmt::format("];\n    int32 $s = {};\n\n", small());
        body += "    foreach ($xs as $k => $x) {\n        $s = $s * 3 - $x + ($k as int32);\n    }\n\n    return $s;\n";
        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    agrees_with_the_kernel(rows, count, "loops");
}
