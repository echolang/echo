#ifndef LAWCERTIFICATION_H
#define LAWCERTIFICATION_H

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Compiler
{
    // what a verification identity says was checked: a different kernel is a different check. the old
    // binary name, kept so that renaming it moved no identity
    constexpr const char *k_kernel_version = "echo-kernel 1";

    // `echo-checker`: ECHO_CHECKER when set, else beside this echoc. empty when there is none
    std::filesystem::path law_kernel_path();

    // the hash of that binary's bytes, what a search it ran out of is recorded under. empty when there is none
    const std::string &law_kernel_identity();

    // where the kernel's search of a law it did not prove stopped: the continuation it took at each step of
    // the law's hint, and what it did not show at the step that reached. never a verdict
    struct KernelStop
    {
        std::vector<size_t> path;

        // goal, premise, smaller, defined, shown, split, blocked or read
        std::string what;

        // which premise, or which of the law's definedness conditions
        size_t index = 0;

        // the facts the branch had and what it still had to show, as the kernel writes terms
        std::vector<std::string> known;
        std::string goal;
    };

    // a search the checker crashed in or went quiet in. it is left out of a second run over the rest, so
    // one search costs its own answer and never the run's
    struct KernelHalt
    {
        enum class Kind
        {
            t_law,
            t_lemma,
            t_totality,
            t_vacuous,

            // that what a function answers fits, searched for once a contract of it is proven
            t_fits,

            // what a generic law read at a type assumes there, searched for once the generic law is proven
            t_instance,

            // a lemma line searched again under a law line's assumptions
            t_scoped_lemma,
        };

        Kind kind = Kind::t_law;

        // the law's line, the lemma line's position, or the function's index in the statement
        size_t index = 0;

        // for a lemma searched under a law's assumptions, that law's line
        size_t law = 0;

        // how the run ended, as a sentence's end: "crashed (exit 134)"
        std::string how;
    };

    // what the kernel said of each law of a statement, in the statement's order
    struct KernelAnswer
    {
        // empty when it answered
        std::string failure;
        std::vector<bool> proven;

        // the certificate of each proven law, when asked for
        std::vector<std::string> certificates;

        // the laws a `(refute ...)` line broke, and the ones a `(witness ...)` line satisfied
        std::vector<bool> refuted;
        std::vector<bool> witnessed;

        // why a certificate offered from outside was refused, empty for every other law
        std::vector<std::string> reasons;

        // where the search of each law it did not prove stopped, when it said
        std::vector<std::optional<KernelStop>> stops;

        // the laws whose premises it showed never all hold
        std::vector<bool> vacuous;

        // the certificate each lemma the kernel took was taken with, by its line's position, empty when
        // not asked for
        std::map<size_t, std::string> lemmas;

        // the lemmas whose search ended without one, by position, with the hash of what it searched with,
        // when asked for. empty for one a run stopped in
        std::map<size_t, std::string> unproven_lemmas;

        // the same for a lemma searched under a law line's assumptions, by the lemma's position and the law's line
        std::map<std::pair<size_t, size_t>, std::string> scoped_lemmas;
        std::map<std::pair<size_t, size_t>, std::string> unproven_scoped;

        // the certificate that what a contract's function answers fits, by the contract's law line, when asked for
        std::map<size_t, std::string> fits;

        // the certificate that what a contract bounds the length of is handed, by the contract's law line
        std::map<size_t, std::string> bounded;

        // what each search for a fact no line asked for came to, by the hash of what it searched with: a
        // certificate, or nothing
        std::map<std::string, std::string> asides;

        // the searches runs of the checker stopped in, in the order they did
        std::vector<KernelHalt> halts;

        // for each law whose search ran to the end of its counts, the hash of what it searched with
        std::vector<std::string> exhausted;

        // what the kernel said of each law beyond its verdict, its stop and the facts there, as it wrote it
        std::vector<std::vector<std::string>> said;
    };

    // **the one place a law becomes proven, or refuted.** the statement goes to `echo-checker check`,
    // whose every `proven` and `refuted` comes from a function proven sound in kernel/; nothing else in
    // echoc says so. a run that crashes or goes quiet keeps what it answered, and the rest is checked
    // again without the search it stopped in, what was settled offered back as cached
    // `recall`: what the kernel said of a law whose search ran out before, said again where it answers `recalled`
    // `memory_limit`: the bytes a run may hold before it is stopped, as a search that ran out of time is,
    // 0 for `default_checker_memory()`
    KernelAnswer run_law_kernel(
        const std::string &statement,
        size_t laws,
        bool certificates = false,
        const std::map<size_t, std::string> &recall = {},
        std::uint64_t memory_limit = 0
    );

    // what a checker may hold when `--checker-memory` does not say: 8 GB, or half the machine's memory
    // where that is less
    std::uint64_t default_checker_memory();
};

#endif
