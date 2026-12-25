#include "Compiler/LawCertification.h"

#include "Compiler/ArtifactFile.h"
#include "Compiler/HostTool.h"
#include "Compiler/LawLock.h"

#include <fmt/core.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <sstream>

std::filesystem::path Compiler::law_kernel_path()
{
    if (const char *named = std::getenv("ECHO_CHECKER"); named != nullptr && *named != '\0') {
        return named;
    }

#if defined(_WIN32)
    const std::filesystem::path beside = process_directory() / "echo-checker.exe";
#else
    const std::filesystem::path beside = process_directory() / "echo-checker";
#endif

    std::error_code error;

    return std::filesystem::is_regular_file(beside, error) ? beside : std::filesystem::path();
}

const std::string &Compiler::law_kernel_identity()
{
    static const std::string identity = [] {
        const std::filesystem::path kernel = law_kernel_path();
        const std::optional<std::string> bytes = kernel.empty() ? std::nullopt : Compiler::read_whole_file(kernel);

        return bytes.has_value() ? Compiler::blake3_hex(*bytes) : std::string();
    }();

    return identity;
}

namespace
{
    // a checker that writes nothing for this long is hung rather than slow: it says which search it
    // starts, and each has a net of two minutes
    constexpr unsigned k_idle_ms = 240000;

    // the first run, and one more for each search a run stopped in
    constexpr size_t k_max_runs = 9;

    // the most a checker may hold when nothing says otherwise: no search the stdlib or the corpus makes
    // comes near it, and half the machine leaves room for the compile around it
    constexpr std::uint64_t k_checker_memory = std::uint64_t(8) << 30;

    std::string memory_text(std::uint64_t bytes)
    {
        if (bytes >= (std::uint64_t(1) << 30)) {
            return fmt::format("{:.1f} GB", static_cast<double>(bytes) / static_cast<double>(std::uint64_t(1) << 30));
        }

        return fmt::format("{:.1f} MB", static_cast<double>(bytes) / static_cast<double>(std::uint64_t(1) << 20));
    }

    typedef Compiler::KernelHalt Halt;

    // the search a run said it started last, and whether it answered since
    struct Trying
    {
        Halt::Kind kind = Halt::Kind::t_law;
        size_t index = 0;
        bool answered = false;
        size_t law = 0;
    };

    std::optional<Halt::Kind> halt_kind(const std::string &word)
    {
        if (word == "law") {
            return Halt::Kind::t_law;
        }

        if (word == "lemma") {
            return Halt::Kind::t_lemma;
        }

        if (word == "totality") {
            return Halt::Kind::t_totality;
        }

        if (word == "vacuous") {
            return Halt::Kind::t_vacuous;
        }

        if (word == "fits") {
            return Halt::Kind::t_fits;
        }

        if (word == "instance") {
            return Halt::Kind::t_instance;
        }

        return std::nullopt;
    }

    // one run's lines, for the laws no run before it answered. false at a line that is no answer at all, or
    // a second verdict for one law. `heard` is the laws this run gave one
    // `<index> proven [certificate]` or `<index> unproven`, one per law, and `<index> refuted`,
    // `<index> witnessed`, `<index> vacuous`, `<index> why REASON`, `<index> stopped (PATH) WHAT N`
    // and after it `<index> known ATOM` and `<index> goal ATOM`,
    // `lemma N CERTIFICATE`, `lemma N unproven HASH` and `trying KIND N`, N the lemma line's position
    bool read_run(
        const std::string &text,
        size_t laws,
        Compiler::KernelAnswer &answer,
        std::vector<bool> &answered,
        std::vector<bool> &heard,
        std::optional<Trying> &trying,
        std::string &unread
    )
    {
        const std::vector<bool> before = answered;
        std::istringstream lines(text);
        std::string line;

        while (std::getline(lines, line)) {
            std::istringstream words(line);
            size_t index = 0;
            std::string verdict;

            if (line.rfind("trying scoped-lemma ", 0) == 0) {
                std::istringstream trial(line.substr(20));
                size_t position = 0;
                size_t law = 0;

                if (trial >> position >> law) {
                    trying = Trying { Halt::Kind::t_scoped_lemma, position, false, law };
                    continue;
                }
            }

            // `scoped-lemma N I CERTIFICATE` or `scoped-lemma N I unproven HASH`
            if (line.rfind("scoped-lemma ", 0) == 0) {
                std::istringstream scoped(line.substr(13));
                size_t position = 0;
                size_t law = 0;

                if (scoped >> position >> law) {
                    std::string rest;
                    std::getline(scoped >> std::ws, rest);

                    if (trying.has_value() && trying->kind == Halt::Kind::t_scoped_lemma && trying->index == position && trying->law == law) {
                        trying->answered = true;
                    }

                    const std::pair<size_t, size_t> key { position, law };

                    if (!answer.scoped_lemmas.contains(key) && !answer.unproven_scoped.contains(key)) {
                        if (rest == "unproven" || rest.rfind("unproven ", 0) == 0) {
                            answer.unproven_scoped.emplace(key, rest.size() > 9 ? rest.substr(9) : std::string());
                        }
                        else {
                            answer.scoped_lemmas[key] = std::move(rest);
                        }
                    }

                    continue;
                }
            }

            if (line.rfind("trying ", 0) == 0) {
                std::string kind;

                if (words >> verdict >> kind >> index && halt_kind(kind).has_value()) {
                    trying = Trying { *halt_kind(kind), index };
                    continue;
                }
            }

            // a generic law read at a type: answered by the laws after it reading it, never a verdict of its own
            if (line.rfind("instance ", 0) == 0) {
                std::string word;
                size_t position = 0;
                std::string verdict_word;

                if (words >> word >> position >> verdict_word && (verdict_word == "proven" || verdict_word == "unproven")) {
                    if (trying.has_value() && trying->kind == Halt::Kind::t_instance && trying->index == position) {
                        trying->answered = true;
                    }

                    continue;
                }
            }

            if (line.rfind("fits ", 0) == 0) {
                std::istringstream fits(line.substr(5));
                size_t position = 0;

                if (fits >> position) {
                    std::string proof;
                    std::getline(fits >> std::ws, proof);
                    answer.fits.emplace(position, std::move(proof));
                    continue;
                }
            }

            if (line.rfind("aside ", 0) == 0) {
                std::istringstream aside(line.substr(6));
                std::string hash;
                std::string proof;

                if (aside >> hash) {
                    std::getline(aside >> std::ws, proof);
                    answer.asides.emplace(std::move(hash), std::move(proof));
                    continue;
                }
            }

            if (line.rfind("bounded ", 0) == 0) {
                std::istringstream bounded(line.substr(8));
                size_t position = 0;

                if (bounded >> position) {
                    std::string proof;
                    std::getline(bounded >> std::ws, proof);
                    answer.bounded.emplace(position, std::move(proof));
                    continue;
                }
            }

            if (line.rfind("lemma ", 0) == 0) {
                std::istringstream lemma(line.substr(6));
                size_t position = 0;

                if (lemma >> position) {
                    std::string rest;
                    std::getline(lemma >> std::ws, rest);

                    if (trying.has_value() && trying->kind == Halt::Kind::t_lemma && trying->index == position) {
                        trying->answered = true;
                    }

                    if (answer.lemmas.contains(position) || answer.unproven_lemmas.contains(position)) {
                        continue;
                    }

                    if (rest == "unproven" || rest.rfind("unproven ", 0) == 0) {
                        answer.unproven_lemmas.emplace(position, rest.size() > 9 ? rest.substr(9) : std::string());
                    }
                    else {
                        answer.lemmas[position] = std::move(rest);
                    }

                    continue;
                }
            }

            if (words >> index >> verdict && index < laws && verdict == "why") {
                std::string reason;
                std::getline(words >> std::ws, reason);

                if (!before[index]) {
                    answer.said[index].push_back(line);
                    answer.reasons[index] = std::move(reason);
                }

                continue;
            }

            // what a search said before, when echoc did not keep it: the law is unproven all the same
            if (index < laws && verdict == "recalled") {
                continue;
            }

            if (index < laws && verdict == "exhausted") {
                if (!before[index]) {
                    words >> answer.exhausted[index];
                }

                continue;
            }

            if (index < laws && (verdict == "refuted" || verdict == "witnessed" || verdict == "vacuous")) {
                (verdict == "refuted" ? answer.refuted : verdict == "witnessed" ? answer.witnessed : answer.vacuous)[index] = true;

                if (verdict == "vacuous" && trying.has_value() && trying->kind == Halt::Kind::t_vacuous && trying->index == index) {
                    trying->answered = true;
                }

                continue;
            }

            if (index < laws && (verdict == "known" || verdict == "goal")) {
                std::string atom;
                std::getline(words >> std::ws, atom);

                if (!before[index] && answer.stops[index].has_value()) {
                    answer.said[index].push_back(line);

                    if (verdict == "known") {
                        answer.stops[index]->known.push_back(std::move(atom));
                    }
                    else {
                        answer.stops[index]->goal = std::move(atom);
                    }
                }

                continue;
            }

            if (index < laws && verdict == "stopped") {
                std::string path;
                Compiler::KernelStop stop;

                if (std::getline(words >> std::ws, path, ')') && words >> stop.what >> stop.index) {
                    std::istringstream steps(path.substr(path.find('(') + 1));
                    size_t step = 0;

                    while (steps >> step) {
                        stop.path.push_back(step);
                    }

                    if (!before[index]) {
                        answer.said[index].push_back(line);
                        answer.stops[index] = std::move(stop);
                    }

                    continue;
                }
            }

            if (index >= laws || (verdict != "proven" && verdict != "unproven")) {
                unread = line;
                return false;
            }

            // two verdicts for one law are no verdict
            if (heard[index]) {
                unread = line;
                return false;
            }

            heard[index] = true;

            if (trying.has_value() && trying->kind == Halt::Kind::t_law && trying->index == index) {
                trying->answered = true;
            }

            // what a run that stopped called proven, the run after it has to take as well
            if (before[index] && answer.proven[index] && verdict != "proven") {
                answer.proven[index] = false;
                answer.certificates[index].clear();
            }

            if (!before[index]) {
                answer.proven[index] = verdict == "proven";
                std::getline(words >> std::ws, answer.certificates[index]);
                answered[index] = true;
            }
        }

        return true;
    }

    // a statement without what is asked after its verdicts
    std::string without_questions(const std::string &statement)
    {
        std::istringstream lines(statement);
        std::string line;
        std::string out;

        while (std::getline(lines, line)) {
            if (line.rfind("(refute ", 0) != 0 && line.rfind("(witness ", 0) != 0 && line.rfind("(vacuous ", 0) != 0) {
                out += line + "\n";
            }
        }

        return out;
    }

    // what a run after one that stopped is told: every law settled, its certificate offered back or its
    // search skipped, every lemma's answer, and the searches runs stopped in left out
    // `verdicts_only` leaves out every line that asks for values or for vacuous premises
    std::string rerun_text(
        const std::string &statement,
        const Compiler::KernelAnswer &answer,
        const std::vector<bool> &answered,
        bool verdicts_only
    )
    {
        std::string prefix;
        std::string rest = verdicts_only ? without_questions(statement) : statement;

        for (size_t i = 0; i < answered.size(); i++) {
            if (!answered[i]) {
                continue;
            }

            prefix += answer.proven[i] && !answer.certificates[i].empty()
                ? fmt::format("(cached {} {})\n", i, answer.certificates[i])
                : fmt::format("(skip {})\n", i);
        }

        for (const auto &[position, proof] : answer.lemmas) {
            prefix += fmt::format("(cached-lemma {} {})\n", position, proof);
        }

        for (const auto &[position, hash] : answer.unproven_lemmas) {
            prefix += hash.empty() ? fmt::format("(unproven-lemma {})\n", position) : fmt::format("(unproven-lemma {} {})\n", position, hash);
        }

        for (const auto &[key, proof] : answer.scoped_lemmas) {
            prefix += fmt::format("(cached-scoped-lemma {} {} {})\n", key.first, key.second, proof);
        }

        for (const auto &[key, hash] : answer.unproven_scoped) {
            prefix += hash.empty()
                ? fmt::format("(unproven-scoped-lemma {} {})\n", key.first, key.second)
                : fmt::format("(unproven-scoped-lemma {} {} {})\n", key.first, key.second, hash);
        }

        for (const auto &[position, proof] : answer.fits) {
            prefix += fmt::format("(cached-fits {} {})\n", position, proof);
        }

        for (const auto &[position, proof] : answer.bounded) {
            prefix += fmt::format("(cached-bounded {} {})\n", position, proof);
        }

        for (const auto &[hash, proof] : answer.asides) {
            prefix += proof.empty() ? fmt::format("(aside {})\n", hash) : fmt::format("(aside {} {})\n", hash, proof);
        }

        for (const Halt &halt : answer.halts) {
            switch (halt.kind) {
                case Halt::Kind::t_law:
                    break;

                case Halt::Kind::t_lemma:
                    prefix += fmt::format("(unproven-lemma {})\n", halt.index);
                    break;

                case Halt::Kind::t_scoped_lemma:
                    prefix += fmt::format("(unproven-scoped-lemma {} {})\n", halt.index, halt.law);
                    break;

                case Halt::Kind::t_totality:
                    prefix += fmt::format("(skip-totality {})\n", halt.index);
                    break;

                case Halt::Kind::t_fits:
                    prefix += fmt::format("(skip-fits {})\n", halt.index);
                    break;

                case Halt::Kind::t_instance:
                    prefix += fmt::format("(skip-instance {})\n", halt.index);
                    break;

                case Halt::Kind::t_vacuous: {
                    const std::string line = fmt::format("(vacuous {})\n", halt.index);
                    const size_t at = rest.find(line);

                    if (at != std::string::npos) {
                        rest.erase(at, line.size());
                    }

                    break;
                }
            }
        }

        // an extra line is read wherever it stands, and the first for an index is the one taken
        return prefix + rest;
    }
}

namespace
{
    // a run's text with each `I recalled` line replaced by what the kernel said of that search before
    std::string with_recalled(const std::string &text, const std::map<size_t, std::string> &recall)
    {
        if (recall.empty()) {
            return text;
        }

        std::istringstream lines(text);
        std::string line;
        std::string out;

        while (std::getline(lines, line)) {
            std::istringstream words(line);
            size_t index = 0;
            std::string word;

            if (words >> index >> word && word == "recalled" && recall.contains(index)) {
                out += recall.at(index);
                continue;
            }

            out += line + "\n";
        }

        return out;
    }
}

std::uint64_t Compiler::default_checker_memory()
{
    const std::uint64_t installed = physical_memory();

    return installed == 0 ? k_checker_memory : std::min(k_checker_memory, installed / 2);
}

Compiler::KernelAnswer Compiler::run_law_kernel(
    const std::string &statement,
    size_t laws,
    bool certificates,
    const std::map<size_t, std::string> &recall,
    std::uint64_t memory_limit
)
{
    KernelAnswer answer;
    const std::filesystem::path kernel = law_kernel_path();

    const auto fail = [&](std::string why) {
        answer.failure = std::move(why);
        answer.proven.clear();
        return std::move(answer);
    };

    if (kernel.empty()) {
        return fail("there is no 'echo-checker' to check them");
    }

    // certificates always: a law a run settled is offered back to the run after it rather than searched again
    const std::vector<std::string> argv { kernel.string(), "check", "--certificates" };
    answer.proven.assign(laws, false);
    answer.certificates.assign(laws, "");
    answer.refuted.assign(laws, false);
    answer.witnessed.assign(laws, false);
    answer.reasons.assign(laws, "");
    answer.stops.assign(laws, std::nullopt);
    answer.vacuous.assign(laws, false);
    answer.exhausted.assign(laws, "");
    answer.said.assign(laws, {});
    std::vector<bool> answered(laws, false);
    std::string text = statement;
    const std::uint64_t held_at_most = memory_limit == 0 ? default_checker_memory() : memory_limit;

    // the laws the last run answered, and whether it was asked for verdicts alone
    std::vector<bool> heard;
    bool verdicts_only = false;

    // **only a run that ended by itself certifies.** what one that stopped said is offered to the run after it
    for (size_t runs = 0;; runs++) {
        // a search that does not finish is a law that is not proven, never a compile that does not finish
        const CapturedProcess run = run_captured(
            argv,
            k_idle_ms,
            {},
            {},
            text,
            CaptureDeadline::t_idle,
            held_at_most,
            ChildGroup::t_callers
        );
        std::optional<Trying> trying;
        std::string unread;
        const bool stopped = run.timed_out || run.out_of_memory || run.exit_code != 0;
        // how long it took and how much it held depend on the machine: a search stopped by either is never recorded
        const bool cut = run.timed_out || run.out_of_memory;

        // a statement it takes no law of: one that does not read, or a program that has no values to speak of
        if (!cut && run.exit_code != 0 && run.stdout_text.rfind("error ", 0) == 0) {
            const std::string said = run.stdout_text.substr(6, run.stdout_text.find('\n') - 6);

            return fail(fmt::format("'{}' takes no law of this program: {}", kernel.string(), said));
        }

        heard.assign(laws, false);

        if (!read_run(with_recalled(run.stdout_text, recall), laws, answer, answered, heard, trying, unread)) {
            return fail(fmt::format("'{}' answered something other than a verdict: {}", kernel.string(), unread));
        }

        if (!stopped) {
            break;
        }

        // one that never started stopped in no search
        if (!cut && run.stdout_text.empty()) {
            return fail(fmt::format("'{}' did not run (exit {})", kernel.string(), run.exit_code));
        }

        Halt halt;
        if (run.out_of_memory) {
            halt.how = fmt::format(
                "held {} of memory, past the {} it may hold, and was stopped",
                memory_text(run.peak_memory),
                memory_text(held_at_most)
            );
        }
        else if (run.timed_out) {
            halt.how = fmt::format("wrote nothing for {} seconds", k_idle_ms / 1000);
        }
        else {
            halt.how = fmt::format("crashed (exit {})", run.exit_code);
        }

        // the search it said it started and never answered, else the first law it never answered: it
        // stopped checking a certificate it was offered
        if (trying.has_value() && !trying->answered) {
            halt.kind = trying->kind;
            halt.index = trying->index;
            halt.law = trying->law;
        }
        else {
            const auto first = std::find(answered.begin(), answered.end(), false);

            // every law answered: it stopped among counterexamples and witnesses, so the verdicts are asked for
            // again without them, and a run that stops then answers nothing
            if (first == answered.end()) {
                // nothing to certify
                if (std::find(answer.proven.begin(), answer.proven.end(), true) == answer.proven.end()) {
                    heard = answered;
                    break;
                }

                if (verdicts_only) {
                    return fail(fmt::format("'{}' {} after its verdicts, and again when asked for nothing else", kernel.string(), halt.how));
                }

                verdicts_only = true;
                text = rerun_text(statement, answer, answered, verdicts_only);
                continue;
            }

            halt.kind = Halt::Kind::t_law;
            halt.index = static_cast<size_t>(first - answered.begin());
        }

        const bool again = std::any_of(answer.halts.begin(), answer.halts.end(), [&](const Halt &before) {
            return before.kind == halt.kind && before.index == halt.index && before.law == halt.law;
        });

        if (again || runs + 1 >= k_max_runs) {
            return fail(fmt::format("'{}' {}, and again on what was left", kernel.string(), halt.how));
        }

        if (halt.kind == Halt::Kind::t_law) {
            answered[halt.index] = true;
        }

        // a crash is the same crash next time, and the store keeps that answer; going quiet depends on the machine
        if (halt.kind == Halt::Kind::t_lemma && !cut) {
            answer.unproven_lemmas.emplace(halt.index, std::string());
        }

        if (halt.kind == Halt::Kind::t_scoped_lemma && !cut) {
            answer.unproven_scoped.emplace(std::make_pair(halt.index, halt.law), std::string());
        }

        answer.halts.push_back(std::move(halt));
        text = rerun_text(statement, answer, answered, verdicts_only);
    }

    const size_t settled = static_cast<size_t>(std::count(heard.begin(), heard.end(), true));

    if (settled != laws) {
        return fail(fmt::format("'{}' answered {} of {} laws", kernel.string(), settled, laws));
    }

    // which lemmas it took is still an answer: a failure names a loop's stage by it
    if (!certificates) {
        answer.certificates.assign(laws, "");

        for (auto &[position, proof] : answer.lemmas) {
            proof.clear();
        }

        answer.unproven_lemmas.clear();
        answer.fits.clear();
        answer.bounded.clear();
    }

    return answer;
}
