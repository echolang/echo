#ifndef MODULEWARNINGS_H
#define MODULEWARNINGS_H

#pragma once

#include "AST/ASTDiagnostic.h"
#include "Compiler/BuildLayout.h"
#include "Compiler/ModuleCache.h"
#include "Parser/ManifestParser.h"

#include <filesystem>
#include <string>
#include <vector>

namespace AST
{
    class Bundle;
    class Module;
    class ObjectPrivacy;
};

namespace Compiler
{
    // **the warnings a reused module would not raise again.** a hit leaves the module's object-private
    // bodies dormant (AST::mark_dormant_bodies), so whatever they warned about when the object was
    // written is stored beside it, under the same key, and replayed - a build reports the same lines
    // whether it hit or not. only those bodies' warnings: a declaration is still checked live, and a
    // template's are raised by whichever instance a consumer asks for
    std::filesystem::path module_warnings_path(
        const Parser::ModuleManifest &manifest, const ModuleCacheKey &key, const BuildLayout &layout);

    // there and sealed. an object without its record is a miss, so a store written before records
    // existed rebuilds once rather than losing its warnings
    bool module_warnings_are_stored(const std::filesystem::path &path);

    // the record `module` owes, flattened while its files are alive: every warning whose primary token
    // lies inside one of its object-private functions, from the first parameter to the closing brace.
    // whichever pass raised it: one still raised live on a hit is AST::Collector's to drop
    std::string module_warnings_record(
        const AST::Bundle &bundle, const AST::Module &module, const AST::ObjectPrivacy &privacy);

    // written then sealed. best effort, like every record beside an object
    bool write_module_warnings(const std::filesystem::path &path, const std::string &record);

    // the record read back against the bundle's in-memory files, so a replayed warning draws its source
    // frame like a live one. a span whose file is gone keeps its message and loses its frame
    bool read_module_warnings(
        const std::filesystem::path &path, AST::Bundle &bundle, std::vector<AST::Diagnostic> &out);
};

#endif
