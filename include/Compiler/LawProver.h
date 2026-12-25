#ifndef LAWPROVER_H
#define LAWPROVER_H

#pragma once

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace AST
{
    class Bundle;
};

namespace Compiler
{
    struct LawLockLedger;

    enum class LawVerdict
    {
        t_proven,
        t_refuted,
        t_not_proven,

        // it reaches code a law cannot reason about
        t_unprovable,

        // an inherited law the conformer cannot be asked for: `detail` says why. a failure unless waived
        t_unchecked,

        // an inherited law not proven, which the conformer accepted with `unsafe law`: `detail` is its reason
        t_waived,

        // an axiom, accepted without proof. what a proof may apply, like t_proven
        t_assumed,

        // its specification differs from the one `laws.lock` approves
        t_unapproved,

        // the certificate offered from proofs/ does not check, and was written for this law as it is
        t_rejected,

        // that, and it was written before what the law checks changed
        t_stale,

        // there is no kernel to ask
        t_no_kernel
    };

    // can a law's premises all hold, the worse answer last
    enum class LawVacuity
    {
        // it has none, or none were sought
        t_none,

        // the kernel confirmed values that make them true
        t_satisfiable,

        // no such values were found
        t_unknown,

        // they cannot
        t_vacuous,
    };

    // as a report spells it, empty for none
    const char *law_vacuity_text(LawVacuity vacuity);

    // one law, as a run reports it. the diagnostic about a failure is on the collector
    struct LawResult
    {
        std::string module;
        std::string file;
        std::string name;
        std::string detail;
        LawVerdict verdict = LawVerdict::t_not_proven;

        // what the law means and what was checked, BLAKE3 in hex. empty when it was never read
        std::string specification;
        std::string verification;

        // the axioms its specification includes, and the functions whose bodies it verifies
        std::vector<std::string> axioms;
        std::vector<std::string> targets;

        // the laws of its constraints it takes for granted, of a law about every type
        std::vector<std::string> assumes;

        // its premises and claim as Echo reads them
        std::string statement;

        // the values that break it, when the kernel confirmed them
        std::string counterexample;

        LawVacuity vacuity = LawVacuity::t_none;

        // for a law about every type, each type in range whose waiver of a law it assumed leaves it saying
        // nothing there: `Odd, which waives 'transitive'`
        std::vector<std::string> waived_in_range;

        // for a law that assumes laws of its type parameters: no type of the program is shown to keep them all,
        // so what it assumes may contradict itself and the law say nothing
        bool kept_by_no_type = false;
    };

    struct LawRun
    {
        // `--approve-spec`: write each checked module's `laws.lock` from what its laws now state
        bool approve_specifications = false;

        // `--emit-obligations`: where the kernel's statement and the certificates it accepted go
        std::filesystem::path emit_obligations;

        // where certificates the kernel accepted are kept, sealed, to be tried before a search. empty is none
        std::filesystem::path certificate_cache;

        // where proofs are kept for every program of this user. empty is none
        std::filesystem::path proof_store;

        // takes every file of `certificate_cache` this program reads or writes, for prune_certificates
        std::set<std::filesystem::path> *kept_certificates = nullptr;

        // look for values that make each law's premises true, for `vacuity`
        bool witnesses = false;

        // what the run's programs together say of each module's lock. settle_law_locks reads it after the last
        LawLockLedger *ledger = nullptr;

        // `--checker-memory`, in bytes: 0 for the checker's default
        std::uint64_t checker_memory = 0;
    };

    // checks every law the bundle still holds (the ones AST::retire_laws kept) and every law an
    // interface states for each conformer AST::law_obligations names, and reports each failure on the
    // collector. run after the semantic passes, which is the tree a law is about
    std::vector<LawResult> prove_laws(AST::Bundle &bundle, const LawRun &run = {});
};

#endif
