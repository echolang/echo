#ifndef ASTLAW_H
#define ASTLAW_H

#pragma once

#include "AST/ASTValueType.h"
#include "Token.h"

#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace AST
{
    class Bundle;
    class ComplexType;
    class ExprNode;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class Module;
    class ScopeNode;
    class TypeDeclNode;

    // `"law$add_comm"`: unspellable, so only a proof's call can reach the overload set it is in
    std::string law_function_name(const std::string &name);

    // `"proof$add_comm"`, in no overload set
    std::string proof_function_name(const std::string &name);

    // the name as its author wrote it, for a diagnostic
    std::string law_display_name(const FunctionDeclNode &decl);

    // **a law's name in its module**, namespace included: what a run reports, its certificate's file,
    // its name in the kernel's statement and its line in the lock
    std::string law_qualified_name(const FunctionDeclNode &law);

    // the written name's first token, which a law is declared at. the node's own name token is minted
    TokenReference law_name_token(const FunctionDeclNode &law);

    // a null claim is a law whose statement did not parse, already reported
    struct LawStatement
    {
        std::vector<ExprNode *> premises;
        ExprNode *claim = nullptr;
    };

    // the one reader of the body the parser planted for a law
    LawStatement law_statement_of(const FunctionDeclNode &law);

    // what the target a law is filed under denotes: free functions, a type's members, or inside an
    // interface one of its requirements. `unknown` is each name that denotes nothing
    struct LawTargets
    {
        std::vector<FunctionDeclNode *> decls;
        std::vector<TokenReference> unknown;
    };

    // **the one reader of `FunctionDeclNode::law_targets`.** `conformer` answers an interface's
    // requirement with its own functions, so an instance verifies the bodies that type wrote
    LawTargets resolve_law_targets(Bundle &bundle, const FunctionDeclNode &law, const ComplexType *conformer);

    // `#[echoc::axiom]`: accepted without proof. a compiler attribute, so only a module the compiler
    // supplies can write one
    bool law_is_axiom(const FunctionDeclNode &law);

    // empty when this axiom may stand, otherwise the sentence. an axiom states what a bodyless
    // intrinsic computes and nothing else: about a function with a body it could contradict the body
    std::optional<std::string> axiom_refusal(const FunctionDeclNode &law);

    // empty when this `law::same` may stand, otherwise the sentence. only `===` spells one, and only
    // a law or a proof states one
    std::optional<std::string> law_same_refusal(
        const FunctionCallExprNode &call,
        const FunctionDeclNode *current_function
    );

    // the same for `law::decreases`, which a proof takes, and a loop as one of its leading steps
    std::optional<std::string> law_decreases_refusal(
        const FunctionCallExprNode &call,
        const FunctionDeclNode *current_function,
        bool leads_a_loop
    );

    // the same for `law::invariant`, which only a loop takes, as one of its leading steps
    std::optional<std::string> law_invariant_refusal(const FunctionCallExprNode &call, bool leads_a_loop);

    // the `law::invariant` and `law::decreases` calls a loop body starts with, before anything it runs
    std::vector<const FunctionCallExprNode *> leading_loop_steps(const ScopeNode &body);

    // the intrinsics the bundle's axioms name. an axiom vouches that each is a function of its
    // arguments, which is what lets the translator read one as opaque
    std::unordered_set<const FunctionDeclNode *> axiom_vouched_functions(Bundle &bundle);

    // the law of that name in an interface `conformer` declares, or null
    FunctionDeclNode *find_inherited_law(const ComplexType &conformer, const std::string &name);

    // one law an interface states, owed by one type that declares the conformance
    struct LawObligation
    {
        TypeDeclNode *conformer = nullptr;
        Module *module = nullptr;

        // the interface's law, a template over its parameters and associated types
        FunctionDeclNode *law = nullptr;

        // what the conformance binds those to. empty when `unchecked` says why there is no instance
        std::vector<ValueType> arguments;
        std::string unchecked;

        // the proof the conformer wrote for it, or null
        FunctionDeclNode *proof = nullptr;
    };

    // law_qualified_name's answer for an inherited law: the conformer, namespace included, then the law
    std::string law_obligation_name(const LawObligation &obligation);

    // every obligation of the modules that owe them (Module::owes_inherited_laws), in declaration
    // order. the monomorphizer mints an instance per entry and the prover reads the same list, so the
    // two cannot disagree
    std::vector<LawObligation> law_obligations(Bundle &bundle);

    // which kept modules owe the laws their types inherit from an interface
    enum class InheritedLaws
    {
        // `prove`: every one
        t_every_kept_module,

        // `test`: one that states a law, a proof or a waiver itself. a module that writes none runs
        // its tests whatever its types conform to
        t_modules_stating_laws
    };

    // drops the laws and proofs of every module not in `keeping` from its file roots and the arena,
    // before the semantic passes for a module that does not check them: OwnershipPass synthesizes
    // teardowns on a claim's behalf, and those would reach the object: an interface's law is a
    // template nothing walks, and an axiom is about a bodyless intrinsic, so both stay while any
    // module is kept: a kept conformer may owe the first, and a kept law may rest on the second
    void retire_laws(
        Bundle &bundle,
        const std::set<std::string> &keeping,
        InheritedLaws inherited = InheritedLaws::t_every_kept_module
    );
};

#endif
