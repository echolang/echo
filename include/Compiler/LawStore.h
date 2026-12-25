#ifndef LAWSTORE_H
#define LAWSTORE_H

#pragma once

#include <filesystem>
#include <string>

namespace Compiler
{
    // **the proofs a search found, kept for every program of this user**, named by a hash of what each states.
    // the checker reads and writes it itself, and checks what it reads like any certificate: a file that is
    // wrong or missing costs a search and never a verdict. empty where there is none, or `ECO_LAW_STORE=off`.
    // `ECO_LAW_STORE` names another directory
    std::filesystem::path law_store_directory();

    // the line that tells the checker of `store`, which is made here; empty for a store that cannot be used
    std::string law_store_line(const std::filesystem::path &store);

    // the oldest proofs removed until what is left is small enough to keep
    void trim_law_store(const std::filesystem::path &store);
};

#endif
