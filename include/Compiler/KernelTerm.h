#ifndef KERNELTERM_H
#define KERNELTERM_H

#pragma once

#include "Compiler/KernelStatement.h"
#include "Proof/ProofTerm.h"

#include <optional>
#include <string>
#include <vector>

namespace Compiler
{
    // an atom the kernel wrote back, `(same t u)` or `(defined t)`, as a sentence's worth of text.
    // `params` stand for its variables 0, 1, ...; none for a shape with no term here
    std::optional<std::string> kernel_atom_text(
        Proof::TermStore &store,
        const std::string &wire,
        const KernelStatement::Rendered &rendered,
        const std::vector<Proof::term_id_t> &params
    );
};

#endif
