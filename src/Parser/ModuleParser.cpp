#include "Parser/ModuleParser.h"

#include "Compiler/JobCount.h"
#include "Compiler/PhaseTimings.h"
#include "Compiler/ProgressReporter.h"

#include "eco.h"
#include "Parser/ConditionalFilter.h"
#include "Parser/DroppedDeclaration.h"
#include "Parser/EnumMapParser.h"
#include "Parser/ScopeParser.h"
#include "Parser/TypeAliasParser.h"
#include "Parser/SymbolParser.h"

#include "AST/ASTCFunction.h"
#include "AST/ASTConstructor.h"
#include "AST/ASTContext.h"
#include "AST/ASTImport.h"
#include "AST/StaticPropertyExprNode.h"

#include <algorithm>
#include <cassert>
#include <exception>
#include <iostream>
#include <fstream>
#include <sstream>
#include <memory>

Parser::ModuleParser::ModuleParser(Compiler::TargetFacts facts, std::set<std::string> test_modules) :
    target_facts(std::move(facts)), test_modules(std::move(test_modules))
{
    _lexer = std::make_unique<Lexer>();
}

Compiler::TargetFacts Parser::ModuleParser::facts_for(const AST::Module &module) const
{
    return Compiler::TargetFacts::for_module(target_facts, module.name, test_modules);
}

// the root, or the module's private test namespace for a file AST::File::tests_only names
static AST::Namespace &file_namespace_for(
    const AST::TokenizedFile &tfile,
    const AST::Module &module,
    AST::Collector &collector
)
{
    AST::Namespace &root = collector.namespaces.root();

    if (tfile.file == nullptr || !tfile.file->tests_only) {
        return root;
    }

    // a leading digit is what no identifier has, so no `namespace` a user writes mangles to this
    return collector.namespaces.retrieve_hidden(root, "0tests_" + AST::sanitize_symbol_fragment(module.name));
}

Parser::Payload Parser::ModuleParser::make_parser_payload(
    const AST::TokenizedFile &tfile,
    AST::Module &module,
    AST::Collector &collector,
    Parser::Pass pass
) const
{
    auto cursor = Cursor(module.tokens, tfile.token_slice.start_index, tfile.token_slice.end_index);

    AST::Namespace &file_namespace = file_namespace_for(tfile, module, collector);

    if (tfile.file != nullptr && !file_namespace.is_root()) {
        tfile.file->private_namespace = &file_namespace;
    }

    AST::Context context = {
        .module = module,
        .file = tfile,
        .current_namespace = &file_namespace,
    };

    return Payload {
        cursor,
        context,
        collector,
        pass,
        false,
        {},
        false,
        {}
    };
}

namespace
{
    // so many files are worth a thread
    constexpr size_t k_files_a_share = 8;

    // and so many are lexed before their tokens are put away, since what a file's take is held twice until then
    constexpr size_t k_files_at_once = 32;
    constexpr size_t k_lexed_files_a_share = 4;

    // about what a token and the space around it take in a source
    constexpr size_t k_bytes_a_token = 4;
}

void Parser::ModuleParser::read_input_files(const std::vector<InputFile> &inputs, AST::Module &module) const
{
    std::vector<AST::File *> unread;

    for (const InputFile &input : inputs) {
        AST::File &file = module.add_file(input.path);
        file.tests_only = input.tests_only;

        if (input.content.has_value()) {
            file.set_content(input.content.value());
        }
        else {
            unread.push_back(&file);
        }
    }

    Compiler::run_shares(
        unread.size(),
        Compiler::share_count(unread.size(), k_files_a_share),
        [&](size_t, size_t first, size_t last) {
            for (size_t i = first; i < last; i++) {
                unread[i]->read_from_disk();
                assert(unread[i]->content.has_value());
            }
        }
    );
}

AST::Module::TokenFilter Parser::ModuleParser::filter_for(const AST::Module &module) const
{
    return [facts = facts_for(module)](TokenCollection &tokens, size_t from, AST::TokenFilterRefusal &out) {
        return Parser::filter_conditional_tokens(tokens, from, facts, out);
    };
}

AST::TokenizedFile Parser::ModuleParser::make_tokenized_file(AST::Module &module, AST::File &file) const
{
    return module.tokenize(*_lexer, file, filter_for(module));
}

void Parser::ModuleParser::parse_module(AST::Module &module, AST::Collector &collector) const
{
    // build all parser payloads
    std::vector<std::tuple<AST::File *, AST::TokenizedFile>> file_payloads;
    {
    Compiler::ScopedPhase phase("lex");

    struct LexedFile
    {
        AST::File *file = nullptr;

        // into the tokens of its share
        size_t start = 0;
        size_t end = 0;
        std::exception_ptr refused;
    };

    std::vector<LexedFile> lexed_files;
    size_t source_bytes = 0;

    for (AST::File &file : module.files()) {
        lexed_files.push_back({ .file = &file });
        source_bytes += file.content.has_value() ? file.content->size() : 0;
    }

    module.tokens.reserve(module.tokens.size() + source_bytes / k_bytes_a_token);

    struct Share
    {
        TokenCollection tokens;
        size_t first = 0;
        size_t last = 0;
    };

    // used again by every round
    std::vector<Share> shares;
    const AST::Module::TokenFilter filter = filter_for(module);

    for (size_t begin = 0; begin < lexed_files.size(); begin += k_files_at_once) {
        const size_t count = std::min(k_files_at_once, lexed_files.size() - begin);
        shares.resize(Compiler::share_count(count, k_lexed_files_a_share));

        // a share's tokens are its own until they are put behind the others', so the shares are lexed side by side
        Compiler::run_shares(count, shares.size(), [&](size_t at, size_t first, size_t last) {
            Share &share = shares[at];
            share.tokens.clear();
            share.first = begin + first;
            share.last = begin + last;

            for (size_t i = share.first; i < share.last; i++) {
                LexedFile &lexed = lexed_files[i];
                lexed.start = share.tokens.size();

                // **caught whatever ECO_DONT_CATCH_EXCEPTIONS says**, matching TokenFilterException in
                // ParsePipeline. that macro exists to let a *compiler bug* crash with a stack trace, and a
                // character the lexer has no rule for is a mistake in the source being compiled
                try {
                    AST::Module::lex(*_lexer, *lexed.file, share.tokens, filter);
                }
                catch (const Lexer::TokenException &e) {
                    lexed.refused = std::make_exception_ptr(TokenizationException(e, lexed.file));
                }
                catch (const AST::Module::TokenFilterException &) {
                    lexed.refused = std::current_exception();
                }

                lexed.end = share.tokens.size();
            }
        });

        for (Share &share : shares) {
            const size_t offset = module.tokens.size();
            module.tokens.append(share.tokens);

            for (size_t i = share.first; i < share.last; i++) {
                const LexedFile &lexed = lexed_files[i];

                // **the one loop that visits each file exactly once and in order**, which is why "which file are
                // we on" is answerable here and nowhere else in this function: the three passes below each walk
                // the whole list again, so a tick in one of them would describe a file already read. It reaches a
                // process-wide reporter from the parser exactly as the ScopedPhase above it does
                Compiler::ProgressReporter::instance().tick(lexed.file->get_path().filename().string());

                // the first file refused is the one reported, by its lexing or by its conditions
                if (lexed.refused != nullptr) {
                    std::rethrow_exception(lexed.refused);
                }

                file_payloads.push_back(std::make_tuple(
                    lexed.file,
                    module.add_tokenized(*lexed.file, offset + lexed.start, offset + lexed.end)
                ));
            }
        }
    }
    }

    // three passes over the same tokens, each one only naming what the next one needs
    //
    // the split exists because a declaration can name anything the module declares, in any file and
    // on any line: a type name has to be known before a signature that mentions it is read, and a
    // signature has to be registered before a body that calls it is read. one pass per level of that
    // dependency, applied to *every* file before the next level starts, is what makes the whole
    // thing independent of the order the files were given on the command line

    // types first: just the names, so that a property or a parameter can be typed by a struct
    // declared further down or in another file
    {
    Compiler::ScopedPhase phase("pass 1: type names");
    for (auto &[file, tfile] : file_payloads) {
        auto parser_payload = make_parser_payload(tfile, module, collector, Pass::t_type_names);
        parse_type_names(parser_payload);
    }
    }

    {
    Compiler::ScopedPhase phase("type aliases");
    bool progressed = true;
    while (progressed) {
        progressed = false;
        for (auto &[file, tfile] : file_payloads) {
            auto parser_payload = make_parser_payload(tfile, module, collector, Pass::t_declarations);
            progressed = Parser::resolve_file_type_aliases(parser_payload) || progressed;
        }
    }

    for (auto &[file, tfile] : file_payloads) {
        Parser::mark_cyclic_type_aliases(*file);
    }
    }

    // then the declaration surface - function, method and constructor signatures, and struct
    // properties - so that a call can resolve against a declaration written anywhere
    {
    Compiler::ScopedPhase phase("pass 2: declarations");
    for (auto &[file, tfile] : file_payloads) {
        auto parser_payload = make_parser_payload(tfile, module, collector, Pass::t_declarations);
        parse_symbols(parser_payload);
    }
    }

    // an alias interned `Records<int64>` before this file's `: Store<K>` was parsed.
    // look() holds that pointer; refresh fills the conformance the default lives on
    collector.type_registry.refresh_stale_instantiations();

    // a property's default and a static's initializer keep the tree this pass read
    for (AST::StaticPropertyExprNode *access : module.nodes.of_type<AST::StaticPropertyExprNode>()) {
        AST::bind_early_static_property(*access, collector.type_registry);
    }

    for (AST::FunctionRefExprNode *ref : module.nodes.of_type<AST::FunctionRefExprNode>()) {
        AST::settle_function_ref(*ref, collector, AST::Reach::of(&module));
    }

    // lookups classify a `use` on demand. this sweep is only the refuse: after pass 2 every
    // function and constant of this module exists, so a path that is still unknown is an error
    // at the `use`, not at every call
    for (auto &[file, tfile] : file_payloads) {
        AST::finalize_file_imports(*file, collector);
    }

    // named maps mint here, after every file's cases and every file's maps exist, so a call in
    // an earlier file can resolve against a map written in a later one. planting the bodies into
    // the origin file's root waits for pass 3, which is when that root is built
    {
    Compiler::ScopedPhase phase("enum maps");
    for (auto &[file, tfile] : file_payloads) {
        auto parser_payload = make_parser_payload(tfile, module, collector, Pass::t_declarations);
        Parser::mint_file_enum_maps(parser_payload);
    }
    }

    // dump symbols
    if (dump_symbols) {
        std::cout << collector.namespaces.root().debug_dump_symbols() << std::endl;
    }

    // and finally the bodies
    {
    Compiler::ScopedPhase phase("pass 3: bodies");
    for (auto &[file, tfile] : file_payloads) {
        auto parser_payload = make_parser_payload(tfile, module, collector, Pass::t_bodies);
        file->root = &parse_scope(parser_payload);
    }
    }

    // what this run kept and another build drops has to end at one place for both
    if (!file_payloads.empty() && !collector.has_critical_issues()) {
        const Compiler::TargetFacts facts = facts_for(module);
        const size_t until = std::get<1>(file_payloads.back()).token_slice.end_index;

        for (const size_t at : facts.tests || facts.laws
                ? Parser::misread_declarations(module.tokens, until, module.droppable_read)
                : std::vector<size_t>{}) {
            collector.collect_issue<AST::Issue::GenericError>(
                AST::CodeRef { &module, module.tokens[at].make_slice() },
                "A build that drops this declaration would drop other tokens than were read here, and be another "
                "program. Put a law's claim in parentheses."
            );
        }
    }

    // derived fields are known now, so memberwise arity is stable. construction calls were left
    // unresolved in pass 3 so they cannot settle against a list this sweep still rewrites
    AST::finalize_module_construction(module, collector);
}

void Parser::ModuleParser::parse_input(const InputPayload &payload) const
{
    {
        Compiler::ScopedPhase read_phase("read sources");

        read_input_files(payload.files, payload.module);
    }


    parse_module(payload.module, payload.collector);
}
