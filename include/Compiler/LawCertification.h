#ifndef LAWCERTIFICATION_H
#define LAWCERTIFICATION_H

#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace Compiler
{
    // what a verification identity says was checked: a different kernel is a different check. the old
    // binary name, kept so that renaming it moved no identity
    constexpr const char *k_kernel_version = "echo-kernel 1";

    // `echo-checker`: ECHO_CHECKER when set, else beside this echoc. empty when there is none
    std::filesystem::path law_kernel_path();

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

        // the certificate each lemma the kernel took was taken with, by its function's index, when asked for
        std::map<size_t, std::string> lemmas;
    };

    // **the one place a law becomes proven, or refuted.** the statement goes to `echo-checker check`,
    // whose every `proven` and `refuted` comes from a function proven sound in kernel/; nothing else in
    // echoc says so
    KernelAnswer run_law_kernel(const std::string &statement, size_t laws, bool certificates = false);
};

#endif
