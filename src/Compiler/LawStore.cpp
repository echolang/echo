#include "Compiler/LawStore.h"

#include "Compiler/BuildLayout.h"

#include <fmt/core.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace
{
    constexpr std::uintmax_t k_store_bytes = 512ull * 1024 * 1024;

    // a proof being written has another ending until it is moved to its place: older than this, its writer is gone
    constexpr std::chrono::hours k_staged_for { 1 };
}

std::filesystem::path Compiler::law_store_directory()
{
    const char *asked = std::getenv("ECO_LAW_STORE");

    if (asked != nullptr && *asked != '\0') {
        return std::string(asked) == "off" ? std::filesystem::path() : std::filesystem::path(asked);
    }

    const std::filesystem::path root = user_cache_root();
    return root.empty() ? root : root / "law-proofs";
}

std::string Compiler::law_store_line(const std::filesystem::path &store)
{
    // read alike everywhere, a separator the line would have to escape included
    const std::string path = store.generic_string();

    // the line has no escapes
    if (path.empty() || path.find_first_of("\"\\\n") != std::string::npos) {
        return "";
    }

    std::error_code error;

    if (std::filesystem::create_directories(store, error)) {
        std::filesystem::permissions(store, std::filesystem::perms::owner_all, error);
    }

    return std::filesystem::is_directory(store, error) ? fmt::format("(store \"{}\")\n", path) : "";
}

void Compiler::trim_law_store(const std::filesystem::path &store)
{
    struct Kept
    {
        std::filesystem::file_time_type written;
        std::uintmax_t bytes;
        std::filesystem::path path;
    };

    std::vector<Kept> files;
    std::uintmax_t total = 0;
    std::error_code error;
    const auto now = std::filesystem::file_time_type::clock::now();

    for (const auto &file : std::filesystem::directory_iterator(store, error)) {
        const std::string name = file.path().filename().string();
        const auto written = file.last_write_time(error);
        const std::uintmax_t bytes = file.is_regular_file(error) ? file.file_size(error) : 0;

        if (error) {
            error.clear();
            continue;
        }

        if (name.ends_with(".proof")) {
            files.push_back({ written, bytes, file.path() });
            total += bytes;
        }
        else if (name.find(".proof.") != std::string::npos && now - written > k_staged_for) {
            std::filesystem::remove(file.path(), error);
        }
    }

    std::sort(files.begin(), files.end(), [](const Kept &a, const Kept &b) {
        return a.written < b.written;
    });

    for (const Kept &file : files) {
        if (total <= k_store_bytes) {
            break;
        }

        std::filesystem::remove(file.path, error);
        total -= file.bytes;
    }
}
