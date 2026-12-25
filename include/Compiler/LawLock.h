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
#include <set>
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

        // an inherited law waived: a hash of the reason, and one of what the law states, which a line
        // written before locks kept it has not
        struct Waiver
        {
            std::string reason;
            std::string statement;
        };

        std::map<std::string, Waiver> waivers;
    };

    // what every program of one run says of a lock: a module's laws are read once per program, and the
    // lock answers for all of them
    struct LawLockLedger
    {
        struct Module
        {
            // every law and waiver this run would write, and every name a law of the module has
            LawLock now;
            std::set<std::string> names;

            // two laws share a name, or one states different things in two programs: nothing is written
            bool refused = false;

            // the lock does not read, and a law of the module already says so
            bool unreadable = false;

            std::vector<std::string> disagreeing;
        };

        std::map<std::filesystem::path, Module> modules;
    };

    // `laws.lock` where a pointer is 8 bytes, `laws.ptr32.lock` where it is 4. a law about `usize` or
    // `isize` states something different at each width, so each width is approved on its own
    std::filesystem::path law_lock_path(const std::filesystem::path &module_directory, unsigned pointer_size);

    // BLAKE3 of a text, in hex: every specification and verification identity, and a waiver's reason
    std::string blake3_hex(const std::string &text);

    // nullopt when the module has no lock. `error` set when one exists and does not read
    std::optional<LawLock> read_law_lock(const std::filesystem::path &path, std::string &error);

    bool write_law_lock(const std::filesystem::path &path, const LawLock &lock);

    // each checked module's lock, at the width this run reads `usize` at: compared, unless `approve`.
    // a module with no law left is one too, its lock may still approve some.
    // `ledger` takes what settle_law_locks writes or holds against it. `waived` is what each result's
    // waived law states, empty for the others
    void check_law_locks(
        AST::Bundle &bundle,
        std::vector<LawResult> &results,
        const std::vector<const AST::Module *> &modules,
        const std::vector<std::optional<AST::CodeRef>> &sites,
        const std::unordered_map<size_t, KernelStatement::SpecificationParts> &parts,
        const std::unordered_map<size_t, std::string> &waived,
        bool approve,
        LawLockLedger &ledger
    );

    // after a run's last program: writes each lock under `approve`, else a sentence for every line that no
    // law of the module answers any more
    std::vector<std::string> settle_law_locks(const LawLockLedger &ledger, bool approve);
};

#endif
