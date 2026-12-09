#include "Compiler/LawCertification.h"

#include "Compiler/ArtifactFile.h"
#include "Compiler/HostTool.h"
#include "Compiler/LawLock.h"

#include <fmt/core.h>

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

Compiler::KernelAnswer Compiler::run_law_kernel(const std::string &statement, size_t laws, bool certificates)
{
    KernelAnswer answer;
    const std::filesystem::path kernel = law_kernel_path();

    if (kernel.empty()) {
        answer.failure = "there is no 'echo-checker' to check them";
        return answer;
    }

    // a search that does not finish is a law that is not proven, never a compile that does not finish
    constexpr unsigned k_deadline_ms = 300000;
    std::vector<std::string> argv { kernel.string(), "check" };

    if (certificates) {
        argv.push_back("--certificates");
    }

    const CapturedProcess run = run_captured(argv, k_deadline_ms, {}, {}, statement);

    if (run.timed_out) {
        answer.failure = fmt::format("'{}' did not answer within {} seconds", kernel.string(), k_deadline_ms / 1000);
        return answer;
    }

    if (run.exit_code != 0) {
        answer.failure = fmt::format("'{}' did not run (exit {})", kernel.string(), run.exit_code);
        return answer;
    }

    // `<index> proven [certificate]` or `<index> unproven`, one per law, and `<index> refuted`,
    // `<index> witnessed`, `<index> vacuous`, `<index> why REASON`, `<index> stopped (PATH) WHAT N`,
    // `lemma N CERTIFICATE` and `lemma N unproven`, N the lemma line's position.
    // anything else is no answer at all
    answer.proven.assign(laws, false);
    answer.certificates.assign(laws, "");
    answer.refuted.assign(laws, false);
    answer.witnessed.assign(laws, false);
    answer.reasons.assign(laws, "");
    answer.stops.assign(laws, std::nullopt);
    answer.vacuous.assign(laws, false);
    std::istringstream lines(run.stdout_text);
    std::string line;
    size_t answered = 0;

    while (std::getline(lines, line)) {
        std::istringstream words(line);
        size_t index = 0;
        std::string verdict;

        if (line.rfind("lemma ", 0) == 0) {
            std::istringstream lemma(line.substr(6));
            size_t position = 0;

            if (lemma >> position) {
                std::string rest;
                std::getline(lemma >> std::ws, rest);

                if (rest == "unproven") {
                    answer.unproven_lemmas.insert(position);
                }
                else {
                    answer.lemmas[position] = std::move(rest);
                }

                continue;
            }
        }

        if (words >> index >> verdict && index < laws && verdict == "why") {
            std::getline(words >> std::ws, answer.reasons[index]);
            continue;
        }

        if (index < laws && (verdict == "refuted" || verdict == "witnessed" || verdict == "vacuous")) {
            (verdict == "refuted" ? answer.refuted : verdict == "witnessed" ? answer.witnessed : answer.vacuous)[index] = true;
            continue;
        }

        if (index < laws && verdict == "stopped") {
            std::string path;
            KernelStop stop;

            if (std::getline(words >> std::ws, path, ')') && words >> stop.what >> stop.index) {
                std::istringstream steps(path.substr(path.find('(') + 1));
                size_t step = 0;

                while (steps >> step) {
                    stop.path.push_back(step);
                }

                answer.stops[index] = std::move(stop);
                continue;
            }
        }

        if (index >= laws || (verdict != "proven" && verdict != "unproven")) {
            answer.failure = fmt::format("'{}' answered something other than a verdict: {}", kernel.string(), line);
            answer.proven.clear();
            return answer;
        }

        answer.proven[index] = verdict == "proven";
        std::getline(words >> std::ws, answer.certificates[index]);
        answered++;
    }

    if (answered != laws) {
        answer.failure = fmt::format("'{}' answered {} of {} laws", kernel.string(), answered, laws);
        answer.proven.clear();
    }

    return answer;
}
