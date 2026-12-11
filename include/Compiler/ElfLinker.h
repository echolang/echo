#ifndef ELFLINKER_H
#define ELFLINKER_H

#pragma once

#include <string>
#include <utility>
#include <vector>

namespace Compiler
{
    class CodegenTarget;

    // **the lld inside echoc**, a linux cross build's ELF linker. clang is given `--ld-path=<this echoc>`;
    // the child it spawns is ld.lld for that one process, because this variable is set
    inline constexpr const char *k_elf_linker_env = "ECO_INTERNAL_LINK_ELF";

    // this echoc was built with lld (`-DECO_LLD=ON`)
    bool has_elf_linker();

    // ld.lld over argv[1..]. argv[0] is whatever spawned us; lld is told it is `ld.lld`
    int run_elf_linker(int argc, char **argv);

    // clang words that hand this row's link to the lld inside echoc. empty on a row that does not
    void append_elf_linker_args(std::vector<std::string> &argv, const CodegenTarget &row);

    // spawn environment so the echoc a tool runs as its linker becomes ld.lld
    std::vector<std::pair<std::string, std::string>> elf_linker_environment();

    // elf_linker_environment on a row that links through the lld inside echoc, else empty
    std::vector<std::pair<std::string, std::string>> link_environment(const CodegenTarget &row);
};

#endif
