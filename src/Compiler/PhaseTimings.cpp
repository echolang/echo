#include "Compiler/PhaseTimings.h"

#include <fmt/core.h>

#include <algorithm>
#include <map>
#include <string_view>

Compiler::PhaseTimings &Compiler::PhaseTimings::instance()
{
    static PhaseTimings timings;
    return timings;
}

namespace
{

template <typename Phases>
auto find_phase(Phases &phases, std::string_view name)
{
    return std::find_if(phases.begin(), phases.end(), [&name](const auto &entry) {
        return entry.name == name;
    });
}

};

size_t Compiler::PhaseTimings::enter(std::string_view phase)
{
    const size_t depth = _depth++;

    if (_enabled && find_phase(_phases, phase) == _phases.end()) {
        _phases.push_back(Phase{ std::string(phase), depth, 0.0 });
    }

    return depth;
}

void Compiler::PhaseTimings::record(std::string_view phase, double milliseconds)
{
    record(phase, _depth, milliseconds);
}

void Compiler::PhaseTimings::record(std::string_view phase, size_t depth, double milliseconds)
{
    if (!_enabled) {
        return;
    }

    auto found = find_phase(_phases, phase);

    if (found == _phases.end()) {
        _phases.push_back(Phase{ std::string(phase), depth, milliseconds });
        return;
    }

    found->milliseconds += milliseconds;
}

void Compiler::PhaseTimings::record_slowest(
    std::string_view kind,
    std::string_view symbol,
    double milliseconds
)
{
    if (!_enabled || symbol.empty()) {
        return;
    }

    for (Slowest &entry : _slowest) {
        if (entry.kind == kind && entry.name == symbol) {
            entry.milliseconds += milliseconds;
            return;
        }
    }

    _slowest.push_back(Slowest{ std::string(kind), std::string(symbol), milliseconds });
}

void Compiler::PhaseTimings::record_slowest(
    std::string_view kind,
    const std::vector<std::pair<std::string, double>> &times
)
{
    for (const auto &[symbol, milliseconds] : times) {
        record_slowest(kind, symbol, milliseconds);
    }
}

void Compiler::PhaseTimings::name_symbol(std::string symbol, std::string display)
{
    if (!_enabled) {
        return;
    }

    _symbol_names.insert_or_assign(std::move(symbol), std::move(display));
}

namespace
{

// listed only when a function was actually slow. 50 ms is long enough that a name is worth reading;
// six names is the most a person will look at; the rest is one line, and only when it is itself
// another quarter-second, so a long tail of 2 ms bodies does not print as "+ 400 more, 40.00 ms"
constexpr double k_slowest_floor_ms = 50.0;
constexpr size_t k_slowest_listed = 6;
constexpr double k_slowest_rest_floor_ms = 250.0;

struct SlowestRow
{
    std::string name;
    double milliseconds = 0.0;
};

// the rows one kind's section prints, labels already indented: the slow ones, then the rest as one
std::vector<SlowestRow> listed_slowest(std::vector<SlowestRow> entries)
{
    entries.erase(
        std::remove_if(
            entries.begin(), entries.end(),
            [](const SlowestRow &entry) { return entry.milliseconds < k_slowest_floor_ms; }),
        entries.end());

    std::sort(entries.begin(), entries.end(), [](const SlowestRow &a, const SlowestRow &b) {
        return a.milliseconds > b.milliseconds;
    });

    const size_t listed = std::min(entries.size(), k_slowest_listed);
    std::vector<SlowestRow> rows;

    for (size_t i = 0; i < listed; i++) {
        rows.push_back(SlowestRow{ "  " + entries[i].name, entries[i].milliseconds });
    }

    double rest = 0.0;

    for (size_t i = listed; i < entries.size(); i++) {
        rest += entries[i].milliseconds;
    }

    if (rest >= k_slowest_rest_floor_ms) {
        rows.push_back(SlowestRow{ fmt::format("  + {} more", entries.size() - listed), rest });
    }

    return rows;
}

};

std::string Compiler::PhaseTimings::report() const
{
    if (_phases.empty() && _slowest.empty()) {
        return "";
    }

    // one column for every name at its own indentation, so the numbers still line up
    size_t width = 0;
    for (const Phase &phase : _phases) {
        width = std::max(width, phase.name.size() + phase.depth * 2);
    }

    std::map<std::string, std::vector<SlowestRow>> by_kind;

    for (const Slowest &entry : _slowest) {
        const auto named = _symbol_names.find(entry.name);
        by_kind[entry.kind].push_back(
            SlowestRow{ named != _symbol_names.end() ? named->second : entry.name, entry.milliseconds });
    }

    // sized over the rows that print, so a long name below the floor does not widen the column
    for (auto &[kind, rows] : by_kind) {
        rows = listed_slowest(std::move(rows));

        if (rows.empty()) {
            continue;
        }

        width = std::max(width, std::string("slowest (").size() + kind.size() + 1);

        for (const SlowestRow &row : rows) {
            width = std::max(width, row.name.size());
        }
    }

    std::string out = "[timings]\n";

    // no total: an indented phase is inside the one above it, so summing the column would double-count.
    // That is the reader's to add up - inventing a total here would be a number that is wrong in exactly
    // the interesting cases
    for (const Phase &phase : _phases) {
        const std::string indented = std::string(phase.depth * 2, ' ') + phase.name;
        out += fmt::format("  {:<{}}  {:>8.2f} ms\n", indented, width, phase.milliseconds);
    }

    for (const auto &[kind, rows] : by_kind) {
        if (rows.empty()) {
            continue;
        }

        out += fmt::format("  slowest ({})\n", kind);

        for (const SlowestRow &row : rows) {
            out += fmt::format("  {:<{}}  {:>8.2f} ms\n", row.name, width, row.milliseconds);
        }
    }

    return out;
}

Compiler::ScopedPhase::ScopedPhase(std::string_view name)
    : _name(name), _depth(PhaseTimings::instance().enter(name)),
      _start(std::chrono::steady_clock::now())
{}

Compiler::ScopedPhase::~ScopedPhase()
{
    PhaseTimings &timings = PhaseTimings::instance();

    timings.leave();

    if (!timings.enabled()) {
        return;
    }

    const auto elapsed = std::chrono::steady_clock::now() - _start;
    timings.record(_name, _depth, std::chrono::duration<double, std::milli>(elapsed).count());
}
