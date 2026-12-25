#include "Compiler/CertificateCache.h"

#include "Compiler/ArtifactFile.h"
#include "Compiler/ArtifactSeal.h"
#include "Compiler/LawLock.h"

#include <fmt/core.h>

#include <algorithm>
#include <array>
#include <optional>
#include <sstream>
#include <string_view>

namespace
{
    // what a cached certificate's seal is keyed under
    constexpr const char *k_certificate_seal = "law-certificate";

    // a law line's certificate, and a domain, model or loop lemma's
    constexpr const char *k_law = ".cert";
    constexpr const char *k_lemma = ".lemma";

    // a lemma this checker searched for in vain, by the hash of what the search read
    constexpr const char *k_unproven = ".unproven";

    // the lemmas searched under a law line's assumptions, a file per law line: `N PROOF` lines, and
    // `N unproven CHECKER HASH` lines for one this checker found nothing for
    constexpr const char *k_scoped = ".scoped";

    // that what a contract's function answers fits, and that what a contract bounds the length of is handed
    constexpr const char *k_fits = ".fits";
    constexpr const char *k_bounded = ".bounded";

    // a search that ran to the end of its counts, by the hash of what it searched with and what was said of it
    constexpr const char *k_exhausted = ".exhausted";

    // a search for a fact no line asks for reads the whole statement, so what each came to is one file of it:
    // `HASH PROOF`, or `HASH` alone for one this checker found nothing for
    constexpr const char *k_asides = ".asides";

    constexpr std::array<std::string_view, 8> k_kinds = {
        k_law, k_lemma, k_unproven, k_scoped, k_fits, k_bounded, k_exhausted, k_asides
    };

    // what a run before kept in this file, if this user's echoc wrote it
    std::optional<std::string> read_sealed(const std::filesystem::path &file)
    {
        return Compiler::artifact_is_sealed(file, k_certificate_seal) ? Compiler::read_whole_file(file) : std::nullopt;
    }

    void write_sealed(const std::filesystem::path &file, const std::string &text)
    {
        if (Compiler::write_artifact_file(file, text)) {
            Compiler::seal_artifact(file, k_certificate_seal);
        }
    }

    // left alone where it says so already
    void keep_sealed(const std::filesystem::path &file, const std::string &text)
    {
        if (Compiler::read_whole_file(file) != text) {
            write_sealed(file, text);
        }
    }
};

void Compiler::CertificateCache::offer(
    Compiler::KernelStatement &statement,
    const Compiler::KernelStatement::Rendered &rendered,
    const std::vector<std::string> &verifications
)
{
    if (!is_open()) {
        return;
    }

    _checker = Compiler::law_kernel_identity();

    for (const std::string &key : statement.certificate_keys(rendered, verifications)) {
        _laws.push_back(file_of(key, k_law));
        const std::optional<std::string> proof = read_sealed(_laws.back());

        _found.push_back(proof.has_value());

        if (proof.has_value()) {
            statement.add_cached(_laws.size() - 1, *proof);
        }
    }

    offer_lines(statement, KernelStatement::lemma_keys(rendered), k_lemma, _lemmas, &KernelStatement::add_cached_lemma);
    offer_unproven_lemmas(statement, rendered);
    offer_scoped_lemmas(statement, rendered);
    offer_lines(statement, KernelStatement::fits_keys(rendered), k_fits, _fits, &KernelStatement::add_cached_fits);
    offer_lines(statement, KernelStatement::bounded_keys(rendered), k_bounded, _bounded, &KernelStatement::add_cached_bounded);
    offer_exhausted(statement);
    offer_asides(statement, rendered);
}

void Compiler::CertificateCache::offer_lines(
    Compiler::KernelStatement &statement,
    const std::vector<std::string> &keys,
    const char *extension,
    Compiler::CertificateCache::Files &files,
    void (Compiler::KernelStatement::*add)(size_t, const std::string &)
)
{
    for (const std::string &key : keys) {
        files.push_back(file_of(key, extension));

        if (const std::optional<std::string> proof = read_sealed(files.back())) {
            (statement.*add)(files.size() - 1, *proof);
        }
    }
}

void Compiler::CertificateCache::offer_unproven_lemmas(Compiler::KernelStatement &statement, const Compiler::KernelStatement::Rendered &rendered)
{
    if (_checker.empty()) {
        return;
    }

    for (const std::string &key : KernelStatement::unproven_lemma_keys(rendered, _checker)) {
        _unproven.push_back(file_of(key, k_unproven));

        // what the search read is the file's one line: on anything else it searches again
        const std::optional<std::string> hash = read_sealed(_unproven.back());

        if (hash.has_value() && !hash->empty()) {
            statement.add_unproven_lemma(_unproven.size() - 1, *hash);
        }
    }
}

void Compiler::CertificateCache::offer_scoped_lemmas(Compiler::KernelStatement &statement, const Compiler::KernelStatement::Rendered &rendered)
{
    const std::string by_this_checker = fmt::format("unproven {} ", _checker);

    for (const std::string &key : KernelStatement::scoped_lemma_keys(rendered)) {
        _scoped.push_back(file_of(key, k_scoped));
        const size_t law = _scoped.size() - 1;
        std::istringstream lines(read_sealed(_scoped.back()).value_or(""));
        std::string line;

        while (std::getline(lines, line)) {
            std::istringstream words(line);
            size_t lemma = 0;
            std::string rest;

            if (!(words >> lemma) || !std::getline(words >> std::ws, rest)) {
                continue;
            }

            if (!rest.starts_with("unproven ")) {
                statement.add_cached_scoped_lemma(lemma, law, rest);
            }
            else if (!_checker.empty() && rest.starts_with(by_this_checker)) {
                statement.add_unproven_scoped_lemma(lemma, law, rest.substr(by_this_checker.size()));
            }
        }
    }
}

void Compiler::CertificateCache::offer_exhausted(Compiler::KernelStatement &statement)
{
    if (_checker.empty()) {
        return;
    }

    for (size_t k = 0; k < _laws.size(); k++) {
        _exhausted.push_back(file_of(Compiler::blake3_hex(_checker + "\n" + _laws[k].stem().string()), k_exhausted));
        const std::optional<std::string> kept = read_sealed(_exhausted.back());

        if (kept.has_value() && !_found[k]) {
            const size_t end = kept->find('\n');
            statement.add_exhausted(k, kept->substr(0, end));
            _recall.emplace(k, end == std::string::npos ? std::string() : kept->substr(end + 1));
        }
    }
}

void Compiler::CertificateCache::offer_asides(Compiler::KernelStatement &statement, const Compiler::KernelStatement::Rendered &rendered)
{
    if (_checker.empty()) {
        return;
    }

    _asides = file_of(Compiler::blake3_hex(_checker + "\n" + rendered.text() + rendered.contracts), k_asides);

    std::istringstream lines(read_sealed(_asides).value_or(""));
    std::string line;

    while (std::getline(lines, line)) {
        const size_t end = line.find(' ');
        statement.add_aside(line.substr(0, end), end == std::string::npos ? std::string() : line.substr(end + 1));
    }
}

void Compiler::CertificateCache::keep(const Compiler::KernelAnswer &answer, std::set<std::filesystem::path> *used)
{
    if (!is_open() || !answer.failure.empty()) {
        return;
    }

    std::error_code error;
    std::filesystem::create_directories(_directory, error);

    // one that no longer checked was searched for again, and the one found replaces it
    for (size_t k = 0; k < _laws.size(); k++) {
        if (answer.proven[k] && !answer.certificates[k].empty()
            && (!_found[k] || Compiler::read_whole_file(_laws[k]) != answer.certificates[k])) {
            write_sealed(_laws[k], answer.certificates[k]);
        }
    }

    _used.insert(_laws.begin(), _laws.end());
    _used.insert(_lemmas.begin(), _lemmas.end());

    keep_proofs(answer.lemmas, _lemmas);
    keep_scoped_lemmas(answer);
    keep_proofs(answer.fits, _fits);
    keep_proofs(answer.bounded, _bounded);
    keep_asides(answer);
    keep_exhausted(answer);
    keep_unproven_lemmas(answer);

    if (used != nullptr) {
        used->merge(_used);
    }
}

void Compiler::CertificateCache::keep_proofs(const std::map<size_t, std::string> &proofs, const Compiler::CertificateCache::Files &files)
{
    for (const auto &[line, proof] : proofs) {
        if (line < files.size() && !proof.empty()) {
            _used.insert(files[line]);
            keep_sealed(files[line], proof);
        }
    }
}

void Compiler::CertificateCache::keep_scoped_lemmas(const Compiler::KernelAnswer &answer)
{
    // each law line's, as this run took or searched in vain for them
    std::map<size_t, std::string> kept;

    for (const auto &[key, proof] : answer.scoped_lemmas) {
        if (!proof.empty()) {
            kept[key.second] += fmt::format("{} {}\n", key.first, proof);
        }
    }

    for (const auto &[key, hash] : answer.unproven_scoped) {
        if (!hash.empty() && !_checker.empty()) {
            kept[key.second] += fmt::format("{} unproven {} {}\n", key.first, _checker, hash);
        }
    }

    keep_proofs(kept, _scoped);
}

void Compiler::CertificateCache::keep_asides(const Compiler::KernelAnswer &answer)
{
    if (_asides.empty()) {
        return;
    }

    std::string kept;

    for (const auto &[hash, proof] : answer.asides) {
        kept += proof.empty() ? hash + "\n" : fmt::format("{} {}\n", hash, proof);
    }

    _used.insert(_asides);

    if (!kept.empty()) {
        keep_sealed(_asides, kept);
    }
}

void Compiler::CertificateCache::keep_exhausted(const Compiler::KernelAnswer &answer)
{
    for (size_t k = 0; k < _exhausted.size(); k++) {
        if (answer.proven[k] || answer.exhausted[k].empty()) {
            continue;
        }

        _used.insert(_exhausted[k]);

        if (_recall.contains(k)) {
            continue;
        }

        std::string kept = answer.exhausted[k] + "\n";

        for (const std::string &line : answer.said[k]) {
            kept += line + "\n";
        }

        kept += fmt::format("{} exhausted {}\n", k, answer.exhausted[k]);

        write_sealed(_exhausted[k], kept);
    }
}

void Compiler::CertificateCache::keep_unproven_lemmas(const Compiler::KernelAnswer &answer)
{
    _used.insert(_unproven.begin(), _unproven.end());
    keep_proofs(answer.unproven_lemmas, _unproven);
}

void Compiler::prune_certificates(const std::filesystem::path &cache, const std::set<std::filesystem::path> &kept)
{
    std::error_code error;

    for (const auto &file : std::filesystem::directory_iterator(cache, error)) {
        const std::string kind = file.path().extension().string();

        if (std::ranges::find(k_kinds, kind) != k_kinds.end() && !kept.contains(file.path())) {
            std::filesystem::remove(file.path(), error);
            std::filesystem::remove(Compiler::seal_path_of(file.path()), error);
        }
    }
}
