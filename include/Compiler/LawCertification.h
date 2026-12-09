#ifndef LAWCERTIFICATION_H
#define LAWCERTIFICATION_H

#pragma once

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

        // the certificate each lemma the kernel took was taken with, by its line's position, when asked for
        std::map<size_t, std::string> lemmas;

        // the lemmas whose search ended without one, by position, when asked for
        std::set<size_t> unproven_lemmas;
    };

    // **the one place a law becomes proven, or refuted.** the statement goes to `echo-checker check`,
    // whose every `proven` and `refuted` comes from a function proven sound in kernel/; nothing else in
    // echoc says so
    KernelAnswer run_law_kernel(const std::string &statement, size_t laws, bool certificates = false);
};

#endif
