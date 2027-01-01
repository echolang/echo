#include <catch2/catch_test_macros.hpp>

#include <Compiler/HostTool.h>
#include <Compiler/KernelStatement.h>
#include <Compiler/LawCertification.h>
#include <Proof/ProofContext.h>
#include <Proof/ProofTerm.h>

#include <fmt/core.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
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
    // printed is proven, and each of them plus one is refuted. `owed` is the obligations the rows' types
    // add, proven beside them
    void agrees_with_the_kernel(const std::string &rows, size_t count, const char *name, size_t owed = 0)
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
        REQUIRE(proven.output.find(fmt::format("{} laws proven", count + owed)) != std::string::npos);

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
                "{{ {0} $a = {1}; single_{0}($a); }}\n",
                width.name, spelled(store, a, width.sort)
            );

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

// the linear rule reads a division by a literal through its parts, a shift or a mask by a literal as
// the division, remainder or product it computes, and an unsigned value narrowed and widened back as a
// remainder. each reading is an equation the kernel takes as a fact; here the compiled program and
// Core's evaluator both say it holds at the edges of every width
TEST_CASE("the readings of a division, a shift, a mask and a cast hold where the compiled program runs them", "[proof][differential]")
{
    TermStore store;
    std::string program;
    std::vector<term_id_t> readings;

    const std::vector<Width> unsigned_widths = { k_widths[1], k_widths[3], k_widths[5], k_widths[7] };

    for (const Width &width : unsigned_widths) {
        const Sort sort = width.sort;

        for (uint64_t a : edges_of(sort)) {
            const term_id_t x = store.integer(a, sort);

            for (uint64_t c : { uint64_t(3), uint64_t(7), uint64_t(10) }) {
                const term_id_t by = store.integer(c, sort);
                const term_id_t q = store.op(Op::t_div, sort, { x, by });
                const term_id_t r = store.op(Op::t_rem, sort, { x, by });

                program += fmt::format(
                    "{{ {0} $a = {1}; echo $a - {2} * ($a / {2}) == $a % {2}; echo $a % {2} < {2}; echo {2} * ($a / {2}) <= $a; }}\n",
                    width.name, spelled(store, a, sort), c
                );

                readings.push_back(store.eq(store.op(Op::t_sub, sort, { x, store.op(Op::t_mul, sort, { by, q }) }), r));
                readings.push_back(store.op(Op::t_lt, Sort::boolean(), { r, by }));
                readings.push_back(store.op(Op::t_le, Sort::boolean(), { store.op(Op::t_mul, sort, { by, q }), x }));
            }

            for (uint64_t k : { uint64_t(0), uint64_t(1), uint64_t(3), uint64_t(sort.bits - 1) }) {
                const term_id_t count = store.integer(k, sort);
                const term_id_t power = store.integer(uint64_t(1) << k, sort);
                const term_id_t mask = store.integer((uint64_t(1) << k) - 1, sort);

                program += fmt::format(
                    "{{ {0} $a = {1}; echo ($a >> {2}) == $a / {3}; echo ($a << {2}) == {3} * $a; echo ($a & {4}) == $a % {3}; }}\n",
                    width.name, spelled(store, a, sort), k, uint64_t(1) << k, (uint64_t(1) << k) - 1
                );

                readings.push_back(store.eq(store.op(Op::t_shr, sort, { x, count }), store.op(Op::t_div, sort, { x, power })));
                readings.push_back(store.eq(store.op(Op::t_shl, sort, { x, count }), store.op(Op::t_mul, sort, { power, x })));
                readings.push_back(store.eq(store.op(Op::t_bit_and, sort, { x, mask }), store.op(Op::t_rem, sort, { x, power })));
            }
        }
    }

    // narrowed to a smaller unsigned width and widened back, a value is its remainder by that width's
    // top. from an unsigned width that is the reading itself; from a signed one the same holds of its
    // bits, the source read at 64 bits as its sign extends
    const Sort word = Sort::integer(64, false);

    for (const Width &from : k_widths) {
        for (const Width &to : unsigned_widths) {
            if (to.sort.bits >= from.sort.bits) {
                continue;
            }

            const uint64_t top = uint64_t(1) << to.sort.bits;

            for (uint64_t a : edges_of(from.sort)) {
                const term_id_t x = store.integer(a, from.sort);
                const term_id_t narrowed = store.op(Op::t_cast, to.sort, { x });

                if (!from.sort.is_signed) {
                    program += fmt::format(
                        "{{ {0} $a = {1}; echo ($a as {2}) as {0} == $a % {3}; }}\n",
                        from.name, spelled(store, a, from.sort), to.name, top
                    );

                    readings.push_back(store.eq(
                        store.op(Op::t_cast, from.sort, { narrowed }),
                        store.op(Op::t_rem, from.sort, { x, store.integer(top, from.sort) })
                    ));
                }
                else {
                    program += fmt::format(
                        "{{ {0} $a = {1}; echo ($a as {2}) as uint64 == ($a as uint64) % {3}; }}\n",
                        from.name, spelled(store, a, from.sort), to.name, top
                    );

                    readings.push_back(store.eq(
                        store.op(Op::t_cast, word, { narrowed }),
                        store.op(Op::t_rem, word, { store.op(Op::t_cast, word, { x }), store.integer(top, word) })
                    ));
                }
            }
        }
    }

    EchoTests::ScopedProject project("proof", "readings");

    {
        std::ofstream source(project.root() / "main.eco");
        source << program;
    }

    const EchoTests::ProcessResult result = project.echoc("run main.eco");

    INFO(result.output.substr(0, 2000));
    REQUIRE(result.exit_code == 0);

    // a boolean prints as 1 or 0, and every reading has to print 1
    size_t lines = 0;
    std::string line;

    for (char c : result.output) {
        if (c == '\n') {
            CHECK(line == "1");
            line.clear();
            lines++;
        }
        else if (c != '\r') {
            line += c;
        }
    }

    REQUIRE(lines == readings.size());

    const std::filesystem::path kernel = Compiler::law_kernel_path();
    REQUIRE_FALSE(kernel.empty());

    Compiler::KernelStatement statement(store);
    std::string evals = "(echo-core 1)\n";

    for (term_id_t term : readings) {
        evals += "(eval " + statement.closed_term(term) + ")\n";
    }

    const Compiler::CapturedProcess answered = Compiler::run_captured({ kernel.string(), "eval" }, 0, {}, {}, evals);
    REQUIRE(answered.exit_code == 0);

    size_t held = 0;
    size_t at = 0;

    while ((at = answered.stdout_text.find("true", at)) != std::string::npos) {
        held++;
        at += 4;
    }

    CHECK(held == readings.size());
}

// a signed value is read as the integer its bits mean, and a division of one by a positive literal
// truncates: the parts' bounds hold whatever the dividend is, and their relation to it once its sign
// is known. each reading the kernel takes as a fact holds here at the edges of every signed width,
// negative dividends included, compiled and in Core
TEST_CASE("the signed readings of a division and a cast hold where the compiled program runs them", "[proof][differential]")
{
    TermStore store;
    std::string program;
    std::vector<term_id_t> readings;

    const std::vector<Width> signed_widths = { k_widths[0], k_widths[2], k_widths[4], k_widths[6] };
    const Sort wide = Sort::integer(64, true);

    for (const Width &width : signed_widths) {
        const Sort sort = width.sort;
        const uint64_t top_bit = uint64_t(1) << (sort.bits - 1);
        const uint64_t mask = sort.mask();

        // the lowest, one above it, -1, 0, 1, one below the top, the top, and two from the middle
        const std::vector<uint64_t> edges = {
            top_bit, top_bit + 1, mask, 0, 1, top_bit - 2, top_bit - 1, mask - 6, 7,
        };

        std::vector<uint64_t> divisors = { 1, 3, 7, 10, 100 };

        for (uint64_t big : { uint64_t(1000), uint64_t(1000000000) }) {
            if (big < top_bit) {
                divisors.push_back(big);
            }
        }

        const term_id_t zero = store.integer(0, sort);

        for (uint64_t a : edges) {
            const term_id_t x = store.integer(a, sort);

            for (uint64_t c : divisors) {
                const uint64_t quotient_top = (top_bit - 1) / c;
                const uint64_t quotient_low = (uint64_t(0) - top_bit / c) & mask;
                const uint64_t below = (uint64_t(0) - c) & mask;

                const term_id_t by = store.integer(c, sort);
                const term_id_t q = store.op(Op::t_div, sort, { x, by });
                const term_id_t r = store.op(Op::t_rem, sort, { x, by });
                const term_id_t m = store.op(Op::t_mul, sort, { by, q });
                const term_id_t left = store.op(Op::t_sub, sort, { x, m });
                const term_id_t negative = store.op(Op::t_lt, Sort::boolean(), { x, zero });

                program += fmt::format(
                    "{{ {0} $a = {1}; {0} $c = {2}; {0} $top = {3}; {0} $low = {4}; {0} $below = {5};\n"
                    "  echo $a / $c <= $top; echo $low <= $a / $c; echo $a % $c < $c; echo $below < $a % $c;\n"
                    "  echo $a < 0 || (0 <= $a / $c && $c * ($a / $c) <= $a && $a - $c * ($a / $c) == $a % $c);\n"
                    "  echo !($a < 0) || ($a / $c <= 0 && $a <= $c * ($a / $c) && $a - $c * ($a / $c) == $a % $c); }}\n",
                    width.name, spelled(store, a, sort), spelled(store, c, sort), spelled(store, quotient_top, sort),
                    spelled(store, quotient_low, sort), spelled(store, below, sort)
                );

                readings.push_back(store.op(Op::t_le, Sort::boolean(), { q, store.integer(quotient_top, sort) }));
                readings.push_back(store.op(Op::t_le, Sort::boolean(), { store.integer(quotient_low, sort), q }));
                readings.push_back(store.op(Op::t_lt, Sort::boolean(), { r, by }));
                readings.push_back(store.op(Op::t_lt, Sort::boolean(), { store.integer(below, sort), r }));
                readings.push_back(store.op(Op::t_or, Sort::boolean(), {
                    negative,
                    store.op(Op::t_and, Sort::boolean(), {
                        store.op(Op::t_le, Sort::boolean(), { zero, q }),
                        store.op(Op::t_and, Sort::boolean(), {
                            store.op(Op::t_le, Sort::boolean(), { m, x }),
                            store.eq(left, r),
                        }),
                    }),
                }));
                readings.push_back(store.op(Op::t_or, Sort::boolean(), {
                    store.negate(negative),
                    store.op(Op::t_and, Sort::boolean(), {
                        store.op(Op::t_le, Sort::boolean(), { q, zero }),
                        store.op(Op::t_and, Sort::boolean(), {
                            store.op(Op::t_le, Sort::boolean(), { x, m }),
                            store.eq(left, r),
                        }),
                    }),
                }));
            }

            // a cast of a value that fits keeps it: widened and narrowed back, and reinterpreted as
            // unsigned where it is not negative
            const Width &as_unsigned = k_widths[(&width - &signed_widths[0]) * 2 + 1];
            const term_id_t widened = store.op(Op::t_cast, wide, { x });
            const term_id_t unsigned_view = store.op(Op::t_cast, as_unsigned.sort, { x });

            program += fmt::format(
                "{{ {0} $a = {1}; echo (($a as int64) as {0}) == $a; echo $a < 0 || (($a as {2}) as int64) == ($a as int64); }}\n",
                width.name, spelled(store, a, sort), as_unsigned.name
            );

            readings.push_back(store.eq(store.op(Op::t_cast, sort, { widened }), x));
            readings.push_back(store.op(Op::t_or, Sort::boolean(), {
                store.op(Op::t_lt, Sort::boolean(), { x, zero }),
                store.eq(store.op(Op::t_cast, wide, { unsigned_view }), widened),
            }));
        }
    }

    EchoTests::ScopedProject project("proof", "signed_readings");

    {
        std::ofstream source(project.root() / "main.eco");
        source << program;
    }

    const EchoTests::ProcessResult result = project.echoc("run main.eco");

    INFO(result.output.substr(0, 2000));
    REQUIRE(result.exit_code == 0);

    size_t lines = 0;
    std::string line;

    for (char c : result.output) {
        if (c == '\n') {
            CHECK(line == "1");
            line.clear();
            lines++;
        }
        else if (c != '\r') {
            line += c;
        }
    }

    REQUIRE(lines == readings.size());

    const std::filesystem::path kernel = Compiler::law_kernel_path();
    REQUIRE_FALSE(kernel.empty());

    Compiler::KernelStatement statement(store);
    std::string evals = "(echo-core 1)\n";

    for (term_id_t term : readings) {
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

    REQUIRE(values.size() == readings.size());

    for (size_t i = 0; i < readings.size(); i++) {
        INFO("reading " << i << ": " << statement.closed_term(readings[i]));
        CHECK(values[i] == "true");
    }
}

// a zero divided by anything it is defined at is zero, and a signed shift right by a literal count below
// the sign bit lies between `2^k` times what it answers and `2^k - 1` more, its answer inside the range
// that leaves. both are facts the kernel takes without a search; here the compiled program and Core's
// evaluator both say they hold at the edges of every width, negative values included
TEST_CASE("a zero divided and a signed shift right read as the compiled program runs them", "[proof][differential]")
{
    TermStore store;
    std::string program;
    std::vector<term_id_t> readings;

    for (const Width &width : k_widths) {
        const Sort sort = width.sort;
        const term_id_t zero = store.integer(0, sort);

        for (uint64_t b : edges_of(sort)) {
            if (b == 0) {
                continue;
            }

            const term_id_t by = store.integer(b, sort);

            program += fmt::format(
                "{{ {0} $a = 0; {0} $b = {1}; echo $a / $b == 0; echo $a % $b == 0; }}\n",
                width.name, spelled(store, b, sort)
            );

            readings.push_back(store.eq(store.op(Op::t_div, sort, { zero, by }), zero));
            readings.push_back(store.eq(store.op(Op::t_rem, sort, { zero, by }), zero));
        }

        if (!sort.is_signed) {
            continue;
        }

        const uint64_t mask = sort.mask();

        for (uint64_t a : edges_of(sort)) {
            const term_id_t x = store.integer(a, sort);

            for (uint64_t k : { uint64_t(0), uint64_t(1), uint64_t(3), uint64_t(sort.bits - 2) }) {
                const uint64_t power = uint64_t(1) << k;
                const uint64_t above = (uint64_t(1) << (sort.bits - 1 - k)) - 1;
                const uint64_t below = (uint64_t(0) - (uint64_t(1) << (sort.bits - 1 - k))) & mask;

                const term_id_t q = store.op(Op::t_shr, sort, { x, store.integer(k, sort) });
                const term_id_t p = store.integer(power, sort);
                const term_id_t m = store.op(Op::t_mul, sort, { p, q });

                program += fmt::format(
                    "{{ {0} $a = {1}; {0} $q = $a >> {2}; echo $q <= {3}; echo {4} <= $q; echo {5} * $q <= $a; echo $a <= {5} * $q + {6}; }}\n",
                    width.name, spelled(store, a, sort), k, spelled(store, above, sort), spelled(store, below, sort), power, power - 1
                );

                readings.push_back(store.op(Op::t_le, Sort::boolean(), { q, store.integer(above, sort) }));
                readings.push_back(store.op(Op::t_le, Sort::boolean(), { store.integer(below, sort), q }));
                readings.push_back(store.op(Op::t_le, Sort::boolean(), { m, x }));
                readings.push_back(store.op(Op::t_le, Sort::boolean(), {
                    x, store.op(Op::t_add, sort, { m, store.integer(power - 1, sort) })
                }));
            }
        }
    }

    EchoTests::ScopedProject project("proof", "zero_and_shift_readings");

    {
        std::ofstream source(project.root() / "main.eco");
        source << program;
    }

    const EchoTests::ProcessResult result = project.echoc("run main.eco");

    INFO(result.output.substr(0, 2000));
    REQUIRE(result.exit_code == 0);

    size_t lines = 0;
    std::string line;

    for (char c : result.output) {
        if (c == '\n') {
            CHECK(line == "1");
            line.clear();
            lines++;
        }
        else if (c != '\r') {
            line += c;
        }
    }

    REQUIRE(lines == readings.size());

    const std::filesystem::path kernel = Compiler::law_kernel_path();
    REQUIRE_FALSE(kernel.empty());

    Compiler::KernelStatement statement(store);
    std::string evals = "(echo-core 1)\n";

    for (term_id_t term : readings) {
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

    REQUIRE(values.size() == readings.size());

    for (size_t i = 0; i < readings.size(); i++) {
        INFO("reading " << i << ": " << statement.closed_term(readings[i]));
        CHECK(values[i] == "true");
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

// a call that answers nothing and writes nothing has a value exactly where the program runs it to its end
TEST_CASE("law::defined of a call answering nothing holds where the compiled program returns from it", "[proof][differential]")
{
    const char *functions =
        "function check(int32 $a, int32 $b) : void\n{\n    if ($a == $b) {\n        die('equal');\n    }\n\n"
        "    assert($a < $b + 10);\n}\n"
        "function row(int32 $a, int32 $b) : int32\n{\n    check($a, $b);\n    return 1;\n}\n";

    struct Row
    {
        const char *args;
        bool runs;
    };

    const Row rows[] = { { "1, 2", true }, { "2, 2", false }, { "30, 2", false }, { "-5, 2", true } };
    size_t index = 0;

    for (const Row &row : rows) {
        EchoTests::ScopedProject project("proof", fmt::format("answering_nothing_{}", index++));

        {
            std::ofstream source(project.root() / "row.eco");
            source << functions;

            std::ofstream main(project.root() / "main.eco");
            main << fmt::format("check({});\necho 1;\n", row.args);

            std::ofstream laws(project.root() / "laws.eco");
            laws << fmt::format("law row_defined() => law::defined(check({}));\n", row.args);
        }

        const EchoTests::ProcessResult ran = project.echoc("run main.eco row.eco");

        INFO(row.args);
        INFO(ran.output.substr(0, 2000));
        REQUIRE((ran.exit_code == 0) == row.runs);

        const EchoTests::ProcessResult proven = project.echoc("prove row.eco laws.eco");

        INFO(proven.output.substr(0, 4000));
        const std::string line = "proven  main/laws.eco::row_defined";
        const bool proven_line = proven.output.rfind(line, 0) == 0 || proven.output.find("\n" + line) != std::string::npos;

        REQUIRE((proven.exit_code == 0) == row.runs);
        REQUIRE(proven_line == row.runs);
    }
}

// a zero-filled value is the case whose discriminant is 0, wherever it is declared; a fixed array is
// read at every index; a loop nothing reads after it runs all the same
TEST_CASE("a zero, a fixed array and an unread loop answer what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261221);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };

    std::string rows =
        "enum Shade : int32\n{\n    case dark = 3;\n    case none = 0;\n    case light = 5;\n}\n\n"
        "struct Held\n{\n    public Shade $shade;\n    public int32 $n;\n}\n\n";
    size_t count = 0;

    rows += fmt::format("function row_{}() : int32\n{{\n    Held $h;\n    return $h->shade->value() + $h->n;\n}}\n\n", count++);

    for (const size_t length : { 1, 2, 5, 8, 13 }) {
        for (size_t row = 0; row < 3; row++) {
            std::string body = fmt::format("    fixed_array<int32, {0}> $f = fixed_array<int32, {0}>();\n", length);

            for (size_t step = 0, steps = 2 + pick(5); step < steps; step++) {
                body += fmt::format("    $f[{}] = {};\n", pick(length), static_cast<int>(pick(90)) - 40);
            }

            body += fmt::format("    return $f[{}] + $f[{}];\n", pick(length), length - 1);
            rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
        }
    }

    rows += fmt::format(
        "function row_{}() : int32\n{{\n    int32 $i = 0;\n\n    while ($i < 4) {{\n        law::invariant($i <= 4);\n"
        "        $i = $i + 1;\n    }}\n\n    return 9;\n}}\n\n",
        count++
    );

    // a match's arm arrives at the optional the match answers, wherever that goes
    rows +=
        "enum Pick { case none; case some; }\n\n"
        "function weigh(int8? $x) : int32\n{\n    if ($x == null) { return 9; }\n    return 3;\n}\n\n";

    for (const char *unit : { "none", "some" }) {
        rows += fmt::format(
            "function row_{}() : int32\n{{\n    Pick $p = Pick::{};\n"
            "    return weigh(match ($p) {{ .none => null, .some => (2 as int8), }});\n}}\n\n",
            count++,
            unit
        );
        rows += fmt::format(
            "function row_{}() : int32\n{{\n    Pick $p = Pick::{};\n"
            "    int8? $x = match ($p) {{ .none => null, .some => (2 as int8), }};\n    return $x ?? -1;\n}}\n\n",
            count++,
            unit
        );
    }

    agrees_with_the_kernel(rows, count, "zero_fixed_unread");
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

// the text a program is built in: what each step leaves, a take that empties it, and the first place a
// byte is, over runs that stay inside the value and runs that move to the heap
TEST_CASE("the model of a text builder answers what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261221);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };
    const auto word = [&](size_t longest) {
        std::string text;

        for (size_t i = 0, n = pick(longest + 1); i < n; i++) {
            text += static_cast<char>('a' + pick(5));
        }

        return text;
    };

    std::string rows;
    size_t count = 0;

    for (size_t row = 0; row < 24; row++) {
        std::string bytes;
        std::string taken;
        std::string body = "    str::text $t = str::text();\n    string $s = '';\n";

        for (size_t step = 0, steps = 3 + pick(6); step < steps; step++) {
            switch (pick(7)) {
                case 0: {
                    const char b = static_cast<char>('a' + pick(5));
                    body += fmt::format("    $t->push({});\n", static_cast<int>(b));
                    bytes += b;
                    break;
                }
                case 1:
                case 2: {
                    const std::string tail = word(row % 3 == 0 ? 20 : 4);
                    body += fmt::format("    $t->append('{}');\n", tail);
                    bytes += tail;
                    break;
                }
                case 3:
                    body += "    $t->append($s);\n";
                    bytes += taken;
                    break;
                case 4:
                    body += "    $s = $t->take();\n";
                    taken = bytes;
                    bytes.clear();
                    break;
                case 5:
                    body += fmt::format("    $t->reserve({});\n", bytes.size() + pick(40));
                    break;
                default:
                    if (pick(3) == 0) {
                        body += "    $t->clear();\n";
                        bytes.clear();
                    }
                    break;
            }
        }

        const int byte = static_cast<int>('a' + pick(6));

        switch (pick(5)) {
            case 0: body += "    return ($t->size() * 100 + $s->size()) as int32;\n"; break;
            case 1:
                body += fmt::format("    if ($t->view() == '{}') {{\n        return 1;\n    }}\n    return 0;\n", pick(2) == 0 ? bytes : word(3));
                break;
            case 2:
                body += fmt::format("    if ($s == '{}') {{\n        return 1;\n    }}\n    return 0;\n", pick(2) == 0 ? taken : word(3));
                break;
            // from past the end answers the size, as from the end does
            case 3:
                body += fmt::format("    return $t->view()->index_of({}, {}) as int32;\n", byte, pick(bytes.size() + 3));
                break;
            default:
                body += fmt::format("    $t->append($s);\n    string $u = $t->take();\n"
                    "    return ($u->view()->index_of({}, {}) * 100 + $t->size()) as int32;\n",
                    byte, pick(bytes.size() + taken.size() + 1)
                );
                break;
        }

        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    agrees_with_the_kernel(rows, count, "text_builder");
}

// a substring, a window or a window's element past its end stops a debug build, and has no value in the
// model: a law reading one owes its bounds, where take and drop alone would saturate and a window would
// read the storage behind it
TEST_CASE("a model operation past its end has no value where the compiled program stops", "[proof][differential]")
{
    // a row's body over `$a`, and the elements the program and the law hand it
    struct Row
    {
        const char *body;
        const char *elements;
    };

    const Row rows[] = {
        { "return $a->sub(1, 5)->count() as int32;", "1, 2" },
        { "return $a->sub(9, 0)->count() as int32;", "1, 2" },
        { "slice<int32> $w = $a->sub(0, 2);\n    return $w[3];", "1, 2, 3, 4" },
        { "slice<int32> $w = $a->sub(1, 2);\n    return $w[2];", "1, 2, 3, 4" },
        { "string $s = 'ab';\n    return $s->sub(1, 5)->size() as int32 + $a[0];", "1, 2" },
        { "string $s = 'abc';\n    return $s->sub(4, 0)->size() as int32 + $a[0];", "1, 2" },
    };

    size_t index = 0;

    for (const Row &row : rows) {
        EchoTests::ScopedProject project("proof", fmt::format("bounds_{}", index++));
        const size_t count = std::count(row.elements, row.elements + std::strlen(row.elements), ',') + 1;

        {
            std::ofstream source(project.root() / "row.eco");
            source << fmt::format("function row(slice<int32> $a) : int32\n{{\n    {}\n}}\n", row.body);

            std::ofstream main(project.root() / "main.eco");
            main << fmt::format("array<int32> $x = [{}];\necho row($x->sub());\n", row.elements);

            std::ofstream laws(project.root() / "laws.eco");
            laws << fmt::format("law row_defined(slice<int32> $a) where $a->count() == {} => row($a) == row($a);\n", count);
        }

        const EchoTests::ProcessResult ran = project.echoc("run main.eco row.eco");

        INFO(row.body);
        INFO(ran.output.substr(0, 2000));
        REQUIRE(ran.exit_code != 0);

        const EchoTests::ProcessResult proven = project.echoc("prove row.eco laws.eco");

        INFO(proven.output.substr(0, 4000));
        REQUIRE(proven.exit_code != 0);
        REQUIRE(proven.output.find("LawOperationNotShownDefined") != std::string::npos);
    }
}

TEST_CASE("a prefix of text and the element after it answer what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261220);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };

    std::string rows;
    size_t count = 0;

    for (size_t row = 0; row < 16; row++) {
        std::string a;
        std::string b;

        for (size_t i = 0, n = 1 + pick(5); i < n; i++) {
            const char c = static_cast<char>('a' + pick(3));
            a += c;
            b += pick(4) == 0 ? static_cast<char>('a' + pick(3)) : c;
        }

        const size_t i = pick(a.size());
        std::string body = fmt::format("    string $a = '{}';\n    string $b = '{}';\n", a, b);

        // the two sides of the step a byte comparison takes, and a prefix pushed back to the whole
        switch (pick(3)) {
            case 0: body += fmt::format("    if ($a->sub(0, {}) == $b->sub(0, {})) {{\n        return 1;\n    }}\n    return 0;\n", i + 1, i + 1); break;
            case 1:
                body += fmt::format("    if ($a->sub(0, {}) == $b->sub(0, {}) && $a->byte({}) == $b->byte({})) {{\n        return 1;\n    }}\n"
                    "    return 0;\n",
                    i, i, i, i);
                break;
            default:
                body += fmt::format("    string $p = $a->sub(0, {});\n    $p->push($b->byte({}));\n    if ($p == $a) {{\n        return 1;\n    }}\n"
                    "    return 0;\n",
                    a.size() - 1, a.size() - 1);
                break;
        }

        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    agrees_with_the_kernel(rows, count, "prefix");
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

// `push` and `append` are the model's `grow` and `cat`: below the top of a length's sort the element is
// appended, and the program stops long before that. every row grows a string or an array in a loop and
// reads its size and last element back, which the kernel has to prove the program prints
TEST_CASE("growth in the model is the program's below the top of a length", "[proof][differential]")
{
    std::mt19937 random(20261220);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };

    std::string rows;
    size_t count = 0;

    for (size_t row = 0; row < 16; row++) {
        const size_t rounds = 1 + pick(6);
        const bool text = pick(2) == 0;
        const std::string start = text ? fmt::format("    string $s = '{}';\n", std::string(pick(3), 'x'))
                                       : fmt::format("    array<uint8> $s = [{}];\n", pick(2) == 0 ? "" : "7, 8");
        const std::string grown = text && pick(2) == 0 ? "        $s->append('ab');\n" : "        $s->push(($i * 3) as uint8);\n";
        const std::string size = text ? "$s->size()" : "$s->count()";
        const std::string last = text ? fmt::format("$s->byte({} - 1)", size) : fmt::format("$s[{} - 1]", size);

        std::string body = start;
        body += fmt::format("\n    for (usize $i = 0; $i < {}; $i = $i + 1) {{\n{}    }}\n\n", rounds, grown);
        body += fmt::format("    return ({} as int32) * 1000 + ({} as int32);\n", size, last);
        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    agrees_with_the_kernel(rows, count, "growth");
}

// what a push leaves of what was there, read back: a prefix no longer than before, an element below the
// old length, the part past an index, a run joined after it, and a clone, which is the same bytes. the
// facts the theory states about `grow` under `take`, `get`, `drop` and `cat` are about these bodies
TEST_CASE("a grown sequence read back answers what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261221);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };

    std::string rows;
    size_t count = 0;

    for (size_t row = 0; row < 24; row++) {
        std::string bytes(1 + pick(4), 'a');

        for (char &c : bytes) {
            c = static_cast<char>('a' + pick(4));
        }

        const size_t before = bytes.size();
        std::string body = fmt::format("    string $s = '{}';\n", bytes);

        for (size_t i = 0, pushes = 1 + pick(3); i < pushes; i++) {
            const char b = static_cast<char>('a' + pick(4));
            body += fmt::format("    $s->push({});\n", static_cast<int>(b));
            bytes += b;
        }

        if (pick(3) == 0) {
            body += "    $s = $s->clone();\n";
        }

        switch (pick(4)) {
            case 0: {
                const size_t n = pick(before + 1);
                body += fmt::format("    if ($s->sub(0, {}) == '{}') {{\n        return 1;\n    }}\n    return 0;\n", n, bytes.substr(0, n));
                break;
            }
            case 1: body += fmt::format("    return $s->byte({}) as int32;\n", pick(before)); break;
            case 2: {
                const size_t k = pick(before + 1);
                body += fmt::format("    return ($s->sub({}, {})->byte(0) as int32) * 100 + ($s->size() as int32);\n", k, bytes.size() - k);
                break;
            }
            default: {
                const std::string head = pick(2) == 0 ? "" : "xy";
                body += fmt::format("    string $j = '{}';\n    $j->append($s);\n    $j->push(122);\n", head);
                body += fmt::format("    return ($j->size() as int32) * 1000 + ($j->byte({}) as int32);\n", head.size() + pick(bytes.size()));
                break;
            }
        }

        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    agrees_with_the_kernel(rows, count, "grown");
}

// a borrow, a view and a cursor read where nothing has written what they name since they were made: after
// their last read, at a sibling field, or on another branch. each is read as the value it named, which the
// kernel has to prove the program prints
TEST_CASE("a borrow read before what it names changes answers what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261222);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };
    const auto small = [&]() { return static_cast<int64_t>(pick(21)) - 10; };

    std::string rows = "struct Pair\n{\n    public int32 $x;\n    public int32 $y;\n}\n\n"
        "struct Bag\n{\n    public array<int32> $items;\n    public int32 $sum;\n}\n\n";
    size_t count = 0;

    for (size_t row = 0; row < 24; row++) {
        std::string bytes(2 + pick(4), 'a');

        for (char &c : bytes) {
            c = static_cast<char>('a' + pick(6));
        }

        std::string body;

        switch (row % 6) {
            case 0:
                body = fmt::format(
                    "    int32 $n = {};\n    int32& $r = $n;\n    int32 $a = $r * 2 + {};\n    $n = $n + {};\n    return $a + $n;\n",
                    small(), small(), small()
                );
                break;

            case 1:
                body = fmt::format(
                    "    Pair $p = Pair({}, {});\n    int32& $r = $p->x;\n    $p->y = $p->y + $r;\n    return $r * 100 + $p->y;\n",
                    small(), small()
                );
                break;

            case 2:
                body = fmt::format(
                    "    string $s = '{}';\n    string::view $v = $s->view();\n    int32 $c = $v->byte({}) as int32;\n"
                    "    $s->push({});\n    return $c * 100 + ($s->size() as int32);\n",
                    bytes, pick(bytes.size()), 97 + pick(6)
                );
                break;

            case 3: {
                std::string items;

                for (size_t i = 0, length = pick(4); i < length; i++) {
                    items += fmt::format("{}{}", i == 0 ? "" : ", ", small());
                }

                body = fmt::format(
                    "    array<int32> $xs = [{}];\n    int32 $t = 0;\n\n    foreach ($xs as $x) {{\n        $t = $t + $x;\n    }}\n\n"
                    "    $xs->push($t);\n    return $t * 100 + ($xs->count() as int32);\n",
                    items
                );
                break;
            }

            case 4:
                body = fmt::format(
                    "    array<int32> $xs = [{}, {}];\n    Bag $b = Bag($xs, {});\n\n    foreach ($b->items as $x) {{\n        $b->sum = $b->sum * 2 + $x;\n    }}\n\n"
                    "    return $b->sum;\n",
                    small(), small(), small()
                );
                break;

            default:
                body = fmt::format(
                    "    string $s = '{}';\n    int32 $c = 0;\n\n    if ({} > {}) {{\n        string::view $v = $s->view();\n        $c = $v->byte(0) as int32;\n    }}\n"
                    "    else {{\n        $s->push({});\n        $c = $s->byte($s->size() - 1) as int32;\n    }}\n\n    return $c + ($s->size() as int32);\n",
                    bytes, small(), small(), 97 + pick(6)
                );
                break;
        }

        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    agrees_with_the_kernel(rows, count, "borrows");
}

// every node with more than one child, each child leaving a mark: the order the program works them out in,
// which place one names when another changes its index, and what a temporary or a branch does to a write
TEST_CASE("an expression that writes is worked out in the order the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261223);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };

    const std::string shapes =
        "struct Pair\n{\n    public int32 $x;\n    public int32 $y;\n\n"
        "    function add(int32 $a, int32 $b) : int32\n    {\n        $this->x = $this->x * 10 + $a * 3 + $b;\n        return $this->x;\n    }\n}\n\n"
        "struct Walk\n{\n    public usize $i = 0;\n    public array<int32> $a;\n}\n\n"
        "enum Shape\n{\n    case none;\n    case both(int32 $a, int32 $b);\n}\n\n"
        "function mark(int32& $k, int32 $by) : int32\n{\n    $k = $k * 3 + $by;\n    return $k;\n}\n\n"
        "function next(usize& $i) : usize\n{\n    $i = ($i + 1) % 3;\n    return $i;\n}\n\n"
        "function both(usize& $i, int32& $e, int32 $v) : int32\n{\n    $i = ($i + 1) % 3;\n    $e = $v;\n    return $e;\n}\n\n"
        "function put(int32& $e, int32 $v) : int32\n{\n    $e = $e * 10 + $v;\n    return $e;\n}\n\n"
        "function held(const int32& $e, int32 $v) : int32\n{\n    return $e * 10 + $v;\n}\n\n"
        "function copied(int32 $e, int32 $v) : int32\n{\n    return $e * 10 + $v;\n}\n\n"
        "function sized(int32& $k, const string& $s) : int32\n{\n    $k = $k * 3 + ($s->size() as int32);\n    return $k;\n}\n\n"
        "function maybe(int32& $k, int32 $by) : int32?\n{\n    $k = $k * 3 + $by;\n\n    if ($k % 2 == 0) {\n        return null;\n    }\n\n    return $k;\n}\n\n"
        "function all(const array<int32>& $a) : int32\n{\n    return ($a[0] * 31 + $a[1]) * 31 + $a[2];\n}\n\n";

    // a write where a branch may skip it, or to what a waiting argument names, is refused and has no row.
    // `{0}` and `{1}` are small numbers, `{2}` an index. each leaves its marks in `$k`, `$i`, `$a` and `$r`
    const char *const bodies[] = {
        "$r = mark($k, {0}) - mark($k, {1}) * 2;",
        "$r = $k - mark($k, {0}) * 2 + $k;",
        "$r = copied($k, mark($k, {0}));",
        "$r = held($k, {0}) * mark($k, {1}) + held($k, {0});",
        "$r = put($a[$i], mark($k, {0}) + (next($i) as int32));",
        "$r = both($i, $a[$i], {0}) + $a[$i];",
        "$r = put($a[next($i)], next($i) as int32);",
        "$a[next($i)] = (next($i) as int32) + {0};",
        "$a[next($i)] = put($a[$i], {0}) + (next($i) as int32);",
        "Pair $p = Pair(mark($k, {0}), mark($k, {1}));\n    $r = $p->x * 7 + $p->y;",
        "Pair $p = Pair({0}, {1});\n    $r = $p->add($p->x, {0}) * $p->add($p->y, $p->x) + $p->x;",
        "Pair $p = Pair({0}, {1});\n    $p->x = $p->add({0}, $p->y) + $p->x;\n    $r = $p->x;",
        "Walk $w = Walk({2}, [1, 2, 3]);\n    $r = both($w->i, $w->a[$w->i], {0}) + all($w->a);",
        "array<int32> $b = [mark($k, {0}), mark($k, {1}), $k];\n    $r = all($b);",
        "if (mark($k, {0}) % 2 == 0 && $k > {1}) {{\n        $r = 1;\n    }}",
        "if (mark($k, {0}) % 2 == 0 || $k > {1}) {{\n        $r = $k;\n    }}",
        "$r = maybe($k, {0}) ?? $k * {1};",
        "int32 $got = guard maybe($k, {0}) else {{\n        return $k * 2 + 1;\n    }}\n\n    $r = $got + $k;",
        "Shape $s = .both(mark($k, {0}), mark($k, {1}));\n    $r = match ($s) {{\n        .both($x, $y) => $x * 7 + $y,\n        .none => 0,\n    }};",
        "for (int32 $n = mark($k, {0}); $n % 4 != 0; $n = $n + 1) {{\n        $r = $r * 3 + $n + $k;\n\n        if ($n % 4 == 2) {{\n            continue;\n        }}\n\n        $k = $k + 1;\n    }}",
        "$r = sized($k, 'a'->concat('bc')) + $k;",
        "$r = sized($k, 'a'->concat('bc')) * sized($k, 'd'->concat('e')) - $k;",
        "str::text $t;\n    $t->append('abc');\n    $r = ($t->take()->size() as int32) * 10 + ($t->size() as int32);",
        "$r = held($a->pop(), $a->count() as int32) * 10 + ($a->count() as int32);\n    $a->push($r);",
        "array<array<int32>> $b = [[1], [2], [3]];\n    $b[$i]->push(next($i) as int32);\n    $r = ($b[0]->count() * 9 + $b[1]->count() * 3 + $b[2]->count()) as int32;",
        "array<array<int32>> $b = [[1, 2], [3, 4], [5, 6]];\n    $b[next($i)][next($i) % 2] = (next($i) as int32) + {0};\n    $r = $b[0][0] + $b[0][1] * 3 + $b[1][0] * 9 + $b[1][1] * 27 + $b[2][0] * 81 + $b[2][1] * 243;",
        "$r = 0 - (mark($k, {0}) as int64 as int32) + $k;",
        "return mark($k, {0}) * 100 + $k;",
    };

    std::string rows = shapes;
    size_t count = 0;

    for (size_t round = 0; round < 2; round++) {
        for (const char *body : bodies) {
            rows += fmt::format(
                "function row_{}() : int32\n{{\n    int32 $k = {};\n    usize $i = {};\n    int32 $r = 0;\n    array<int32> $a = [4, 5, 6];\n    {}\n"
                "    return (($r * 31 + $k) * 31 + ($i as int32)) * 31 + all($a);\n}}\n\n",
                count++, 1 + pick(5), pick(3), fmt::format(fmt::runtime(body), 1 + pick(7), 1 + pick(7), pick(3))
            );
        }
    }

    agrees_with_the_kernel(rows, count, "order");
}

namespace
{
    // what a borrow, a view or a struct holding one names, as storage that ends or changes under it
    const char *k_borrow_shapes =
        "struct Holder\n{\n    public string::view $v;\n}\n\n"
        "struct Own\n{\n    public string $s;\n    public string::view $v;\n    public int32 $n;\n\n"
        "    function bump() : void\n    {\n        $this->n = $this->n + 1;\n    }\n\n"
        "    function rewrite() : uint8\n    {\n        $this->s->push(120);\n        return $this->v->byte(0);\n    }\n}\n\n"
        "struct D0 { public string::view $v; }\nstruct D1 { public D0 $a; }\nstruct D2 { public D1 $a; }\n"
        "struct D3 { public D2 $a; }\nstruct D4 { public D3 $a; }\nstruct D5 { public D4 $a; }\n"
        "struct D6 { public D5 $a; }\nstruct D7 { public D6 $a; }\nstruct D8 { public D7 $a; }\n"
        "struct D9 { public D8 $a; }\nstruct D10 { public D9 $a; }\nstruct D11 { public D10 $a; }\n"
        "struct D12 { public D11 $a; }\nstruct D13 { public D12 $a; }\nstruct D14 { public D13 $a; }\n"
        "struct D15 { public D14 $a; }\nstruct D16 { public D15 $a; }\nstruct D17 { public D16 $a; }\n"
        "struct D18 { public D17 $a; }\n\n"
        "enum Tree\n{\n    indirect case node(Wrap $w);\n    case leaf(string::view $v);\n}\n\n"
        "struct Wrap\n{\n    public Tree $t;\n}\n\n"
        "function leaf_byte(const Wrap& $w) : int32\n{\n    return match ($w->t) {\n        .leaf($v) => $v->byte(0) as int32,\n        .node($inner) => 0,\n    };\n}\n\n"
        "struct Acc\n{\n    private string $text;\n    private int32 $n;\n\n"
        "    law counted() => $this->n == $this->text->count() as int32;\n\n"
        "    constructor()\n    {\n        $this->text = '';\n        $this->n = 0;\n    }\n\n"
        "    function set1(const string& $b) : void\n    {\n        if ($b->count() > 1000) {\n            return;\n        }\n\n"
        "        $this->n = $b->count() as int32;\n        $this->text = $b;\n    }\n\n"
        "    const function n() : int32\n    {\n        return $this->n;\n    }\n}\n\n"
        "function keep(Holder& $h, const string& $s) : void\n{\n    $h->v = $s->view();\n}\n\n"
        "function stash(Holder& $h, string& $s) : void\n{\n    $h->v = $s->view();\n    $s->push(120);\n}\n\n";

    std::string borrow_text(size_t length, const std::function<size_t(size_t)> &pick)
    {
        std::string bytes(length, 'a');

        for (char &c : bytes) {
            c = static_cast<char>('a' + pick(6));
        }

        return bytes;
    }

    std::string deep_of(const std::string &inner)
    {
        std::string built = inner;

        for (size_t i = 0; i <= 18; i++) {
            built = fmt::format("D{}({})", i, built);
        }

        return built;
    }
}

// each shape read where what it names has not ended or changed since: after a move past the view's last
// read, a temporary's view read inside the expression that made it, a `break` unwinding storage the view
// does not name, a view of a value's own field beside a write to another, a parameter's view of another
// left unwritten, a view deep in structs and through a type cycle, a producer lent distinct storage
TEST_CASE("a borrow whose storage outlives its reads answers what the compiled program does", "[proof][differential]")
{
    std::mt19937 random(20261221);
    const auto pick = [&](size_t below) { return static_cast<size_t>(random() % below); };

    std::string rows = k_borrow_shapes;
    std::string deep_reads;
    size_t count = 0;

    for (size_t i = 0; i < 18; i++) {
        deep_reads += "->a";
    }

    for (size_t row = 0; row < 16; row++) {
        const std::string bytes = borrow_text(2 + pick(4), pick);
        const size_t at = pick(bytes.size());
        std::string body;

        switch (row % 8) {
            case 0:
                body = fmt::format(
                    "    string $s = '{}';\n    string::view $v = $s->view();\n    int32 $c = $v->byte({}) as int32;\n"
                    "    string $t = mv $s;\n    $t->push({});\n    return $c * 100 + ($t->size() as int32);\n",
                    bytes, at, 97 + pick(6)
                );
                break;

            case 1:
                rows += fmt::format("function made_{}() : string\n{{\n    return '{}';\n}}\n\n", count, bytes);
                body = fmt::format("    return made_{}()->view()->byte({}) as int32;\n", count, at);
                break;

            case 2:
                body = fmt::format(
                    "    string $s = '{}';\n    string::view $v = $s->view();\n    int32 $n = 0;\n\n"
                    "    while ($n < 3) {{\n        string $t = 'x';\n        $t->push({});\n        $n = $n + 1;\n\n"
                    "        if ($n == {}) {{\n            break;\n        }}\n    }}\n\n    return $v->byte({}) as int32 * 10 + $n;\n",
                    bytes, 97 + pick(6), 1 + pick(3), at
                );
                break;

            case 3:
                body = fmt::format(
                    "    string $e = 'z';\n    Own $o = Own('{}', $e->view(), {});\n    $o->v = $o->s->view();\n    $o->bump();\n"
                    "    return $o->v->byte({}) as int32 * 100 + $o->n;\n",
                    bytes, pick(9), at
                );
                break;

            case 4:
                body = fmt::format(
                    "    string $s = '{}';\n    string $k = 'k';\n    Holder $h = Holder($k->view());\n    keep($h, $s);\n"
                    "    return $h->v->byte({}) as int32;\n",
                    bytes, at
                );
                break;

            case 5:
                body = fmt::format(
                    "    string $s = '{}';\n    D18 $x = {};\n    int32 $c = $x{}->v->byte({}) as int32;\n    $s->push(120);\n"
                    "    return $c * 100 + ($s->size() as int32);\n",
                    bytes, deep_of("$s->view()"), deep_reads, at
                );
                break;

            case 6:
                body = fmt::format(
                    "    string $s = '{}';\n    Wrap $w = Wrap(Tree::leaf($s->view()));\n    int32 $c = leaf_byte($w);\n    $s->push(120);\n"
                    "    return $c * 100 + ($s->size() as int32);\n",
                    bytes
                );
                break;

            default:
                body = fmt::format(
                    "    string $b = '{}';\n    Acc $a = Acc();\n    $a->set1($b);\n    return $a->n();\n",
                    bytes
                );
                break;
        }

        rows += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count++, body);
    }

    // `Acc`'s constructor, `set1` and its zero value owe its invariant
    agrees_with_the_kernel(rows, count, "borrows_outlived", 3);
}

// the same shapes where the storage ends or changes under a later read: the program prints what it
// wrote, so none of them may be read as what the borrow named when it was made. a storage that certainly ended
// is no program at all, and the prover has to refuse the others on its own
TEST_CASE("a borrow whose storage ends or changes before its read is never proven", "[proof][differential]")
{
    std::string rows = k_borrow_shapes;
    const char *const bodies[] = {
        "    string $s = 'abcdefghijklmnopqrstuvwxyz0123456789';\n    string::view $v = $s->view();\n    string $t = mv $s;\n"
        "    $t->clear();\n    $t->push(120);\n    return $v->byte(0) as int32;\n",
        "    string::view $v = made_long()->view();\n    string $u = 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx';\n    return $v->byte(0) as int32;\n",
        "    string $k = 'k';\n    string::view $v = $k->view();\n\n    while (true) {\n"
        "        string $t = 'abcdefghijklmnopqrstuvwxyz0123456789';\n        $v = $t->view();\n        break;\n    }\n\n"
        "    string $u = 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx';\n    return $v->byte(0) as int32;\n",
        "    string $k = 'k';\n    string::view $v = $k->view();\n    int32 $n = 0;\n\n    while ($n < 2) {\n"
        "        string $t = 'abcdefghijklmnopqrstuvwxyz0123456789';\n        $v = $t->view();\n        $n = $n + 1;\n        continue;\n    }\n\n"
        "    string $u = 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx';\n    return $v->byte(0) as int32;\n",
        "    string $e = 'z';\n    Own $o = Own('ab', $e->view(), 0);\n    $o->v = $o->s->view();\n    return $o->rewrite() as int32;\n",
        "    string $s = 'abcdefghijklmnopqrstuvwxyz0123456789';\n    string $k = 'k';\n    Holder $h = Holder($k->view());\n"
        "    stash($h, $s);\n    return $h->v->byte(0) as int32;\n",
        "    string $s = 'ab';\n    D18 $x = DEEP;\n    $s->clear();\n    $s->push(120);\n    return $x->a->a->a->a->a->a->a->a->a->a->a->a->a->a->a->a->a->a->v->byte(0) as int32;\n",
        "    string $s = 'ab';\n    Wrap $w = Wrap(Tree::leaf($s->view()));\n    $s->clear();\n    $s->push(120);\n    return leaf_byte($w);\n",
        "    string $x = 'ab';\n    Pair2 $a = Pair2();\n    $a->set2($x, $x);\n    return $a->n();\n",
    };

    rows += "function made_long() : string\n{\n    return 'abcdefghijklmnopqrstuvwxyz0123456789';\n}\n\n";

    // a producer of the invariant, whose two borrow parameters a call no law reads may make one
    rows += "struct Pair2\n{\n    private string $text;\n    private int32 $n;\n\n"
        "    law counted() => $this->n == $this->text->count() as int32;\n\n"
        "    constructor()\n    {\n        $this->text = '';\n        $this->n = 0;\n    }\n\n"
        "    function set2(string& $a, const string& $b) : void\n    {\n        if ($b->count() > 1000) {\n            return;\n        }\n\n"
        "        $this->n = $b->count() as int32;\n        $a->push(120);\n        $this->text = $b;\n    }\n\n"
        "    const function n() : int32\n    {\n        return $this->n;\n    }\n}\n\n";
    // a temporary's view, and one of a local a `break` or a `continue` ended
    const auto is_refused = [](size_t row) { return row >= 1 && row <= 3; };
    std::string refused_rows = rows;
    size_t count = 0;
    size_t refused = 0;

    for (const char *body : bodies) {
        std::string text = body;

        if (const size_t at = text.find("DEEP"); at != std::string::npos) {
            text.replace(at, 4, deep_of("$s->view()"));
        }

        std::string &into = is_refused(count) ? refused_rows : rows;
        into += fmt::format("function row_{}() : int32\n{{\n{}}}\n\n", count, text);
        refused += is_refused(count) ? 1 : 0;
        count++;
    }

    {
        EchoTests::ScopedProject project("proof", "borrows_ended");

        {
            std::ofstream source(project.root() / "rows.eco");
            source << refused_rows;
        }

        const EchoTests::ProcessResult ran = project.echoc("run rows.eco");
        size_t found = 0;

        for (size_t at = ran.output.find("DanglingView"); at != std::string::npos; at = ran.output.find("DanglingView", at + 1)) {
            found++;
        }

        INFO(ran.output.substr(0, 6000));
        CHECK(ran.exit_code != 0);
        CHECK(found == refused);
    }

    EchoTests::ScopedProject project("proof", "borrows_stale");

    {
        std::ofstream source(project.root() / "rows.eco");
        source << rows;

        std::ofstream laws(project.root() / "laws.eco");

        for (size_t row = 0; row < count; row++) {
            if (is_refused(row)) {
                continue;
            }

            laws << fmt::format("law row_{0}_agrees() => row_{0}() == row_{0}();\n", row);
        }
    }

    const EchoTests::ProcessResult proven = project.echoc("prove rows.eco laws.eco");

    INFO(proven.output.substr(0, 6000));
    REQUIRE(proven.exit_code != 0);

    for (size_t row = 0; row < count; row++) {
        if (is_refused(row)) {
            continue;
        }

        INFO(row);
        REQUIRE(proven.output.find(fmt::format("unprovable  main/laws.eco::row_{}_agrees\n", row)) != std::string::npos);
    }
}

// past the top the model's `grow` keeps a sequence as it was, a value no run reaches: a container asked
// for half the address space stops the program first
TEST_CASE("a container stops before half the address space, where the model's growth would", "[proof][differential]")
{
    const char *asks[] = {
        "string $s = '';\n$s->reserve(~(0 as usize) >> 1);\n",
        "array<uint8> $a = [];\n$a->reserve((~(0 as usize) >> 1) + 1);\n",
        "stable_array<uint8> $a = stable_array<uint8>();\n$a->reserve((~(0 as usize) >> 1) + 1);\n",
    };

    for (const char *ask : asks) {
        EchoTests::ScopedProject project("proof", "half");

        {
            std::ofstream source(project.root() / "main.eco");
            source << ask << "echo 'reached';\n";
        }

        const EchoTests::ProcessResult ran = project.echoc("run main.eco");

        INFO(ask << ran.output.substr(0, 2000));
        CHECK(ran.exit_code != 0);
        CHECK(ran.output.find("out of memory") != std::string::npos);
        CHECK(ran.output.find("reached") == std::string::npos);
    }
}

// a value the statement writes once and names again: a shared line reads as its expansion, and a name
// read before its definition is refused rather than guessed
TEST_CASE("a shared line reads as the line it stands for", "[proof][differential]")
{
    const std::filesystem::path kernel = Compiler::law_kernel_path();
    REQUIRE_FALSE(kernel.empty());

    const std::string sum = "(o add (i 32 s) (i 32 s) (n (i 32 s) 2) (n (i 32 s) 3))";
    const std::string evals = "(echo-core 1)\n"
        "(eval (o mul (i 32 s) (i 32 s) " + sum + " " + sum + "))\n"
        "(shared (" + sum + " (o mul (i 32 s) (i 32 s) (@ 0) (@ 0))) (eval (o add (i 32 s) (i 32 s) (@ 1) (@ 0))))\n";

    const Compiler::CapturedProcess answered = Compiler::run_captured({ kernel.string(), "eval" }, 0, {}, {}, evals);
    REQUIRE(answered.exit_code == 0);
    REQUIRE(answered.stdout_text == "25\n30\n");

    const std::string unread = "(echo-core 1)\n(shared ((@ 0)) (fn \"f\" () (i 32 s) (@ 0)))\n";
    const Compiler::CapturedProcess refused = Compiler::run_captured({ kernel.string(), "eval" }, 0, {}, {}, unread);
    REQUIRE(refused.exit_code == 2);
}

// `law::defined(e)` is proven exactly where running `e` reaches no stop: a division, an assertion, a loop's
// invariant, `die`, a call that answers nothing, and a requirement whose interface says where it is answered,
// read at a type whose answer stops outside that
TEST_CASE("law::defined holds exactly where the compiled program runs to its end", "[proof][differential]")
{
    struct Row
    {
        const char *functions;
        const char *call;
        bool runs;
    };

    const char *stepper =
        "interface stepper<S>\n{\n    function step(usize $n) : void;\n"
        "    law steps(S $s, usize $n) where $n > 0 => law::defined($s->step($n));\n}\n"
        "struct tenths : stepper<tenths>\n{\n    public uint8 $x;\n\n    public function step(usize $n) : void\n    {\n"
        "        $this->x = $this->x + ((10 / $n) as uint8);\n    }\n}\n"
        "function stepped<C: stepper<C>>(C $s, usize $n) : C\n{\n    $s->step($n);\n    return $s;\n}\n"
        "function row(usize $n) : uint8\n{\n    return stepped(tenths(1), $n)->x;\n}\n";

    const std::string functions[] = {
        "function row(int32 $a, int32 $b) : int32\n{\n    return $a / $b;\n}\n",
        "function row(int32 $a, int32 $b) : int32\n{\n    assert($a < $b);\n    return $a;\n}\n",
        "function row(int32 $a, int32 $b) : int32\n{\n    int32 $i = 0;\n\n    while ($i < $a) {\n"
        "        law::invariant($i <= $a && $a <= $b);\n        $i = $i + 1;\n    }\n\n    return $i;\n}\n",
        "function row(int32 $a, int32 $b) : int32\n{\n    if ($a == $b) {\n        die('equal');\n    }\n\n    return $a;\n}\n",
        "function bump(int32& $x, int32 $by) : void\n{\n    $x = $x + 100 / $by;\n}\n"
        "function row(int32 $a, int32 $b) : int32\n{\n    bump($a, $b);\n    return $a;\n}\n",
        "function row(int32 $a, int32 $b) : int32\n{\n    int32 $i = 0;\n\n    while ($i < $a) {\n"
        "        law::invariant($i <= $a && $a <= $b);\n        $i = $i + 1;\n    }\n\n    return 7;\n}\n",
        "function bump(int32& $x, int32 $by) : void\n{\n    $x = $x + 100 / $by;\n}\n"
        "function row(int32 $a, int32 $b) : int32\n{\n    int32 $unread = $a;\n    bump($unread, $b);\n    return 7;\n}\n",
        // a guard's binding unread: its unwrap() still runs
        "struct odd : contract::unwrappable<int32>\n{\n    public int32 $v;\n\n"
        "    public const function has_value() : bool\n    {\n        return true;\n    }\n\n"
        "    public function unwrap() : int32&\n    {\n        if ($this->v == 0) {\n            die('nothing');\n        }\n\n"
        "        return $this->v;\n    }\n}\n"
        "function row(int32 $a, int32 $b) : int32\n{\n    odd $o = odd($a);\n    int32 $x = guard $o else {\n        return 7;\n    }\n\n"
        "    return $b;\n}\n",
        // a fixed array of one and of two, read at an index the arguments choose, at its end and past it
        "function row(int32 $a, int32 $b) : int32\n{\n    fixed_array<int32, 1> $f = fixed_array<int32, 1>();\n"
        "    $f[0] = $b;\n    return $f[$a as usize];\n}\n",
        "function row(int32 $a, int32 $b) : int32\n{\n    fixed_array<int32, 2> $f = fixed_array<int32, 2>();\n"
        "    $f[0] = $b;\n    $f[1] = $a;\n    return $f[$a as usize] + $f[1];\n}\n",
        // a count wider than what it shifts, which its cast to that type would bring into range
        "function row(uint8 $a, usize $n) : uint8\n{\n    return $a << $n;\n}\n",
        "function row(int16 $a, int64 $n) : int16\n{\n    return $a >> $n;\n}\n",
    };

    const Row rows[] = {
        { functions[0].c_str(), "row(7, 2)", true },
        { functions[0].c_str(), "row(7, 0)", false },
        { functions[0].c_str(), "row(-2147483647 - 1, -1)", false },
        { functions[1].c_str(), "row(1, 2)", true },
        { functions[1].c_str(), "row(2, 1)", false },
        { functions[2].c_str(), "row(3, 5)", true },
        { functions[2].c_str(), "row(5, 3)", false },
        { functions[3].c_str(), "row(1, 2)", true },
        { functions[3].c_str(), "row(2, 2)", false },
        { functions[4].c_str(), "row(1, 3)", true },
        { functions[4].c_str(), "row(1, 0)", false },
        { functions[5].c_str(), "row(3, 5)", true },
        { functions[5].c_str(), "row(5, 3)", false },
        { functions[6].c_str(), "row(1, 3)", true },
        { functions[6].c_str(), "row(1, 0)", false },
        { functions[7].c_str(), "row(1, 3)", true },
        { functions[7].c_str(), "row(0, 3)", false },
        { functions[8].c_str(), "row(0, 3)", true },
        { functions[8].c_str(), "row(1, 3)", false },
        { functions[8].c_str(), "row(-1, 3)", false },
        { functions[9].c_str(), "row(0, 3)", true },
        { functions[9].c_str(), "row(1, 3)", true },
        { functions[9].c_str(), "row(2, 3)", false },
        { functions[9].c_str(), "row(-1, 3)", false },
        { functions[10].c_str(), "row(5, 7)", true },
        { functions[10].c_str(), "row(5, 8)", false },
        { functions[10].c_str(), "row(5, 256)", false },
        { functions[10].c_str(), "row(5, 4294967296)", false },
        { functions[11].c_str(), "row(5, 15)", true },
        { functions[11].c_str(), "row(5, 65536)", false },
        { functions[11].c_str(), "row(5, -65536)", false },
        { stepper, "row(3)", true },
        { stepper, "row(0)", false },
    };

    size_t index = 0;

    for (const Row &row : rows) {
        EchoTests::ScopedProject project("proof", fmt::format("defined_{}", index++));

        {
            std::ofstream source(project.root() / "row.eco");
            source << row.functions;

            std::ofstream main(project.root() / "main.eco");
            main << fmt::format("echo {};\n", row.call);

            std::ofstream laws(project.root() / "laws.eco");
            laws << fmt::format("law row_defined() => law::defined({});\n", row.call);
        }

        const EchoTests::ProcessResult ran = project.echoc("run main.eco row.eco");

        INFO(row.functions << row.call);
        INFO(ran.output.substr(0, 2000));
        REQUIRE((ran.exit_code == 0) == row.runs);

        const EchoTests::ProcessResult proven = project.echoc("prove row.eco laws.eco");

        INFO(proven.output.substr(0, 4000));
        const std::string line = "proven  main/laws.eco::row_defined";
        const bool proven_line = proven.output.rfind(line, 0) == 0 || proven.output.find("\n" + line) != std::string::npos;

        REQUIRE((proven.exit_code == 0) == row.runs);
        REQUIRE(proven_line == row.runs);
    }
}

// every operation that can stop, run for its effect alone and its container never read again: the program
// stops all the same, so a law may not hold there
TEST_CASE("an operation nothing reads stops a law where it stops the compiled program", "[proof][differential]")
{
    // a body over `$a` and `$i`, in a function answering 1 whatever it does
    const char *const bodies[] = {
        "$a->pop();",
        "$x = $a->pop();",
        "$a->pop();\n    $a->clear();",
        "$a->pop();\n    $a = [1, 2];",
        "$a->push(1);\n    $a->pop();\n    $a->pop();",
        "if ($i == 2) {\n        $a->pop();\n    }",
        "if ($i != 2) {\n        return 1;\n    }\n\n    $a->pop();",
        "usize $k = 0;\n\n    while ($k < $i) {\n        $a->pop();\n        $k = $k + 1;\n    }",
        "shorten($a);",
        "$x = shortened($a);",
        "$h = holder($a);\n    $h->shorten();",
        "$x = $a->get($i);",
        "$x = $a[$i];",
        "$a[$i] = 5;",
        "$a[$i] = 5;\n    $a->clear();",
        "$a[] = $a[$i];",
        "$a->push($a[$i]);",
        "written($a, $i);",
        "$a->reserve(8 / $a->count());",
        "string $s = 'ab';\n    $s->sub($i, $a->count());",
        "string $s = 'ab';\n    $x = $s->byte($i + 2 - $a->count());",
        "string $s = 'ab';\n    $s->append($s->sub($i, $a->count()));",
        "string $s = 'ab';\n    $s->push($s->byte($i));",
        "$x = 1 / $a->count();",
        "$x = (1 as uint32) << (($i * 16) as uint32);",
    };

    // the elements `$a` holds and `$i`
    const char *const asked[] = { "[], 0", "[], 2", "[7], 0", "[7], 2", "[7, 8], 1", "[7, 8, 9], 2" };

    std::string rows = "struct holder\n{\n    public array<int64> $a;\n\n    public function shorten() : void\n    {\n"
        "        $this->a->pop();\n    }\n}\n"
        "function shorten(array<int64>& $a) : void\n{\n    $a->pop();\n}\n"
        "function shortened(array<int64> $a) : int64\n{\n    return $a->pop();\n}\n"
        "function written(array<int64>& $a, usize $i) : void\n{\n    $a[$i] = 1;\n}\n";
    std::string laws;
    std::string tests;
    std::vector<std::string> names;

    for (size_t body = 0; body < std::size(bodies); body++) {
        rows += fmt::format("function row{}(array<int64> $a, usize $i) : int32\n{{\n    {}\n    return 1;\n}}\n", body, bodies[body]);

        for (size_t args = 0; args < std::size(asked); args++) {
            names.push_back(fmt::format("ends_{}_{}", body, args));
            laws += fmt::format("law {}() => row{}({}) == 1;\n", names.back(), body, asked[args]);
            tests += fmt::format("test {}\n{{\n    assert(row{}({}) == 1);\n}}\n", names.back(), body, asked[args]);
        }
    }

    EchoTests::ScopedProject project("proof", "nothing_reads");

    {
        std::ofstream source(project.root() / "row.eco");
        source << rows;

        std::ofstream stated(project.root() / "laws.eco");
        stated << laws;

        std::ofstream tested(project.root() / "tests.eco");
        tested << tests;
    }

    const EchoTests::ProcessResult ran = project.echoc("test row.eco tests.eco --report report.jsonl");
    const EchoTests::ProcessResult proven = project.echoc("prove row.eco laws.eco");
    std::ifstream file(project.root() / "report.jsonl");
    const std::string report((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    INFO(ran.output.substr(0, 2000));
    INFO(proven.output.substr(0, 4000));

    size_t stopped = 0;

    for (const std::string &name : names) {
        const size_t at = report.find(fmt::format("\"{}\"", name));
        const std::string row = at == std::string::npos ? "" : report.substr(at, report.find('\n', at) - at);
        const bool runs = row.find("\"pass\"") != std::string::npos;
        const bool holds = ("\n" + proven.output).find(fmt::format("\nproven  main/laws.eco::{}\n", name)) != std::string::npos;

        INFO(name << ": " << row);
        REQUIRE(at != std::string::npos);
        CHECK(holds == runs);
        stopped += runs ? 0 : 1;
    }

    // rows on both sides, or it compares nothing
    REQUIRE(stopped > names.size() / 4);
    REQUIRE(stopped < names.size() * 3 / 4);
}

// a law about every type speaks of each type in range: where the compiled program stops at one, the law
// is never proven, and where it runs there, it is
TEST_CASE("a law about every type is proven only where the compiled program runs at each type in range", "[proof][differential]")
{
    struct Row
    {
        const char *name;
        std::string source;
        const char *law;
        bool runs;
    };

    const std::string sized = "interface sized<S>\n{\n    const function width() : int32;\n}\n";

    // `width` at a type, stopping or not at zero, and the generic code that binds it and never reads it
    const auto stopping = [&](bool stops) {
        return sized + "struct bad : sized<bad>\n{\n    public int32 $z;\n\n    public const function width() : int32\n    {\n"
            + (stops ? "        if ($this->z == 0) {\n            die('no width');\n        }\n\n" : "") + "        return 1;\n    }\n}\n";
    };
    const std::string unread = "function w<T: sized<T>>(const T& $x) : int32\n{\n    int32 $u = $x->width();\n    return 5;\n}\n";
    const std::string touched = "function w<T: sized<T>>(const T& $x) : void\n{\n    int32 $u = $x->width();\n}\n";

    // a type whose invariant `width` reads, kept by every producer or broken by one
    const auto kept = [&](bool broken) {
        return sized + "struct bad : sized<bad>\n{\n    private int32 $z;\n\n    law natural() => $this->z >= 0;\n\n"
            "    constructor()\n    {\n        $this->z = 1;\n    }\n\n    function spoil() : void\n    {\n"
            + std::string(broken ? "        $this->z = -1;\n" : "        $this->z = 2;\n")
            + "    }\n\n    public const function width() : int32\n    {\n        if ($this->z < 0) {\n            die('no width');\n        }\n\n"
            "        return 1;\n    }\n}\n"
            "function w<T: sized<T>>(const T& $x) : int32\n{\n    return $x->width();\n}\n";
    };
    const char *spoiled = "bad $b = bad();\n$b->spoil();\necho w<bad>($b);\n";

    const Row rows[] = {
        { "unread_stops", stopping(true) + unread + "echo w<bad>(bad(0));\n", "law w::five<T: sized<T>>(T $x) => w<T>($x) == 5;\n", false },
        { "unread_runs", stopping(false) + unread + "echo w<bad>(bad(0));\n", "law w::five<T: sized<T>>(T $x) => w<T>($x) == 5;\n", true },
        { "touched_stops", stopping(true) + touched + "w<bad>(bad(0));\n", "law w::returns<T: sized<T>>(T $x) => law::defined(w<T>($x));\n", false },
        { "touched_runs", stopping(false) + touched + "w<bad>(bad(0));\n", "law w::returns<T: sized<T>>(T $x) => law::defined(w<T>($x));\n", true },
        { "invariant_broken", kept(true) + spoiled, "law w::returns<T: sized<T>>(T $x) => law::defined(w<T>($x));\n", false },
        { "invariant_kept", kept(false) + spoiled, "law w::returns<T: sized<T>>(T $x) => law::defined(w<T>($x));\n", true },
    };

    for (const Row &row : rows) {
        EchoTests::ScopedProject project("proof", fmt::format("every_type_{}", row.name));

        {
            std::ofstream main(project.root() / "main.eco");
            main << row.source;

            std::ofstream laws(project.root() / "laws.eco");
            laws << row.law;
        }

        const EchoTests::ProcessResult ran = project.echoc("run main.eco");

        INFO(row.source);
        INFO(ran.output.substr(0, 2000));
        REQUIRE((ran.exit_code == 0) == row.runs);

        const EchoTests::ProcessResult proven = project.echoc("prove main.eco laws.eco");

        INFO(proven.output.substr(0, 4000));
        REQUIRE((proven.exit_code == 0) == row.runs);
    }
}

TEST_CASE("a law is never proven where the program shows it false by a value no body of it computed", "[proof][differential]")
{
    struct Row
    {
        const char *name;
        std::string source;
        const char *law;
        bool holds;
    };

    const std::string room = "function room(int32 $n) : usize\n{\n    if ($n == 77) {\n        die('no room');\n    }\n\n    return 4;\n}\n"
        "function f(int32 $n) : int32\n{\n    array<int32> $a = [1];\n    $a->reserve(room($n));\n    return $a[0];\n}\n";

    // a copy taken while the invariant is broken, or before
    const auto clock = [](bool broken) {
        return std::string("struct Clock\n{\n    private int32 $m;\n    law day() => $this->m < 100;\n\n    constructor()\n    {\n        $this->m = 0;\n    }\n\n"
            "    public const function get() : int32\n    {\n        return $this->m;\n    }\n\n    public function leak() : Clock\n    {\n")
            + (broken ? "        $this->m = 5000;\n        Clock $c = $this;\n" : "        Clock $c = $this;\n        $this->m = 5000;\n")
            + "        $this->m = 0;\n        return $c;\n    }\n}\nfunction g(const Clock& $c) : int32\n{\n    return $c->get();\n}\n"
              "Clock $a = Clock();\nassert(g($a->leak()) < 100);\n";
    };

    const std::string special = "interface special<S>\n{\n}\n";
    const auto compared = [&](bool generic) {
        return special + "struct Foo : contract::comparable<Foo>, special<Foo>\n{\n    public int32 $v;\n}\n"
            "operator (const Foo& $a) < (const Foo& $b) : bool\n{\n    return $a->v < $b->v;\n}\n"
            + (generic ? "operator<U: special<U>>(U& $a) < (U& $b) : bool\n{\n    return true;\n}\n" : "")
            + "function less<T: contract::comparable<T>>(T $a, T $b) : bool\n{\n    return $a < $b;\n}\n"
              "assert(!less<Foo>(Foo(1), Foo(1)));\n";
    };

    const std::string overloaded = special + "struct Foo : special<Foo>\n{\n    public int32 $v;\n}\nstruct Box<T>\n{\n    public T $v;\n}\n"
        "function h<T>(const Box<T>& $b) : int32\n{\n    return 1;\n}\n";
    const std::string boxed = "function f<T>(T $x) : int32\n{\n    Box<T> $b = Box<T>($x);\n    return h<T>($b);\n}\nassert(f<Foo>(Foo(3)) == 1);\n";

    const auto ended = [](bool written) {
        return std::string("struct Odd\n{\n    public int32 $v;\n\n    constructor(int32 $v)\n    {\n        $this->v = $v;\n    }\n")
            + (written ? "\n    destructor()\n    {\n        if ($this->v == 0) {\n            die('gone');\n        }\n    }\n" : "")
            + "}\nfunction f<T>(T $x) : int32\n{\n    return 5;\n}\nassert(f<Odd>(Odd(0)) == 5);\n";
    };

    const Row rows[] = {
        { "reserve_stops", room + "assert(f(77) == 1);\n", "law f::one(int32 $n) => f($n) == 1;\n", false },
        { "reserve_runs", room + "assert(f(76) == 1);\n", "law f::one(int32 $n) where $n != 77 => f($n) == 1;\n", true },
        { "copied_broken", clock(true), "law g::small(const Clock& $c) => g($c) < 100;\n", false },
        { "copied_before", clock(false), "law g::small(const Clock& $c) => g($c) < 100;\n", true },
        { "generic_operator", compared(true), "law less::irr<T: contract::comparable<T>>(T $a) => !less<T>($a, $a);\n", false },
        { "own_operator", compared(false), "law less::irr<T: contract::comparable<T>>(T $a) => !less<T>($a, $a);\n", true },
        { "closer_overload", overloaded + "function h<U: special<U>>(Box<U>& $b) : int32\n{\n    return 2;\n}\n" + boxed, "law f::one<T>(T $x) => f<T>($x) == 1;\n", false },
        { "ends_and_stops", ended(true), "law f::five<T>(T $x) => f<T>($x) == 5;\n", false },
        { "ends_quietly", ended(false), "law f::five<T>(T $x) => f<T>($x) == 5;\n", true },
    };

    for (const Row &row : rows) {
        EchoTests::ScopedProject project("proof", fmt::format("no_body_{}", row.name));

        EchoTests::write_file(project.root() / "main.eco", row.source);
        EchoTests::write_file(project.root() / "laws.eco", row.law);

        const EchoTests::ProcessResult ran = project.echoc("run main.eco");

        INFO(row.source);
        INFO(ran.output.substr(0, 2000));
        REQUIRE((ran.exit_code == 0) == row.holds);

        const EchoTests::ProcessResult proven = project.echoc("prove main.eco laws.eco");

        INFO(proven.output.substr(0, 4000));
        REQUIRE((proven.exit_code == 0) == row.holds);
    }
}

TEST_CASE("a law is never proven where the program shows it false by storage two names reach", "[proof][differential]")
{
    struct Row
    {
        const char *name;
        std::string source;
        const char *law;
        bool holds;
    };

    const std::string clear = "function f(int32& $a, const int32& $b) : int32\n{\n    $a = 0;\n    return $b;\n}\n";
    const std::string lend = "function g(int32& $a, const int32& $b) : int32\n{\n    return f($a, $b);\n}\n";
    const std::string cell = "class Cell\n{\n    public int32 $n = 5;\n    public int32 $m = 5;\n}\nCell $c = Cell();\nCell $d = $c;\n";
    const std::string fixed = "struct Fixed\n{\n    public static int32 $n = 5;\n}\nfunction h(int32& $a) : int32\n{\n    return f($a, Fixed::$n);\n}\n";
    const std::string window = "function w(array<int32>& $a, slice<int32> $b) : int32\n{\n    if ($a->empty() || $b->empty()) {\n        return 0;\n    }\n\n"
        "    $a[0] = 0;\n    return $b[0];\n}\narray<int32> $x = [5];\narray<int32> $y = [5];\n";

    // an owner writing what an invariant would have read, and a value no constructor made
    const std::string held = "struct Path\n{\n    private slice<int32> $all;\n\n    constructor(slice<int32> $all)\n    {\n        $this->all = $all;\n    }\n\n"
        "    law small() => $this->all->empty() || $this->all[0] < 9;\n\n"
        "    const function head() : int32\n    {\n        if ($this->all->empty()) {\n            return 0;\n        }\n\n        return $this->all[0];\n    }\n}\n";
    const std::string natural = "struct Natural\n{\n    private int32 $n;\n\n    constructor(int32 $n)\n    {\n        $this->n = 0;\n\n        if ($n > 0) {\n            $this->n = $n;\n        }\n    }\n\n"
        "    law natural() => $this->n >= 0;\n\n    const function get() : int32\n    {\n        return $this->n;\n    }\n}\n"
        "function get(const Natural& $n) : int32\n{\n    return $n->get();\n}\n";

    // a static's initializer and a copy nobody wrote, run between a borrow and its last write
    const std::string handed = "struct World\n{\n    public static array<array<int32>> $all = [[5]];\n    public static array<int32> $mine = [];\n\n"
        "    static function hand_over() : void\n    {\n        if (World::$all->count() > 0) {\n            World::$mine = World::$all->pop();\n        }\n    }\n}\n";
    const std::string lazy = "struct Lazy\n{\n    public static int32 $n = Lazy::boot();\n\n    static function boot() : int32\n    {\n        World::hand_over();\n        return 3;\n    }\n}\n";
    const std::string copied = "struct Inner\n{\n    public int32 $n;\n\n    constructor()\n    {\n        $this->n = 1;\n    }\n\n"
        "    constructor(const Inner& $o)\n    {\n        $this->n = $o->n;\n        World::hand_over();\n    }\n}\nstruct Outer\n{\n    public Inner $inner;\n}\nOuter $o = Outer(Inner());\n";
    const std::string borrowed = "int32& $e = World::$all[0][0];\n";

    const char *const keeps = "law f::keeps(int32 $a, int32 $b) => f($a, $b) == $b;\n";
    const char *const first = "law w::first(array<int32> $a, slice<int32> $b) where !$a->empty() && !$b->empty() => w($a, $b) == $b[0];\n";
    const char *const positive = "law get::positive(const Natural& $n) => get($n) >= 0;\n";

    const Row rows[] = {
        { "one_local", clear + "int32 $x = 5;\nassert(f($x, $x) == 5);\n", keeps, false },
        { "two_locals", clear + "int32 $x = 5;\nint32 $y = 5;\nassert(f($x, $y) == 5);\n", keeps, true },
        { "one_lent_on", clear + lend + "int32 $x = 5;\nassert(g($x, $x) == 5);\n", keeps, false },
        { "two_lent_on", clear + lend + "int32 $x = 5;\nint32 $y = 5;\nassert(g($x, $y) == 5);\n", keeps, true },
        { "two_handles", clear + cell + "assert(f($c->n, $d->n) == 5);\n", keeps, false },
        { "two_fields", clear + cell + "assert(f($c->n, $c->m) == 5);\n", keeps, true },
        { "a_static", clear + fixed + "assert(h(Fixed::$n) == 5);\n", keeps, false },
        { "a_static_read", clear + handed + lazy + borrowed + "assert(Lazy::$n == 3);\nassert(f($e, World::$mine[0]) == 5);\n", keeps, false },
        { "a_static_read_before", clear + handed + lazy + "assert(Lazy::$n == 3);\nint32 $e = 5;\nassert(f($e, World::$mine[0]) == 5);\n", keeps, true },
        { "a_field_copied", clear + handed + copied + borrowed + "Outer $p = $o;\nassert(f($e, World::$mine[0]) == 5);\n", keeps, false },
        { "a_window", window + "assert(w($x, $x->sub()) == 5);\n", first, false },
        { "another_window", window + "assert(w($x, $y->sub()) == 5);\n", first, true },
        { "a_slot", natural + "int32 $seen = mem::bit_cast<Natural, int32>(-4)->get();\nassert($seen >= 0);\n", positive, false },
        { "a_made_value", natural + "assert(get(Natural(-4)) >= 0);\n", positive, true },
        { "an_owners_write", held + "function head(const Path& $p) : int32\n{\n    return $p->head();\n}\narray<int32> $x = [5];\nPath $p = Path($x->sub(0, 1));\n"
            "$x[0] = 90;\nassert(head($p) < 9);\n", "law head::small(const Path& $p) => head($p) < 9;\n", false },
    };

    for (const Row &row : rows) {
        EchoTests::ScopedProject project("proof", fmt::format("two_names_{}", row.name));

        EchoTests::write_file(project.root() / "main.eco", row.source);
        EchoTests::write_file(project.root() / "laws.eco", row.law);

        const EchoTests::ProcessResult ran = project.echoc("run main.eco");

        INFO(row.source);
        INFO(ran.output.substr(0, 2000));
        REQUIRE((ran.exit_code == 0) == row.holds);
        REQUIRE((row.holds || ran.output.find("assertion failed") != std::string::npos));

        const EchoTests::ProcessResult proven = project.echoc("prove main.eco laws.eco");

        INFO(proven.output.substr(0, 4000));
        REQUIRE((proven.exit_code == 0) == row.holds);
    }
}

TEST_CASE("a library's law is not proven where a module using it answers a call of the body itself", "[proof][differential]")
{
    struct Row
    {
        const char *name;
        const char *taken;
        const char *called;
        bool holds;
    };

    // `h` in the library's outer namespace, the module's own in the inner one the body looks in first, or
    // beside it and closer. the last call writes its type and matches exactly, so nothing can take it
    const Row rows[] = {
        { "nearer", "namespace n::m;\npublic function h(const n::Box<main_::Foo>& $b) : int32\n{\n    return 2;\n}\n", "h($b)", false },
        { "closer", "namespace n;\npublic function h(Box<main_::Foo> $b) : int32\n{\n    return 2;\n}\n", "h($b)", false },
        { "settled", "namespace n;\npublic function k(Box<main_::Foo> $b) : int32\n{\n    return 2;\n}\n", "k<T>($b)", true },
    };

    for (const Row &row : rows) {
        EchoTests::ScopedProject project("proof", fmt::format("taken_over_{}", row.name));
        const std::filesystem::path lib = project.root() / "lib";
        const std::filesystem::path app = project.root() / "app";

        EchoTests::write_file(lib / "module.eco", "#[module: \"lib\"]\n#[sources: \"*.eco\"]\n");
        EchoTests::write_file(lib / "box.eco",
            "namespace n;\npublic struct Box<T>\n{\n    public T $v;\n}\n"
            "public function h<T>(const Box<T>& $b) : int32\n{\n    return 1;\n}\n"
            "public function k<T>(Box<T> $b) : int32\n{\n    return 1;\n}\n");
        EchoTests::write_file(lib / "f.eco", fmt::format(
            "namespace {};\npublic function f<T>(T $x) : int32\n{{\n    n::Box<T> $b = n::Box<T>($x);\n    return {};\n}}\n"
            "public law f::one<T>(T $x) => f<T>($x) == 1;\n",
            row.holds ? "n" : "n::m", row.called
        ));

        EchoTests::write_file(app / "module.eco", "#[module: \"app\"]\n#[depends: \"../lib\"]\n#[sources: \"*.eco\"]\n");
        EchoTests::write_file(app / "foo.eco", "namespace main_;\npublic struct Foo\n{\n    public int32 $x;\n}\n");
        EchoTests::write_file(app / "taken.eco", row.taken);
        EchoTests::write_file(app / "main.eco", fmt::format("assert({}::f<main_::Foo>(main_::Foo(1)) == 1);\n", row.holds ? "n" : "n::m"));

        const EchoTests::ProcessResult ran = project.echoc("run -m app");

        INFO(ran.output.substr(0, 2000));
        REQUIRE((ran.exit_code == 0) == row.holds);

        const EchoTests::ProcessResult alone = project.echoc("prove -m lib");
        const EchoTests::ProcessResult both = project.echoc("prove -m lib -m app");

        INFO(alone.output.substr(0, 4000));
        INFO(both.output.substr(0, 4000));
        REQUIRE((alone.exit_code == 0) == row.holds);
        REQUIRE((both.exit_code == 0) == row.holds);
    }
}

namespace
{
    // every integer type a program can write, the two of an address's width included
    const std::vector<Width> k_every_width = {
        { "int8", Sort::integer(8, true) },     { "uint8", Sort::integer(8, false) },
        { "int16", Sort::integer(16, true) },   { "uint16", Sort::integer(16, false) },
        { "int32", Sort::integer(32, true) },   { "uint32", Sort::integer(32, false) },
        { "int64", Sort::integer(64, true) },   { "uint64", Sort::integer(64, false) },
        { "isize", Sort::integer(64, true) },   { "usize", Sort::integer(64, false) },
    };

    // a row that folds every answer into one small number, so that any of them wrong shows
    std::string folding_row(size_t row, const std::vector<std::string> &answers)
    {
        std::string body = fmt::format("function row_{}() : uint64\n{{\n    uint64 $h = 7;\n", row);

        for (const std::string &answer : answers) {
            body += fmt::format("    $h = ($h * 1000003) ^ ({} as uint64);\n", answer);
        }

        return body + "    return ($h ^ ($h >> 32)) & 1073741823;\n}\n\n";
    }

    // random expressions over the parameters $a, $b and $c, every operator at every width
    struct RandomExpressions
    {
        std::mt19937_64 random;
        TermStore &store;
        std::vector<size_t> params;

        size_t below(size_t count) { return static_cast<size_t>(random() % count); }

        std::string literal(uint64_t value, const Width &width)
        {
            return fmt::format("same_{}({})", width.name, spelled(store, value & width.sort.mask(), width.sort));
        }

        std::string some_literal(const Width &width)
        {
            const std::vector<uint64_t> edges = edges_of(width.sort);

            return literal(below(2) == 0 ? edges[below(edges.size())] : random(), width);
        }

        std::string value(size_t type, size_t depth)
        {
            const Width &width = k_every_width[type];

            if (depth == 0 || below(8) == 0) {
                for (size_t i = 0; i < params.size(); i++) {
                    if (params[i] == type && below(5) != 0) {
                        return fmt::format("${}", static_cast<char>('a' + i));
                    }
                }

                return some_literal(width);
            }

            switch (below(10)) {
                case 0:
                case 1:
                case 2: {
                    const std::string left = value(type, depth - 1);
                    return fmt::format("({} {} {})", left, std::vector<const char *> { "+", "-", "*", "&", "|", "^" }[below(6)], value(type, depth - 1));
                }
                case 3: {
                    const std::string left = value(type, depth - 1);
                    const uint64_t by = std::vector<uint64_t> { 1, 2, 3, 5, 7, 10, 100 }[below(7)];
                    return fmt::format("({} {} {})", left, below(2) == 0 ? "/" : "%", literal(by, width));
                }
                case 4: {
                    const std::string left = value(type, depth - 1);
                    const Width &counted = k_every_width[below(k_every_width.size())];
                    return fmt::format("({} {} {})", left, below(2) == 0 ? "<<" : ">>", literal(below(width.sort.bits), counted));
                }
                case 5:
                    return fmt::format("(~{})", value(type, depth - 1));
                case 6:
                    return fmt::format("({}{})", width.sort.is_signed ? "-" : "~", value(type, depth - 1));
                case 7:
                    return fmt::format("({} as {})", value(below(k_every_width.size()), depth - 1), width.name);
                case 8:
                    return fmt::format("({} as {})", truth(depth - 1), width.name);
                default: {
                    const std::string test = truth(depth - 1);
                    const std::string first = value(type, depth - 1);
                    return fmt::format("pick_{}({}, {}, {})", width.name, test, first, value(type, depth - 1));
                }
            }
        }

        std::string truth(size_t depth)
        {
            const size_t type = below(k_every_width.size());
            const size_t under = depth == 0 ? 0 : depth - 1;
            const std::string left = value(type, under);
            std::string test = fmt::format(
                "({} {} {})",
                left, std::vector<const char *> { "<", "<=", ">", ">=", "==", "!=" }[below(6)], value(type, under)
            );

            if (depth > 0 && below(3) == 0) {
                test = fmt::format("({} {} {})", test, below(2) == 0 ? "&&" : "||", truth(under));
            }

            return below(6) == 0 ? fmt::format("(!{})", test) : test;
        }
    };
}

TEST_CASE("every comparison, cast and shift between two integer types answers what the compiled program does", "[proof][differential]")
{
    TermStore store;
    std::string rows;
    size_t count = 0;

    for (const Width &width : k_every_width) {
        const std::vector<uint64_t> edges = edges_of(width.sort);

        rows += fmt::format(
            "function compared_{0}({0} $a, {0} $b) : uint32\n{{\n"
            "    return (($a > $b) as uint32) + (($a >= $b) as uint32) * 2 + (($a != $b) as uint32) * 4\n"
            "        + ((!($a < $b)) as uint32) * 8 + (($a <= $b && $b != 1) as uint32) * 16 + (($a == $b || $a > 2) as uint32) * 32;\n}}\n\n"
            "function worked_{0}({0} $a, {0} $b) : {0}\n{{\n    return (($a + $b) * ($a - $b)) ^ (($a & $b) | (~$a));\n}}\n\n",
            width.name
        );

        std::vector<std::string> answers;

        for (const uint64_t a : edges) {
            for (const uint64_t b : edges) {
                const std::string pair = fmt::format("({}, {})", spelled(store, a, width.sort), spelled(store, b, width.sort));
                answers.push_back(fmt::format("compared_{}{}", width.name, pair));
                answers.push_back(fmt::format("worked_{}{}", width.name, pair));
            }
        }

        rows += folding_row(count++, answers);

        // a truth cast to it
        rows += fmt::format("function counted_{0}({0} $a) : {0}\n{{\n    return ($a > 0) as {0};\n}}\n\n", width.name);

        for (const Width &other : k_every_width) {
            rows += fmt::format("function cast_{0}_{1}({0} $a) : {1}\n{{\n    return $a as {1};\n}}\n\n", width.name, other.name);
            rows += fmt::format(
                "function moved_{0}_{1}({0} $a, {1} $by) : {0}\n{{\n    return ($a << $by) ^ ($a >> $by);\n}}\n\n",
                width.name, other.name
            );

            std::vector<std::string> between;

            for (const uint64_t a : edges) {
                between.push_back(fmt::format("cast_{}_{}({})", width.name, other.name, spelled(store, a, width.sort)));
                between.push_back(fmt::format("counted_{}({})", width.name, spelled(store, a, width.sort)));

                for (const uint64_t by : { uint64_t(0), uint64_t(1), uint64_t(width.sort.bits - 1) }) {
                    between.push_back(fmt::format("moved_{}_{}({}, {})", width.name, other.name, spelled(store, a, width.sort), by));
                }
            }

            rows += folding_row(count++, between);
        }
    }

    agrees_with_the_kernel(rows, count, "between_widths");
}

TEST_CASE("random expressions over every operator answer what the compiled program does", "[proof][differential]")
{
    TermStore store;
    std::string rows;

    for (const Width &width : k_every_width) {
        rows += fmt::format(
            "function same_{0}({0} $a) : {0}\n{{\n    return $a;\n}}\n\n"
            "function pick_{0}(bool $c, {0} $a, {0} $b) : {0}\n{{\n    if ($c) {{\n        return $a;\n    }}\n\n    return $b;\n}}\n\n",
            width.name
        );
    }

    constexpr size_t k_expressions = 160;
    RandomExpressions random { std::mt19937_64(20261224), store, {} };

    for (size_t row = 0; row < k_expressions; row++) {
        random.params = { random.below(k_every_width.size()), random.below(k_every_width.size()), random.below(k_every_width.size()) };
        const size_t result = random.below(k_every_width.size());
        const std::string body = random.value(result, 4);

        rows += fmt::format(
            "function made_{}({} $a, {} $b, {} $c) : {}\n{{\n    return {};\n}}\n\n",
            row, k_every_width[random.params[0]].name, k_every_width[random.params[1]].name,
            k_every_width[random.params[2]].name, k_every_width[result].name, body
        );

        std::vector<std::string> answers;

        for (size_t i = 0; i < 4; i++) {
            const std::string a = random.some_literal(k_every_width[random.params[0]]);
            const std::string b = random.some_literal(k_every_width[random.params[1]]);

            answers.push_back(fmt::format("made_{}({}, {}, {})", row, a, b, random.some_literal(k_every_width[random.params[2]])));
        }

        rows += folding_row(row, answers);
    }

    agrees_with_the_kernel(rows, k_expressions, "random_expressions");
}

TEST_CASE("the checker takes no law of a program with a type that has no value", "[proof][differential]")
{
    const std::filesystem::path kernel = Compiler::law_kernel_path();
    REQUIRE_FALSE(kernel.empty());

    const auto answer = [&](const std::string &lines) {
        return Compiler::run_captured({ kernel.string(), "check" }, 0, {}, {}, "(echo-core 1)\n" + lines);
    };

    struct Row
    {
        const char *lines;

        // empty where the law is proven
        const char *refusal;
    };

    // `never` answers a value there is none of, so there is no reading of it, and every law would hold of
    // every reading: `false` was proven here
    const std::string proof =
        "(law \"none\" ((0 (d 0))) () false (match (v 0 (d 0)) (arm (self ((f 0 0 (d 0))) done)) (arm (self ((f 0 0 (d 0))) done))))\n"
        "(law \"any\" () () false (use 0 ((a 0 (d 0))) done))\n";
    const Compiler::CapturedProcess absurd = answer("(data \"N\" (\"a\" (d 0)) (\"b\" (d 0)))\n(fn \"never\" () (d 0) opaque)\n" + proof);

    REQUIRE(absurd.exit_code != 0);
    REQUIRE(absurd.stdout_text == "error no value of 'N' can exist\n");

    const std::string law = "(law \"any\" () () true done)\n";

    const std::vector<Row> rows = {
        // through another type, and two that need each other
        { "(data \"A\" (\"a\" (d 1)))\n(data \"B\" (\"b\" (d 0) b))\n", "error no value of 'A' can exist\n" },
        { "(data \"A\" (\"a\" (d 1)) (\"end\"))\n(data \"B\" (\"b\" (d 0) b))\n", "" },

        // the first constructor holds itself twice, sixty types deep
        { "(data \"T\" (\"node\" (d 0) (d 0)) (\"leaf\" (i 8 u)))\n(fn \"f\" () (d 0) opaque)\n", "" },

        // a sort that names no type
        { "(fn \"f\" () (d 7) opaque)\n", "error no answer of 'f' can exist\n" },
        { "(fn \"f\" ((0 (i 8 u)) (0 (i 8 u))) (i 8 u) (v 0 (i 8 u)))\n", "error the function 'f' names a parameter twice\n" },
        { "(fn \"f\" ((0 (i 8 u))) (i 16 u) (v 0 (i 8 u)))\n", "error the function 'f', number 0, is not well typed\n" },
    };

    for (const Row &row : rows) {
        const Compiler::CapturedProcess said = answer(row.lines + law);

        INFO(row.lines);
        INFO(said.stdout_text);
        REQUIRE((said.exit_code == 0) == (*row.refusal == '\0'));
        REQUIRE((*row.refusal == '\0' ? said.stdout_text.find("0 proven") != std::string::npos : said.stdout_text == row.refusal));
    }

    std::string deep = "(data \"T0\" (\"node\" (d 0) (d 0)) (\"leaf\"))\n";

    for (size_t i = 1; i <= 60; i++) {
        deep += fmt::format("(data \"T{0}\" (\"node\" (d {0}) (d {0})) (\"held\" (d {1}) (d {1})))\n", i, i - 1);
    }

    REQUIRE(answer(deep + "(fn \"f\" () (d 60) opaque)\n" + law).exit_code == 0);

    // a law over a sort of no type speaks of nothing
    REQUIRE(answer("(law \"any\" ((0 (d 3))) () true done)\n").stdout_text.find("0 proven") == std::string::npos);
}

TEST_CASE("the checker takes no statement of a type without values or a function read in part", "[proof][differential]")
{
    const std::filesystem::path kernel = Compiler::law_kernel_path();
    REQUIRE_FALSE(kernel.empty());

    const auto answer = [&](const std::string &lines) {
        return Compiler::run_captured({ kernel.string(), "check" }, 0, {}, {}, "(echo-core 1)\n" + lines);
    };

    const Compiler::CapturedProcess empty = answer("(data \"Leaf\")\n(law \"any\" ((0 (d 0))) () false done)\n");
    REQUIRE(empty.exit_code != 0);
    REQUIRE(empty.stdout_text.find("the datatype Leaf has no constructors") != std::string::npos);

    REQUIRE(answer("(fn \"f\" () b undefined)\n(law \"any\" () () (o eq b b (a 0 b) (a 0 b)) done)\n").exit_code != 0);
    REQUIRE(answer("(fn \"f\" () b opaque)\n(law \"any\" () () (o eq b b (a 0 b) (a 0 b)) done)\n").exit_code == 0);
}
