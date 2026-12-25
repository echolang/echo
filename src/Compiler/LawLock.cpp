#include "Compiler/LawLock.h"

#include "AST/ASTIssue.h"
#include "AST/ASTLaw.h"
#include "AST/ASTValueType.h"
#include "Compiler/ArtifactFile.h"

#include <fmt/core.h>
#include <llvm-c/blake3.h>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringExtras.h>

#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace
{
    std::string render_law_lock(const Compiler::LawLock &lock)
    {
        std::string out =
            "# the approved specification of every law of this module. written by `echoc prove --approve-spec`,\n"
            "# never by a build: a law whose specification differs from its line here fails\n"
            "# law <name> <identity> <statement> <definitions> <targets> <axioms>\n"
            "# waive <name> <reason> <statement>\n";

        for (const auto &[name, entry] : lock.laws) {
            out += fmt::format(
                "law {} {} {} {} {} {}\n",
                name, entry.identity, entry.statement, entry.definitions, entry.targets, entry.axioms
            );
        }

        for (const auto &[name, waiver] : lock.waivers) {
            out += fmt::format("waive {} {} {}\n", name, waiver.reason, waiver.statement);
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
            LawLock::Waiver waiver;

            if (!(words >> waiver.reason)) {
                error = fmt::format("line {} names a waiver without its reason", number);
                return std::nullopt;
            }

            words >> waiver.statement;
            lock.waivers[name] = waiver;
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

namespace
{
    typedef Compiler::LawVerdict LawVerdict;

    // a part of a specification, by the name a change to it is reported as
    std::string moved_part(const Compiler::LawLockEntry &approved, const Compiler::KernelStatement::SpecificationParts &now)
    {
        if (approved.statement != now.statement) {
            return "statement";
        }

        if (approved.definitions != now.definitions) {
            return "definitions";
        }

        if (approved.targets != now.targets) {
            return "targets";
        }

        if (approved.axioms != now.axioms) {
            return "axioms";
        }

        return "semantics version";
    }

    Compiler::LawLock::Waiver waiver_line(
        const Compiler::LawResult &result,
        size_t index,
        const std::unordered_map<size_t, std::string> &waived
    )
    {
        const auto stated = waived.find(index);

        return { Compiler::blake3_hex(result.detail), Compiler::blake3_hex(stated != waived.end() ? stated->second : "") };
    }

    // the names two or more of one module's locked results share, each after its first reported. a lock
    // keeps one line per name, so neither could be approved
    std::set<std::string> refuse_shared_names(
        AST::Bundle &bundle,
        const std::vector<Compiler::LawResult> &results,
        const std::vector<size_t> &locked,
        const std::vector<std::optional<AST::CodeRef>> &sites,
        const std::string &lock
    )
    {
        std::map<std::string, size_t> first;
        std::set<std::string> shared;

        for (size_t i : locked) {
            const auto [known, fresh] = first.try_emplace(results[i].name, i);

            if (!fresh) {
                bundle.collector.collect_issue<AST::Issue::LawLockNameShared>(
                    *sites[i],
                    results[i].name,
                    lock,
                    sites[known->second]->token_slice.start_ref()
                );
                shared.insert(results[i].name);
            }
        }

        return shared;
    }
};

void Compiler::check_law_locks(
    AST::Bundle &bundle,
    std::vector<Compiler::LawResult> &results,
    const std::vector<const AST::Module *> &modules,
    const std::vector<std::optional<AST::CodeRef>> &sites,
    const std::unordered_map<size_t, Compiler::KernelStatement::SpecificationParts> &parts,
    const std::unordered_map<size_t, std::string> &waived,
    bool approve,
    Compiler::LawLockLedger &ledger
)
{
    for (const auto &checked : bundle.modules) {
        const AST::Module *module = checked.get();

        if (!module->checks_laws || module->directory.empty()) {
            continue;
        }

        const std::filesystem::path path = Compiler::law_lock_path(module->directory, AST::target_pointer_size());
        const std::string lock_name = path.filename().string();

        // what has a line: a law with a specification, and a waiver
        std::vector<size_t> locked;

        for (size_t i = 0; i < results.size(); i++) {
            if (modules[i] == module && sites[i].has_value()
                && (parts.contains(i) || results[i].verdict == LawVerdict::t_waived)) {
                locked.push_back(i);
            }
        }

        std::optional<Compiler::LawLock> lock;

        if (!approve) {
            std::string error;
            lock = Compiler::read_law_lock(path, error);

            if (!error.empty()) {
                for (size_t i = 0; i < results.size(); i++) {
                    if (modules[i] == module && sites[i].has_value()) {
                        bundle.collector.collect_issue<AST::Issue::LawLockUnreadable>(*sites[i], lock_name, error);
                        ledger.modules[path].unreadable = true;
                        break;
                    }
                }

                // with no law to report it at, settle_law_locks does
                ledger.modules.try_emplace(path);
                continue;
            }

            // a module that keeps no lock has nothing for two names to collide in
            if (!lock.has_value()) {
                continue;
            }
        }

        const std::set<std::string> shared = refuse_shared_names(bundle, results, locked, sites, lock_name);
        Compiler::LawLockLedger::Module &kept = ledger.modules[path];
        kept.refused = kept.refused || !shared.empty();

        for (size_t i = 0; i < results.size(); i++) {
            if (modules[i] == module) {
                kept.names.insert(results[i].name);
            }
        }

        for (size_t i : locked) {
            const std::string &name = results[i].name;

            if (results[i].verdict == LawVerdict::t_waived) {
                kept.now.waivers[name] = waiver_line(results[i], i, waived);
                continue;
            }

            const auto &now = parts.at(i);
            const auto [known, fresh] = kept.now.laws.try_emplace(
                name,
                Compiler::LawLockEntry { now.identity, now.statement, now.definitions, now.targets, now.axioms }
            );

            if (!fresh && known->second.identity != now.identity) {
                kept.disagreeing.push_back(name);
            }
        }

        if (approve) {
            continue;
        }

        for (size_t i : locked) {
            Compiler::LawResult &result = results[i];

            if (shared.contains(result.name)) {
                continue;
            }

            std::optional<std::string> moved;
            bool approved = true;

            if (result.verdict == LawVerdict::t_waived) {
                const auto waiver = lock->waivers.find(result.name);
                const Compiler::LawLock::Waiver now = waiver_line(result, i, waived);

                if (waiver == lock->waivers.end()) {
                    approved = false;
                }
                else if (waiver->second.reason != now.reason) {
                    moved = "waiver";
                }
                else if (waiver->second.statement != now.statement) {
                    moved = waiver->second.statement.empty() ? "statement, which its line does not hold yet," : "statement";
                }
            }
            else {
                const Compiler::KernelStatement::SpecificationParts &now = parts.at(i);
                const auto entry = lock->laws.find(result.name);

                if (entry == lock->laws.end()) {
                    approved = false;
                }
                else if (entry->second.identity != now.identity) {
                    moved = moved_part(entry->second, now);
                }
            }

            if (!approved) {
                bundle.collector.collect_issue<AST::Issue::LawSpecificationNotApproved>(*sites[i], result.name, lock_name);
            }
            else if (moved.has_value()) {
                bundle.collector.collect_issue<AST::Issue::LawSpecificationChanged>(
                    *sites[i],
                    result.name,
                    *moved,
                    lock_name
                );
            }
            else {
                continue;
            }

            result.verdict = LawVerdict::t_unapproved;
        }
    }
}

std::vector<std::string> Compiler::settle_law_locks(const Compiler::LawLockLedger &ledger, bool approve)
{
    std::vector<std::string> problems;

    for (const auto &[path, module] : ledger.modules) {
        for (const std::string &name : module.disagreeing) {
            problems.push_back(fmt::format(
                "the law '{}' states one thing in one program of the module and another in a second, and a line of '{}' "
                "approves one specification. Declare what it calls once for both.",
                name, path.string()
            ));
        }

        if (approve) {
            // a module that has no law and kept no lock is given none
            const bool has_lines = !module.now.laws.empty() || !module.now.waivers.empty();

            if (!module.refused && module.disagreeing.empty() && (has_lines || std::filesystem::exists(path))) {
                Compiler::write_law_lock(path, module.now);
            }

            continue;
        }

        std::string error;
        const std::optional<Compiler::LawLock> lock = Compiler::read_law_lock(path, error);

        if (!error.empty() && !module.unreadable) {
            problems.push_back(fmt::format("'{}' does not read: {}.", path.string(), error));
        }

        if (!lock.has_value()) {
            continue;
        }

        // a law under its new kind, waived or no longer waived, is reported at the law
        const auto gone = [&](const std::string &name, const char *kind) {
            if (!module.names.contains(name)) {
                problems.push_back(fmt::format(
                    "'{}' approves the {} '{}', and the module declares no such law any more. Restore it, or approve that "
                    "it is gone with `echoc prove --approve-spec`.",
                    path.string(), kind, name
                ));
            }
        };

        for (const auto &[name, entry] : lock->laws) {
            gone(name, "law");
        }

        for (const auto &[name, waiver] : lock->waivers) {
            gone(name, "waiver of");
        }
    }

    return problems;
}
