#ifndef ASTCOLLECTOR_H
#define ASTCOLLECTOR_H

#pragma once

#include "AST/ASTValueTypeCollection.h"
#include "AST/ASTIssue.h"
#include "AST/ASTContext.h"
#include "AST/ASTFunctionRegistry.h"
#include "AST/ASTOps.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTValueType.h"
#include "AST/ASTTypeParam.h"
#include "AST/ASTCoreTypes.h"
#include "AST/ASTNode.h"
#include "AST/ASTAttrCollect.h"
#include "AST/ASTDiagnostic.h"
#include "AST/ASTStorageAudit.h"

#include "Token.h"

#include <cstdint>
#include <set>
#include <tuple>
#include <typeindex>
#include <unordered_map>

namespace AST
{
    class DiagnosticRenderer;
    class FunctionDeclNode;

    class Collector
    {
    public:
        std::vector<std::unique_ptr<AST::IssueRecord>> issues;

        // warnings a reused module's dormant bodies raised when its object was written, read back from
        // the record beside it - Compiler::read_module_warnings. already flattened, since nothing
        // raised them this build. printed ahead of `issues` and counted with them, except one a pass
        // that still walks a dormant body (the parse, ConstantExpander) raised again - see replayed_only
        std::vector<Diagnostic> replayed;
        ValueTypeCollection value_types = ValueTypeCollection();
        OperatorRegistry operators = OperatorRegistry();
        NamespaceManager namespaces = NamespaceManager();
        TypeRegistry type_registry = TypeRegistry();
        TypeParamRegistry type_params = TypeParamRegistry();

        // every function declaration in the bundle, as overload sets. `namespaces` holds the
        // types; this holds the functions, which is what lets a struct `Foo` and its constructor
        // `Foo` coexist under one name
        FunctionRegistry functions = FunctionRegistry();

        // the handful of stdlib types the compiler itself names - `string` and `string::view` - bound by
        // `#[echoc::core: ...]`. bundle-wide and here beside `namespaces` and `type_registry` because that is
        // what every parser already has at hand through Payload::collector, and because the binding must
        // outlive the module that declared it: a literal in *any* file resolves against it
        CoreTypes core_types = CoreTypes();

        // interned by AST::attr_plan_for, keyed on attribute name plus the schema type
        AttrPlanTable attr_plans;

        // where the storage audit could not say what an address still names. written by a checked run alone
        StorageDoubts storage_doubts;

        // create a registry for the native scalar cast types

        Collector();
        ~Collector();

        // a module is parsed more than once - a declaration pass for the signatures, then a full
        // pass for the bodies - and the passes are deliberately the same code, so a malformed
        // declaration is reported once per pass. de-duplicated here, at the one place every issue
        // travels through, rather than by teaching each reporting site which pass it is in
        template <typename T, typename... Args>
        void collect_issue(const CodeRef &code_ref, Args... args) {
            auto issue = std::make_unique<T>(code_ref, args...);

            // two issues are the same issue when they are the same kind, about the same tokens, and
            // say the same thing. the token collection belongs in the key because indices are per
            // module - the same shape AST::DeclarationSite keys a declaration on
            const bool is_first = _reported.emplace(
                std::type_index(typeid(T)),
                &code_ref.token_slice.tokens,
                code_ref.token_slice.start_index,
                code_ref.token_slice.end_index,
                issue->message()
            ).second;

            if (!is_first) {
                return;
            }

            issues.push_back(std::move(issue));
        }

        // **takes the renderer rather than reaching for a global one.** Which format a diagnostic is
        // written in is a command-line answer, and this class is constructed long before one is parsed -
        // so the renderer arrives here, and the same object serves the exception path and the banner
        // errors. That is what makes drift between them impossible rather than merely discouraged
        void print_issues(const DiagnosticRenderer &renderer) const;

        bool has_critical_issues() const;

        // how many of the collected issues carry this severity. one counter rather than one per severity:
        // the three loops it replaced were the same loop, and the summary line needs two of them
        size_t count_of(IssueSeverity severity) const;

        size_t error_count() const {
            return count_of(IssueSeverity::Error);
        }

        size_t warning_count() const {
            return count_of(IssueSeverity::Warning);
        }

        friend FunctionDeclNode *integer_bound_decl(
            Collector &collector,
            const ValueType &type,
            const std::string &name,
            const TokenReference &at
        );

    private:
        // `replayed` less every warning a live issue says again: same severity, code, message and span
        std::vector<const Diagnostic *> replayed_only() const;

        // compiler-minted declarations that are not a module's source: `usize::max()` and
        // `int32::min()`. interned so two use sites share one FunctionDeclNode. AST::integer_bound_decl
        // is the only reader
        NodeCollection _compiler_nodes;
        std::unordered_map<uint32_t, FunctionDeclNode *> _integer_bound_decls;

        std::set<std::tuple<std::type_index, const TokenCollection *, size_t, size_t, std::string>> _reported;
    };
};

#endif
