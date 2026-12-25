#include "Compiler/ModuleCache.h"

#include "Compiler/ArtifactFile.h"
#include "Compiler/ArtifactSeal.h"
#include "Compiler/TargetSubtarget.h"
#include "eco.h"

#if ECO_USE_EMBEDDED_STDLIB
#include "stdlib_embedded.h"
#endif

#include <llvm/Config/llvm-config.h>

#include <fmt/core.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string_view>
#include <vector>

namespace
{

using Compiler::k_fnv_offset_basis;

bool ident_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c == '_';
}

bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// whether the line holding `at` is a comment up to `at`: a `//` line, or a `*` / `/*` line of a
// block comment that has not closed before `at`. a declaration never starts such a line
bool in_comment_line(const std::string &bytes, size_t at)
{
    size_t start = bytes.rfind('\n', at);
    start = start == std::string::npos ? 0 : start + 1;

    size_t first = start;
    while (first < at && (bytes[first] == ' ' || bytes[first] == '\t')) {
        first++;
    }

    const std::string_view lead(bytes.data() + first, at - first);

    if (lead.starts_with("//")) {
        return true;
    }

    if (lead.starts_with("*") || lead.starts_with("/*")) {
        return lead.find("*/") == std::string_view::npos;
    }

    return false;
}

// whether the word `extension` at `at` can be the start of an extension declaration,
// `[visibility] extension Type {` at file or namespace scope (Parser::starts_extension).
// everywhere else `extension` is an ordinary identifier, and these are what it then is:
// a variable or named argument (`$extension`), a member or a static (`->extension`,
// `.extension(`, `Upload::extension(`), a function's name (`function extension(`), or a word in
// a comment. **only what certainly is not the keyword is refused**: a false yes is a cache
// miss, a false no a stale object
bool may_declare_extension(const std::string &bytes, size_t at, size_t after)
{
    if (at > 0) {
        const char before = bytes[at - 1];

        if (before == '$' || before == '.' || before == '>' || before == ':') {
            return false;
        }
    }

    size_t back = at;
    while (back > 0 && is_space(bytes[back - 1])) {
        back--;
    }

    constexpr std::string_view function_word = "function";
    if (back >= function_word.size()
        && std::string_view(bytes.data() + back - function_word.size(), function_word.size()) == function_word
        && (back == function_word.size() || !ident_char(bytes[back - function_word.size() - 1]))) {
        return false;
    }

    size_t next = after;
    while (next < bytes.size() && is_space(bytes[next])) {
        next++;
    }

    if (next < bytes.size()) {
        const char c = bytes[next];
        const bool qualified = c == ':' && next + 1 < bytes.size() && bytes[next + 1] == ':';

        if (!qualified && std::string_view(":;,).=}]'\"`").find(c) != std::string_view::npos) {
            return false;
        }
    }

    return !in_comment_line(bytes, at);
}

};

// `extension` is the block that gives a type something from a module the type's users may not
// reach. a comment or a string that happens to hold the word is a false miss of the cache, never a
// stale object
bool Compiler::source_declares_an_extension(const std::string &bytes)
{
    constexpr std::string_view word = "extension";
    size_t from = 0;

    while (from < bytes.size()) {
        const size_t at = bytes.find(word.data(), from, word.size());

        if (at == std::string::npos) {
            return false;
        }

        const size_t after = at + word.size();
        const bool whole = (at == 0 || !ident_char(bytes[at - 1]))
            && (after >= bytes.size() || !ident_char(bytes[after]));

        if (whole && may_declare_extension(bytes, at, after)) {
            return true;
        }

        from = at + 1;
    }

    return false;
}

std::vector<std::string> Compiler::embedded_stdlib_relative_paths()
{
#if ECO_USE_EMBEDDED_STDLIB
    return EmbeddedModule::relative_paths();
#else
    return {};
#endif
}

std::optional<std::string> Compiler::embedded_stdlib_manifest_text()
{
#if ECO_USE_EMBEDDED_STDLIB
    return EmbeddedModule::manifest_text();
#else
    return std::nullopt;
#endif
}

std::optional<std::string> Compiler::embedded_stdlib_content(const std::filesystem::path &path)
{
#if ECO_USE_EMBEDDED_STDLIB
    return EmbeddedModule::content_of(path);
#else
    (void)path;
    return std::nullopt;
#endif
}

bool Compiler::fold_target_environment(
    const CompilerOptions &options,
    uint64_t &digest,
    std::string &out_error
)
{
    // once, into a local: normalizing a triple parses and reallocates, and both folds below want the same
    // string
    const std::string triple = options.codegen.effective_triple();

    digest = fnv1a64(triple, digest);

    // **and which CPU inside that triple**, which the triple does not say. Two builds differing only in
    // `--target-cpu` produce different instructions in every module that has a loop, so without this one of
    // them is served the other's object - the unsound-cache case rather than the ineffective one. The
    // *resolved* pair and not the request, because the platform baseline changing is the same difference
    // wearing no flag at all
    Subtarget subtarget;

    if (!resolve_subtarget(triple, options.target_cpu, options.target_features, subtarget, out_error)) {
        return false;
    }

    digest = fnv1a64(subtarget_signature(subtarget), digest);

    return true;
}

bool Compiler::compute_module_keys(
    const std::vector<const Parser::ModuleManifest *> &manifests,
    const CompilerOptions &options,
    const TargetFacts &facts,
    const std::set<std::string> &modules_with_tests,
    const Parser::ActiveTargets &active_targets,
    bool optimize,
    const BuildLayout &layout,
    const std::map<std::string, uint64_t> *interface_digests,
    std::map<std::string, ModuleCacheKey> &out_keys,
    std::string &out_error
)
{
    out_keys.clear();

    // everything about *this compiler* and *this target* that changes what an object contains. Fold once and
    // reuse: it is the same for every module in the build
    //
    // the build mode is here because assertions_enabled() decides whether a body carries its asserts at all,
    // and `-O` because a cached release object must never be folded against a fresh debug one. `-O` bypasses
    // the cache today, so it cannot collide - but that is the caller's behaviour, not this key's, and a key
    // that depends on a caller staying the way it is has the wrong inputs
    //
    // allocation tracking is a third one, and it is *not* covered by the build mode: it decides whether a
    // body's allocations go through the counting seam or straight to the allocator, which is a difference in
    // every module that allocates. --explain-memory is deliberately absent - it only changes the entry
    // module, which is never cached, and it already implies this one
    uint64_t environment = k_fnv_offset_basis;
    environment = fnv1a64(std::string(ECO_MODULE_CACHE_VERSION), environment);
    environment = fnv1a64(std::string(LLVM_VERSION_STRING), environment);

    // a release binary's stdlib paths are `stdlib:/...`; a checkout's are
    // the build machine's STDLIB_SOURCE_DIR. they share `~/.cache/echo/stdlib`
    // and the key otherwise folds only the filename, so without this a `-g`
    // object from one is served to the other with DWARF that names the
    // wrong files
    environment = fnv1a64(
#if ECO_USE_EMBEDDED_STDLIB
        std::string("embed"),
#else
        std::string("disk"),
#endif
        environment
    );

    // the triple and the CPU inside it, shared with the C object cache - see fold_target_environment
    if (!fold_target_environment(options, environment, out_error)) {
        return false;
    }

    environment = fnv1a64(options.assertions_enabled() ? std::string("debug") : std::string("release"), environment);
    environment = fnv1a64(optimize ? std::string("O") : std::string("noO"), environment);

    // **and whether the per-unit pipeline ran**, which is a different question from the one above: `-O`
    // decides what is compiled *together*, `--no-optimize` decides whether the object this key names went
    // through the baseline pipeline at all. Two builds differing only in that flag produce different
    // objects, so without this one of them would be served the other's
    environment = fnv1a64(
        options.no_optimize() ? std::string("noopt") : std::string("opt"),
        environment
    );
    environment = fnv1a64(
        options.tracking_allocations() ? std::string("track") : std::string("notrack"),
        environment
    );

    // **and whether release thunks poison instead of free.** `--check-refcounts` changes every
    // class's teardown, so without this a flagged build is served the object that did not check
    environment = fnv1a64(
        options.checking_refcounts() ? std::string("rc") : std::string("norc"),
        environment
    );

    // **and whether the object carries DWARF**, which none of the three above covers. Every module that
    // declares a function emits different bytes with `-g`, so without this entry a debug session is
    // served a stripped artifact for every cached module and its breakpoints simply never resolve -
    // with nothing anywhere saying why, since a stripped object is a perfectly valid one
    environment = fnv1a64(
        options.emitting_debug_info() ? std::string("g") : std::string("nog"),
        environment
    );

    // **only when the flag is on**, so an unprofiled build's keys stay byte for byte
    if (options.profiling()) {
        environment = fnv1a64(std::string("profile"), environment);
        environment = fnv1a64(
            options.profiling_calls() ? std::string("calls") : std::string("nocalls"),
            environment
        );
        environment = fnv1a64(
            options.profiling_stdlib() ? std::string("pstdlib") : std::string("nopstdlib"),
            environment
        );
    }

    // **and whether a typed access carries its `!tbaa` tag.** `--no-tbaa` strips every tag codegen would
    // have planted, which is a different object for every module that loads or stores - and the one
    // that could be served from the other's store is exactly the differential `--no-tbaa` exists to run
    environment = fnv1a64(options.no_tbaa ? std::string("notbaa") : std::string("tbaa"), environment);

    // and whether `hash::of` folds in a per-process seed: the stdlib's object holds a load of it or a 0
    environment = fnv1a64(options.fixed_hash_seed ? std::string("fixedseed") : std::string("seeded"), environment);

    // **only when the flag is on**, so a default build's keys stay byte for byte
    if (options.using_alloc_cache()) {
        environment = fnv1a64(std::string("alloccache"), environment);
    }

    // **and what kind of program this is.** no two kinds share an object
    environment = fnv1a64(
        std::string(Compiler::exec_model_environment(options)),
        environment
    );

    // **and which modules a linked framework image provides**: a call into one is declared preemptible,
    // so every module reaching it is a different object. empty when the program links no image
    for (const Compiler::LinkedImage &image : options.codegen.linked_images()) {
        for (const std::string &member : image.members) {
            environment = fnv1a64("image:" + member, environment);
        }
    }

    // **every `extension` in the program.** an instance over a type sees what an extension gave that
    // type wherever the extension was written (AST::Reach), and an instance is emitted into whichever
    // module references it - so a module's object can call into an extension its module does not
    // reach. compiler-supplied objects stay out: an extension cannot give a standard library type an
    // operation, and folding the program in would make the stdlib's cache a per-project store
    uint64_t extension_set = k_fnv_offset_basis;
    std::vector<std::pair<std::string, uint64_t>> extension_files;

    // each user source is read once, here, and its digest reused by the module's own fold below
    std::map<std::filesystem::path, uint64_t> source_digests;

    for (const Parser::ModuleManifest *entry : manifests) {
        if (is_compiler_supplied_module(*entry)) {
            continue;
        }

        const Parser::ModuleContribution contribution =
            Parser::module_contribution_for(*entry, active_targets);

        for (const std::filesystem::path &source : contribution.sources) {
            const std::optional<std::string> bytes = read_whole_file(source);

            if (!bytes.has_value()) {
                out_error = fmt::format("{}: cannot be read to compute a cache key.", source.string());
                return false;
            }

            const uint64_t digest = fnv1a64(bytes.value(), k_fnv_offset_basis);
            source_digests.emplace(source, digest);

            if (!source_declares_an_extension(bytes.value())) {
                continue;
            }

            extension_set = fnv1a64(source.filename().string(), extension_set);
            extension_set = fnv1a64(&digest, sizeof(digest), extension_set);
            extension_files.emplace_back(source.filename().string(), digest);
        }
    }

    // name and outward digest by canonical manifest path, because that is what `depends` holds
    std::map<std::filesystem::path, std::pair<std::string, uint64_t>> keyed_by_path;

    // the outward digest of every standard library module already keyed - see the fold below
    uint64_t implicit = k_fnv_offset_basis;
    std::vector<std::pair<std::string, std::string>> implicit_modules;

    for (const Parser::ModuleManifest *entry : manifests) {
        const Parser::ModuleManifest &manifest = *entry;

        ModuleCacheKey key;
        key.environment = environment;
        uint64_t hash = environment;

        hash = fnv1a64(manifest.name, hash);
        hash = fnv1a64(manifest.version, hash);

        // **what the conditional filter saw for this module**, which decides which declarations it even has.
        // The triple above is not enough on its own: `--target-os` and `--define` change the answer without
        // changing the host, so two builds differing only in a define would otherwise share one object. The
        // signature is TargetFacts' own, so a fact added there reaches this key without an edit here.
        //
        // per module rather than folded into the environment above, because one of those facts is: an
        // invocation compiles the `test` blocks of the modules it pointed at and of nothing below them, so
        // `echoc test` and `echoc build` differ in the application's object and in no library's
        // composed by TargetFacts::for_module, which is what the parser asks for the same module - the two
        // answers being the same one is what makes this key describe the tokens that were actually parsed
        key.configuration = TargetFacts::for_module(facts, manifest.name, modules_with_tests).cache_entries();
        hash = fnv1a64(ModuleCacheKey::configuration_record(key.configuration), hash);

        if (options.coverage_instruments_module(is_compiler_supplied_module(manifest))) {
            hash = fnv1a64(std::string("coverage"), hash);
            hash = fnv1a64(
                options.coverage_stdlib() ? std::string("cstdlib") : std::string("nocstdlib"),
                hash
            );
            key.configuration.push_back(options.coverage_stdlib() ? "coverage=stdlib" : "coverage=1");
        }

        // the manifest's own bytes: its source list, its dependencies and its comments are all part of what
        // the module is. Hashing the expanded file list instead would miss a pattern that stopped matching
        const std::optional<std::string> manifest_bytes = read_whole_file(manifest.path);
        if (!manifest_bytes.has_value()) {
            out_error = fmt::format("{}: cannot be read to compute a cache key.", manifest.path.string());
            return false;
        }

        const uint64_t manifest_digest = fnv1a64(manifest_bytes.value(), k_fnv_offset_basis);
        key.inputs.emplace_back(manifest.path, manifest_digest);
        hash = fnv1a64(&manifest_digest, sizeof(manifest_digest), hash);

        // **through the one owner of what this module compiles**, which is also what handed the parser its
        // file list. Two merges of "the manifest's sources plus whichever scopes apply" would be a cache
        // that serves one program the object built for another - the failure a second answer always is
        // here, and the one that links silently
        const Parser::ModuleContribution contribution =
            Parser::module_contribution_for(manifest, active_targets);

        // **stated only when a scope actually answered**, which is what an empty `active_targets` already
        // says: a module whose targets carry none, or none this program opened, folds nothing here and so
        // keys byte for byte what it always did - which is what keeps the standard library's object, and
        // every existing project's, shared across every target of a build
        for (const std::string &target : contribution.active_targets) {
            hash = fnv1a64(target, hash);
            key.configuration.push_back("target=" + target);
        }

        // **what a later module folds of this one**: everything `hash` holds so far, then everything
        // below with the interface digest standing in for the sources' bytes - see the declaration
        uint64_t outward = fnv1a64(&hash, sizeof(hash), environment);
        uint64_t sources = k_fnv_offset_basis;

        // `sources` is already sorted by the manifest reader, and a scope's files follow the module's own
        // in written order - so the order here is stable either way
        for (const std::filesystem::path &source : contribution.sources) {
            uint64_t digest = 0;

            if (const auto read = source_digests.find(source); read != source_digests.end()) {
                digest = read->second;
            } else {
                const std::optional<std::string> bytes = read_whole_file(source);
                if (!bytes.has_value()) {
                    out_error = fmt::format("{}: cannot be read to compute a cache key.", source.string());
                    return false;
                }

                digest = fnv1a64(bytes.value(), k_fnv_offset_basis);
            }

            key.inputs.emplace_back(source, digest);

            // the path as well as the content: renaming a file changes the module even when no byte of it did
            sources = fnv1a64(source.filename().string(), sources);
            sources = fnv1a64(&digest, sizeof(digest), sources);
        }

        hash = fnv1a64(&sources, sizeof(sources), hash);

        const uint64_t *interface = nullptr;
        if (interface_digests != nullptr) {
            const auto found = interface_digests->find(manifest.name);
            interface = found != interface_digests->end() ? &found->second : nullptr;
        }
        outward = fnv1a64(interface != nullptr ? interface : &sources, sizeof(sources), outward);

        // identity of this module's source and configuration, before embed file *contents*.
        // the sidecar is named with this so two facts keep separate lists: a shared
        // `{name}.embed-inputs` is the unsound case (a later compile that embedded nothing
        // truncated the list, and the next compile of the first configuration hit a
        // sources-only object with stale bytes)
        key.embed_identity = to_hex(hash);

        const std::filesystem::path sidecar = module_embed_inputs_path(
            layout.module_dir(manifest),
            manifest.name,
            key.embed_identity
        );
        std::ifstream embed_in(sidecar, std::ios::binary);

        if (embed_in) {
            std::string line;

            while (std::getline(embed_in, line)) {
                if (line.empty()) {
                    continue;
                }

                const std::filesystem::path embedded(line);
                const std::optional<std::string> bytes = read_whole_file(embedded);
                const uint64_t digest = bytes.has_value()
                    ? fnv1a64(bytes.value(), k_fnv_offset_basis)
                    : 0;

                key.inputs.emplace_back(embedded, digest);
                hash = fnv1a64(embedded.filename().string(), hash);
                hash = fnv1a64(&digest, sizeof(digest), hash);

                // an embedded file a template reads is in every copy of it, so the outward digest keeps
                // them all
                outward = fnv1a64(embedded.filename().string(), outward);
                outward = fnv1a64(&digest, sizeof(digest), outward);
            }
        }

        // and every dependency's outward digest. The topological order guarantees they are already computed -
        // if one is missing the graph was not ordered, which is a resolver bug rather than a user error
        for (const std::filesystem::path &dependency : contribution.depends) {
            auto found = keyed_by_path.find(dependency);
            if (found == keyed_by_path.end()) {
                out_error = fmt::format(
                    "internal: the manifest '{}' was keyed before its dependency '{}'.",
                    manifest.path.string(), dependency.string()
                );
                return false;
            }

            // into the outward digest too: a module reaches its dependencies' whole reach, so a dependent
            // two steps away is keyed on this one's dependencies through it
            const auto &[name, digest] = found->second;
            hash = fnv1a64(&digest, sizeof(digest), hash);
            outward = fnv1a64(&digest, sizeof(digest), outward);
            key.depends.emplace_back(name, to_hex(digest));
        }

        // **and the standard library**, which every module reaches without declaring it. nothing else
        // parsed before this module can reach into its object: a declaration of a module outside its
        // reach is no candidate for any lookup it makes (AST::Reach), and an extension is folded below
        hash = fnv1a64(&implicit, sizeof(implicit), hash);
        key.implicit = implicit_modules;

        if (!is_compiler_supplied_module(manifest)) {
            hash = fnv1a64(&extension_set, sizeof(extension_set), hash);
            key.extensions = extension_files;
        }

        key.hex = to_hex(hash);

        keyed_by_path.emplace(manifest.path, std::make_pair(manifest.name, outward));

        if (is_compiler_supplied_module(manifest)) {
            implicit = fnv1a64(&outward, sizeof(outward), implicit);
            implicit_modules.emplace_back(manifest.name, to_hex(outward));
        }
        out_keys.emplace(manifest.name, std::move(key));
    }

    return true;
}

std::filesystem::path Compiler::module_object_path(
    const Parser::ModuleManifest &manifest,
    const ModuleCacheKey &key,
    const BuildLayout &layout
)
{
    return layout.module_dir(manifest) / fmt::format("{}-{}.o", manifest.name, key.hex);
}

bool Compiler::cached_object_is_hit(const std::filesystem::path &object)
{
    std::error_code ec;

    if (!std::filesystem::is_regular_file(object, ec) || std::filesystem::file_size(object, ec) == 0 || ec) {
        return false;
    }

    // **there and non-empty is not enough**: the name is predictable from the sources, so a shipped
    // build directory could hold an object under it. only one this user's echoc sealed is reused
    return artifact_is_sealed(object);
}

std::optional<std::string> Compiler::link_inputs_digest(
    const std::vector<std::string> &command,
    const std::vector<std::filesystem::path> &objects
)
{
    uint64_t digest = k_fnv_offset_basis;

    for (const std::string &word : command) {
        digest = fnv1a64(word, digest);
        digest = fnv1a64("\0", 1, digest);
    }

    for (const std::filesystem::path &object : objects) {
        // the name says which sources and not which entry: two targets of one module share it
        const std::optional<std::string> contents = cached_object_is_hit(object) ? artifact_seal(object) : std::nullopt;

        if (!contents.has_value()) {
            return std::nullopt;
        }

        digest = fnv1a64(object.string(), digest);
        digest = fnv1a64("\0", 1, digest);
        digest = fnv1a64(contents.value(), digest);
    }

    return to_hex(digest);
}

std::filesystem::path Compiler::module_inputs_path(
    const Parser::ModuleManifest &manifest,
    const BuildLayout &layout
)
{
    return layout.module_dir(manifest) / fmt::format("{}.inputs", manifest.name);
}

std::filesystem::path Compiler::module_embed_inputs_path(
    const std::filesystem::path &module_dir,
    const std::string &module_name,
    const std::string &embed_identity
)
{
    return module_dir / fmt::format("{}-{}.embed-inputs", module_name, embed_identity);
}

bool Compiler::write_embed_inputs_record(
    const std::filesystem::path &path,
    const std::vector<std::filesystem::path> &files
)
{
    std::string record;

    for (const std::filesystem::path &file : files) {
        record += file.generic_string() + "\n";
    }

    return write_artifact_file(path, record);
}
