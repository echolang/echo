#ifndef ASTMODULE_H
#define ASTMODULE_H

#pragma once

#include "Token.h"
#include "AST/ASTFrameworkVersion.h"
#include "AST/ASTNode.h"
#include "AST/ASTFile.h"
#include "AST/ASTNodeReference.h"
#include "AST/ASTTest.h"
#include "AST/ScopeNode.h"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class Lexer;

namespace AST
{
    typedef size_t module_handle_t;

    class FunctionDeclNode;

    // a `#[if:]` / malformed `test` header refusal. one result, so the filter callback does not
    // grow a fourth out-param. the File is known at the throw; Diagnostic is minted there
    struct TokenFilterRefusal
    {
        std::string message;
        uint32_t line = 0;
        uint32_t column = 1;
        uint32_t width = 1;
    };

    // interned bytes for one `std::embed` path. lives on the module that wrote the path, so
    // TypeChecker and codegen share one copy and the cache sidecar has one list
    struct EmbeddedResource
    {
        std::filesystem::path resolved;
        std::string bytes;
    };

    class Module
    {
    public:
        TokenCollection tokens = TokenCollection();
        NodeCollection nodes = NodeCollection();

        const std::string name;
        const module_handle_t handle;

        // the `test` blocks this module declared, in the order they were parsed. **empty unless the token
        // filter kept them**, which is every invocation but `echoc test`.
        //
        // a plain vector on the module rather than anything in AST::Collector, because a test is not a
        // symbol: nothing resolves to one, so there is no set to join and no lookup to serve - only a list
        // to walk. The driver is the only reader
        std::vector<TestDeclaration> tests;

        // each test and law the body pass read, from its first token to one past its last: what
        // Parser::misread_declarations holds the token filter's own scan against
        std::map<size_t, size_t> droppable_read;

        // **the modules this module can see**: itself, the standard library and the closure of its
        // dependencies, filled before the parse. AST::Reach is the reader: a declaration of a module
        // outside it is no candidate for any lookup this module makes. **empty means every module**,
        // which is a module no manifest declared (loose sources, a test helper)
        std::unordered_set<const Module *> reach;

        bool reaches(const Module &other) const {
            return reach.empty() || &other == this || reach.count(&other) > 0;
        }

        // the unspellable `unwrap_abort` a `guard` without `else` calls. null until
        // AST::ensure_unwrap_abort first asks, then one decl for the module
        FunctionDeclNode *unwrap_abort = nullptr;

        // false until AST::finalize_module_construction has run. implicit constructor arity may
        // still shrink (`init` derives fields), so CallResolver leaves those calls pending
        bool construction_finalized = false;

        // may this module write `#[echoc::core:]` / `#[echoc::builtin:]` / `#[echoc::intrinsic:]`.
        // **defaults to false**, so a construction site that forgets it fails closed: it refuses
        // loudly rather than admitting silently. set true for a compiler-supplied module, or for
        // any module of a `--no-stdlib` build
        bool writes_compiler_attributes = false;

        // is this module the compiler's own (the standard library). **not**
        // writes_compiler_attributes, which is true for every `--no-stdlib` module
        bool compiler_supplied = false;

        // the framework image this module is compiled into, named by the module that declared it, or empty
        // (Parser::ModuleManifest::framework). same in the framework's own build and in every program
        // linking its image: surface rules, what a program may bake in, and `internal` across members
        std::string framework;

        bool in_framework() const {
            return !framework.empty();
        }

        // are both compiled into one framework image. false for two modules outside any
        bool shares_framework_with(const Module &other) const {
            return in_framework() && framework == other.framework;
        }

        // `#[interface:]`: declarations, and bodies only where a program compiles one in. a function
        // without a body here is the image's, and owes nothing
        bool is_interface = false;

        // listed in `#[target: framework { private: [...] }]`. only the framework's own modules name it
        bool framework_private = false;

        // this program's `sdk` requirement said `spi: true`: it may call the system interface from the
        // interface. one answer per framework, like framework_minimum
        bool spi_allowed = false;

        // oldest version of this framework the program still runs on (`#[requires: { source: sdk }]`).
        // empty is this version, and then nothing is newer
        FrameworkVersion framework_minimum;

        // does this run check this module's laws, the ones its types inherit from an interface
        // included. written by AST::retire_laws
        bool checks_laws = false;

        // is this framework's code out of sight of the laws being checked. AST::UnseenCode is the one writer
        bool code_unseen = false;

        // the carriers minted for the type parameters declared here, the registry owning each.
        // AST::law_carrier_of is the one writer and the one reader
        std::vector<ComplexType *> law_carriers;

        // does this build link the module's cached object rather than emit one. its object-private
        // bodies are then dormant - AST::body_is_dormant - and no semantic pass walks them. written
        // by the driver, before the semantic passes, from the plan that served the object
        bool object_reused = false;

        // the directory a relative `std::embed` path may not leave. a manifest module's own
        // directory; empty for a loose `main` module, where the jail is the calling file's parent
        std::filesystem::path directory;

        // where certificates offered for this module's laws are read from. empty when it has none
        std::filesystem::path proofs_directory;

        // files this module's object actually embedded, in first-seen order. the cache sidecar
        // is this list. interned bytes live in `embed_bytes`, keyed by the canonical path
        std::vector<std::filesystem::path> embedded_paths;
        std::unordered_map<std::string, std::unique_ptr<EmbeddedResource>> embed_bytes;

        void note_embedded_path(const std::filesystem::path &path) {
            for (const std::filesystem::path &seen : embedded_paths) {
                if (seen == path) {
                    return;
                }
            }

            embedded_paths.push_back(path);
        }

        Module(const std::string &name, module_handle_t handle) :
            name(name), handle(handle)
        {}
        ~Module() {}

        Module(const Module &) = delete;
        Module(Module &&) = default;


        std::string debug_description() const;

        File &add_file(const std::filesystem::path &path);

        // a TokenFilter refused the file. Thrown rather than collected, for the reason a lexer error is:
        // this happens before any AST exists, so there is no node to hang an issue off - and a file whose
        // conditional structure is broken has no meaningful parse to continue into
        struct TokenFilterException : public std::exception
        {
            TokenFilterRefusal refusal;
            File *file = nullptr;

            TokenFilterException(TokenFilterRefusal refusal, File *file = nullptr)
                : refusal(std::move(refusal)), file(file)
            {}

            const char *what() const noexcept override {
                return refusal.message.c_str();
            }
        };

        // applied to the tokens `file` just contributed, `[from, end)`, and to nothing before them: dropping
        // from the tail moves no earlier file's slice.
        //
        // false with a refusal stops the tokenization. See
        // Parser::filter_conditional_tokens, the only implementation
        //
        // a **callback** rather than a call, because *what* may be dropped is a Parser question and this is
        // AST. The one thing owned here is the ordering: the slice is taken after the filter, never before
        typedef std::function<bool(TokenCollection &tokens, size_t from, TokenFilterRefusal &out)> TokenFilter;

        TokenizedFile tokenize(Lexer &lexer, File &file, const TokenFilter &filter = nullptr);

        // the two halves of it: a file's tokens behind those of `into`, which touches nothing of the module,
        // and the slice of the module's own tokens that is the file's
        static void lex(Lexer &lexer, File &file, TokenCollection &into, const TokenFilter &filter = nullptr);
        TokenizedFile add_tokenized(File &file, size_t start, size_t end);

        bool is_owner_of(const TokenReference &tokenref) const {
            return tokenref.belongs_to(tokens);
        }

        // a token no source file spells, appended to this module's collection at the position of an
        // existing one - a decorated operator name, a closure's `closure$N`, a drop's callee
        //
        // the module owns `tokens`, so it owns minting: AST::Context and the passes that rewrite the
        // tree after parsing all reach for the same two steps, and a copy per site is a copy of "push
        // then read back the handle" that has to keep answering the same way.
        //
        // **inherits `at`'s file and is marked minted.** The file is what lets a location name a line
        // after the token was invented; the bit is what keeps `$__it` and `$this` artificial in
        // DWARF. Those are two questions - a token another module owns has a file and is not minted
        TokenReference make_virtual_token(
            const std::string &value,
            Token::Type type,
            const TokenReference &at
        ) {
            return tokens[tokens.push_minted(value, type, at.line(), at.char_offset(), at.file())];
        }

        // file iterator
        FileIterable files() { return FileIterable(_files); }

    private:

        std::vector<std::unique_ptr<File>> _files;
        std::vector<TokenizedFile> _tokenized_files;

    };

    struct ModuleCollection
    {
        ModuleCollection() {}
        ~ModuleCollection() {}

        module_handle_t add_module(const std::string &name);

        Module &get_module(module_handle_t handle) {
            return *_modules[handle].get();
        }

        inline bool is_valid_handle(module_handle_t handle) {
            return handle < _modules.size();
        }

        Module *find_module_ptr(const std::string &name);

        Module &find_module(const std::string &name);

        bool has_module(const std::string &name);

        // every module, handed over for teardown. the collection is empty after
        std::vector<std::unique_ptr<Module>> take_modules() {
            _module_map.clear();
            std::vector<std::unique_ptr<Module>> taken;
            taken.swap(_modules);
            return taken;
        }

        // iterator
        typedef std::vector<std::unique_ptr<Module>>::iterator iterator;
        typedef std::vector<std::unique_ptr<Module>>::const_iterator const_iterator;

        iterator begin() { return _modules.begin(); }
        iterator end() { return _modules.end(); }
        const_iterator begin() const { return _modules.begin(); }
        const_iterator end() const { return _modules.end(); }
        const_iterator cbegin() const { return _modules.cbegin(); }
        const_iterator cend() const { return _modules.cend(); }

        private:
            std::vector<std::unique_ptr<Module>> _modules;
            std::unordered_map<std::string, module_handle_t> _module_map;
    };

};
#endif
