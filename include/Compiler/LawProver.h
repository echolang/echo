#ifndef LAWPROVER_H
#define LAWPROVER_H

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace AST
{
    class Bundle;
};

namespace Compiler
{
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

        // its premises and claim as Echo reads them
        std::string statement;

        // the values that break it, when the kernel confirmed them
        std::string counterexample;

        // `vacuous` when its premises cannot all hold, `satisfiable` when the kernel confirmed values that
        // make them true, `unknown` when no such values were found, empty when it has none or none were sought
        std::string vacuity;
    };

    struct LawRun
    {
        // `--approve-spec`: write each checked module's `laws.lock` from what its laws now state
        bool approve_specifications = false;

        // `--emit-obligations`: where the kernel's statement and the certificates it accepted go
        std::filesystem::path emit_obligations;

        // where certificates the kernel accepted are kept, sealed, to be tried before a search. empty is none
        std::filesystem::path certificate_cache;

        // look for values that make each law's premises true, for `vacuity`
        bool witnesses = false;
    };

    // checks every law the bundle still holds (the ones AST::retire_laws kept) and every law an
    // interface states for each conformer AST::law_obligations names, and reports each failure on the
    // collector. run after the semantic passes, which is the tree a law is about
    std::vector<LawResult> prove_laws(AST::Bundle &bundle, const LawRun &run = {});
};

#endif
