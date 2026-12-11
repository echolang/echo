#ifndef DECLSJSONTYPE_H
#define DECLSJSONTYPE_H

#pragma once

#include <nlohmann/json.hpp>

namespace AST
{
    class CoreTypes;
    class ValueType;
};

namespace Compiler
{
    // **how `-p decls` spells a type**: a `kind` and its parts, the core types by what they are rather
    // than by name. pointee const sits on the level that has it, which is where `const string&` keeps
    // it, and is omitted when unset
    nlohmann::ordered_json decls_type_json(const AST::ValueType &type, const AST::CoreTypes &core);
};

#endif
