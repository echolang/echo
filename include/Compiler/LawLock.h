#ifndef LAWLOCK_H
#define LAWLOCK_H

#pragma once

#include "AST/ASTBundle.h"
#include "AST/ASTCodeRef.h"
#include "Compiler/KernelStatement.h"
#include "Compiler/LawProver.h"

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Compiler
{
    // one approved specification: its identity and the four parts a change is reported by, or a waiver
    struct LawLockEntry
    {
        std::string identity;
        std::string statement;
        std::string definitions;
        std::string targets;
        std::string axioms;
    };

    // **`laws.lock`, a module's approved specifications.** one line per law, keyed by its name. written by
    // `echoc prove --approve-spec` alone: a build reads it and never writes it, so a specification
    // changes only where somebody approved the change and review can see it
    struct LawLock
    {
        std::map<std::string, LawLockEntry> laws;

        // an inherited law waived, and a hash of the reason
        std::map<std::string, std::string> waivers;
    };

    // `laws.lock` where a pointer is 8 bytes, `laws.ptr32.lock` where it is 4. a law about `usize` or
    // `isize` states something different at each width, so each width is approved on its own
    std::filesystem::path law_lock_path(const std::filesystem::path &module_directory, unsigned pointer_size);

    // BLAKE3 of a text, in hex: every specification and verification identity, and a waiver's reason
    std::string blake3_hex(const std::string &text);

    // nullopt when the module has no lock. `error` set when one exists and does not read
    std::optional<LawLock> read_law_lock(const std::filesystem::path &path, std::string &error);

    bool write_law_lock(const std::filesystem::path &path, const LawLock &lock);

    // each checked module's lock, at the width this run reads `usize` at: written under --approve-spec,
    // compared otherwise
    void check_law_locks(
        AST::Bundle &bundle,
        std::vector<LawResult> &results,
        const std::vector<const AST::Module *> &modules,
        const std::vector<std::optional<AST::CodeRef>> &sites,
        const std::unordered_map<size_t, KernelStatement::SpecificationParts> &parts,
        bool approve
    );
};

#endif
