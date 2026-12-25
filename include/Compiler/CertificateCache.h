#ifndef CERTIFICATECACHE_H
#define CERTIFICATECACHE_H

#pragma once

#include "Compiler/KernelStatement.h"
#include "Compiler/LawCertification.h"

#include <cstddef>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace Compiler
{
    // **what past runs kept beside the build for one statement**, each file named by a hash of what it answers
    // and sealed. what is read is only offered: the checker checks it like any certificate, and one that is
    // wrong or missing costs a search and never a verdict
    class CertificateCache
    {
    public:
        // no directory, and nothing is offered or kept
        explicit CertificateCache(std::filesystem::path directory) : _directory(std::move(directory)) {};

        bool is_open() const { return !_directory.empty(); }

        // everything known of this statement's lines, added to it as offers. `verifications` is each law's identity,
        // in the order added
        void offer(KernelStatement &statement, const KernelStatement::Rendered &rendered, const std::vector<std::string> &verifications);

        // what the checker said of each law whose search ran out before, by its line
        const std::map<size_t, std::string> &recall() const { return _recall; }

        // what the checker answered, written where the next run looks. `used` takes every file this statement has
        void keep(const KernelAnswer &answer, std::set<std::filesystem::path> *used);

    private:
        typedef std::vector<std::filesystem::path> Files;

        std::filesystem::path file_of(const std::string &key, const char *extension) const { return _directory / (key + extension); }

        // one file a line, each offered by the line's position
        void offer_lines(
            KernelStatement &statement,
            const std::vector<std::string> &keys,
            const char *extension,
            Files &files,
            void (KernelStatement::*add)(size_t, const std::string &)
        );

        void offer_unproven_lemmas(KernelStatement &statement, const KernelStatement::Rendered &rendered);
        void offer_scoped_lemmas(KernelStatement &statement, const KernelStatement::Rendered &rendered);
        void offer_exhausted(KernelStatement &statement);
        void offer_asides(KernelStatement &statement, const KernelStatement::Rendered &rendered);

        void keep_proofs(const std::map<size_t, std::string> &proofs, const Files &files);
        void keep_scoped_lemmas(const KernelAnswer &answer);
        void keep_asides(const KernelAnswer &answer);
        void keep_exhausted(const KernelAnswer &answer);
        void keep_unproven_lemmas(const KernelAnswer &answer);

        std::filesystem::path _directory;

        // the checker whose searches a file that says one found nothing speaks of, empty when it does not say
        std::string _checker;

        // each law line's certificate, and which of them there was one for
        Files _laws;
        std::vector<bool> _found;

        Files _lemmas;
        Files _unproven;
        Files _scoped;
        Files _fits;
        Files _bounded;
        Files _exhausted;
        std::filesystem::path _asides;

        std::map<size_t, std::string> _recall;
        std::set<std::filesystem::path> _used;
    };

    // removes what no program of the run read, so a store holds one run's certificates at most
    void prune_certificates(const std::filesystem::path &cache, const std::set<std::filesystem::path> &kept);
};

#endif
