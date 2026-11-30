#include "Compiler/LawLock.h"

#include "Compiler/ArtifactFile.h"

#include <fmt/core.h>
#include <llvm-c/blake3.h>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringExtras.h>

#include <sstream>

namespace
{
    std::string render_law_lock(const Compiler::LawLock &lock)
    {
        std::string out =
            "# the approved specification of every law of this module. written by `echoc prove --approve-spec`,\n"
            "# never by a build: a law whose specification differs from its line here fails\n"
            "# law <name> <identity> <statement> <definitions> <targets> <axioms>\n";

        for (const auto &[name, entry] : lock.laws) {
            out += fmt::format(
                "law {} {} {} {} {} {}\n", name, entry.identity, entry.statement, entry.definitions, entry.targets, entry.axioms);
        }

        for (const auto &[name, reason] : lock.waivers) {
            out += fmt::format("waive {} {}\n", name, reason);
        }

        return out;
    }
};

std::filesystem::path Compiler::law_lock_path(const std::filesystem::path &module_directory, unsigned pointer_size)
{
    return module_directory / (pointer_size == 8 ? std::string("laws.lock") : fmt::format("laws.ptr{}.lock", pointer_size * 8));
}

std::string Compiler::blake3_hex(const std::string &text)
{
    llvm_blake3_hasher hasher;
    llvm_blake3_hasher_init(&hasher);
    llvm_blake3_hasher_update(&hasher, text.data(), text.size());

    uint8_t digest[LLVM_BLAKE3_OUT_LEN];
    llvm_blake3_hasher_finalize(&hasher, digest, LLVM_BLAKE3_OUT_LEN);

    return llvm::toHex(llvm::ArrayRef<uint8_t>(digest, LLVM_BLAKE3_OUT_LEN), true);
}

std::optional<Compiler::LawLock> Compiler::read_law_lock(const std::filesystem::path &path, std::string &error)
{
    const std::optional<std::string> text = read_whole_file(path);

    if (!text.has_value()) {
        return std::nullopt;
    }

    std::istringstream in(text.value());
    LawLock lock;
    std::string line;
    size_t number = 0;

    while (std::getline(in, line)) {
        number++;

        // read as bytes, so a checkout that wrote CRLF still reads
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        if (line.empty() || line.front() == '#') {
            continue;
        }

        std::istringstream words(line);
        std::string kind;
        std::string name;
        words >> kind >> name;

        if (kind == "waive") {
            std::string reason;

            if (!(words >> reason)) {
                error = fmt::format("line {} names a waiver without its reason", number);
                return std::nullopt;
            }

            lock.waivers[name] = reason;
            continue;
        }

        LawLockEntry entry;

        if (kind != "law" || !(words >> entry.identity >> entry.statement >> entry.definitions >> entry.targets >> entry.axioms)) {
            error = fmt::format("line {} is not `law <name> <identity> <statement> <definitions> <targets> <axioms>`", number);
            return std::nullopt;
        }

        lock.laws[name] = entry;
    }

    return lock;
}

bool Compiler::write_law_lock(const std::filesystem::path &path, const Compiler::LawLock &lock)
{
    return write_artifact_file(path, render_law_lock(lock));
}
