#ifndef MODULEPARSER_H
#define MODULEPARSER_H

#pragma once

#include "Parser/ParserCursor.h"
#include "Parser/ParserPayload.h"
#include "Token.h"
#include "Lexer.h"
#include "AST/ASTModule.h"
#include "AST/ASTCollector.h"
#include "Compiler/TargetFacts.h"

#include <memory>
#include <exception>
#include <set>
#include <string>

namespace Parser
{
    class ModuleParser
    {
    public:
        struct InputFile
        {
            std::filesystem::path path;
            std::optional<std::string> content;
            bool tests_only = false;

            InputFile(std::filesystem::path path) :
                path(path), content(std::nullopt)
            {};

            InputFile(std::filesystem::path path, const std::string &content) :
                path(path), content(content)
            {};
        };

        struct InputPayload
        {
            std::vector<InputFile> files;
            AST::Module &module;
            AST::Collector &collector;
        };

        struct TokenizationException : public std::exception
        {
            Lexer::TokenException exception;
            AST::File *file;
            std::string message;

            TokenizationException(Lexer::TokenException exception, AST::File *file) :
                exception(exception), file(file)
            {
                // basename only: the e2e corpus byte-compares this banner, and an absolute path
                // would make every golden machine-dependent. FrontEndFailure still carries the
                // full path for anything that wants it
                message = std::string(exception.what());
            };

            const char *what() const noexcept override {
                return message.c_str();
            }
        };

        // when enabled, the parser will dump all symbols to stdout
        // after parsing all files in the module
        bool dump_symbols = false;

        // what `#[if: ...]` regions are evaluated against, for every file this parser lexes.
        //
        // a member rather than a parameter on parse_module, because it is the same for the whole
        // invocation and threading it through four call sites would invite one of them defaulting - and
        // **const, set at construction**, because a mutable one with a host default is exactly how the
        // manifest reader came to evaluate conditions against the wrong platform: it built a second parser
        // of its own, the facts were already populated, and nothing was unset enough to be noticed.
        // Compiler::TargetFacts::host() is what a caller with no command line to read asks for, and it says
        // so at the call site
        const Compiler::TargetFacts target_facts;

        // the modules whose `test` blocks are compiled, by name. **empty is the meaningful default**: a
        // parser nobody told otherwise drops every test block, which is what the manifest reader, the unit
        // tests and every non-test invocation want.
        //
        // a set of names rather than a bool on `target_facts`, because the answer is per module - an
        // invocation compiles the tests of what it pointed at and not of the libraries below it - and
        // make_tokenized_file is the one place that knows which module a file belongs to
        const std::set<std::string> test_modules;

        explicit ModuleParser(Compiler::TargetFacts facts, std::set<std::string> test_modules = {});
        ~ModuleParser() {};

        // the facts `module`'s files are filtered against: the invocation's, with `tests` answered for this
        // module. Composed by Compiler::TargetFacts::for_module, which is what Compiler::compute_module_keys
        // asks too - the two have to agree or the cache is unsound
        Compiler::TargetFacts facts_for(const AST::Module &module) const;

        AST::TokenizedFile make_tokenized_file(AST::Module &module, AST::File &file) const;

        // the payload one pass walks one file with. `pass` is on the payload rather than an argument
        // to each parser, so the entry point below is the only place that has to name it
        Parser::Payload make_parser_payload(
            const AST::TokenizedFile &file,
            AST::Module &module,
            AST::Collector &collector,
            Parser::Pass pass = Parser::Pass::t_bodies
        ) const;

        void parse_input(const InputPayload &payload) const;
        void parse_module(AST::Module &module, AST::Collector &collector) const;

    private:
        std::unique_ptr<Lexer> _lexer;

        // seats the files onto the module: path, content, and the flags InputFile carries
        void read_input_files(const std::vector<InputFile> &inputs, AST::Module &module) const;

        // what a file of `module` leaves out, handed *in* rather than called by AST::Module::lex, so that AST
        // knows only that something may shorten the range before the slice is taken
        AST::Module::TokenFilter filter_for(const AST::Module &module) const;
    };
};

#endif
