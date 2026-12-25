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
    class StaticPropertyExprNode;
    class TypeDeclNode;

    // `"law$add_comm"`: unspellable, so only a proof's call can reach the overload set it is in
    std::string law_function_name(const std::string &name);

    // `"proof$add_comm"`, in no overload set
    std::string proof_function_name(const std::string &name);

    // the name as its author wrote it, for a diagnostic
    std::string law_display_name(const FunctionDeclNode &decl);

    // what a function a law reaches is called in a report: nobody wrote the name of an `init`
    std::string reached_name(const FunctionDeclNode &decl);

    // **a law's name in its module**, namespace included: what a run reports, its certificate's file,
    // its name in the kernel's statement and its line in the lock
    std::string law_qualified_name(const FunctionDeclNode &law);

    // the written name's first token, which a law is declared at. the node's own name token is minted
    TokenReference law_name_token(const FunctionDeclNode &law);

    // a null claim is a law whose statement did not parse, already reported
    struct LawStatement
    {
        std::vector<ExprNode *> premises;
        // in the block a collection literal in it was hoisted into, when there was one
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

    // `axiom name(...) => claim;`: accepted without proof. the parser takes one only where
    // Module::writes_compiler_attributes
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

    // the call under the borrow, read or temporary the resolver wrapped around an argument, else null
    FunctionCallExprNode *call_under(ExprNode *expr);

    // the call `law::defined` is asked of. null where it is asked of anything else
    FunctionCallExprNode *law_defined_operand(const FunctionCallExprNode &call);

    // the same for `law::defined` and `law::fits`, which a law or a proof states
    std::optional<std::string> law_defined_refusal(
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

    // `law function`: written for laws and never emitted. an instance answers through the flag it was cloned with
    bool is_specification(const FunctionDeclNode *decl);

    // empty when a call to a `law function` may stand here, otherwise the sentence: a law, a proof,
    // another one and the argument of a `law::` step may call one, which no program ever runs
    std::optional<std::string> specification_call_refusal(
        const FunctionDeclNode &callee,
        const FunctionDeclNode *current_function,
        bool in_law_step
    );

    // empty when a law may read this static as the constant its initializer computes, otherwise the
    // sentence: its type is `const`, so the type checker refuses every write to it outside the
    // initializer, and the initializer is the only value it ever holds
    std::optional<std::string> static_constant_refusal(const StaticPropertyExprNode &node);

    // the conjuncts of a `law::invariant` a debug build checks: those before the first that calls a
    // `law function`, since the ones after it may need it to hold to be defined. `holds` itself
    // when none does
    std::vector<ExprNode *> checked_invariant_conjuncts(ExprNode *holds);

    // the `law::invariant` and `law::decreases` calls a loop body starts with, before anything it runs
    std::vector<const FunctionCallExprNode *> leading_loop_steps(const ScopeNode &body);

    // the intrinsics the bundle's axioms name. an axiom vouches that each is a function of its
    // arguments, which is what lets the translator read one as opaque
    std::unordered_set<const FunctionDeclNode *> axiom_vouched_functions(Bundle &bundle);

    // the functions a law's premises and claim call
    std::vector<const FunctionDeclNode *> law_statement_callees(const FunctionDeclNode &law);

    // every function the statement runs, and every one a `law function` it runs does: no program runs
    // that one, so its body is a part of what the law says
    std::vector<const FunctionDeclNode *> law_statement_runs(const FunctionDeclNode &law);

    // **the functions a law says something of**, whose calls in the program have to be what the law reads:
    // the ones its statement runs, and the one it is filed under, a generic one by each of its instances
    std::vector<const FunctionDeclNode *> law_subjects(Bundle &bundle, const FunctionDeclNode &law);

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

        // a generic conformer is checked at its parameters' carriers: those, and the laws of their
        // constraints, which the obligation holds under
        std::vector<ValueType> carriers;
        std::vector<std::pair<FunctionDeclNode *, std::vector<ValueType>>> assumed;
    };

    // law_qualified_name's answer for an inherited law: the conformer, namespace included, then the law
    std::string law_obligation_name(const LawObligation &obligation);

    // every obligation of the modules that check their laws (Module::checks_laws), in declaration
    // order. the monomorphizer mints an instance per entry and the prover reads the same list, so the
    // two cannot disagree
    std::vector<LawObligation> law_obligations(Bundle &bundle);

    // drops the laws and proofs of every module not in `keeping` from its file roots and the arena,
    // before the semantic passes for a module that does not check them: OwnershipPass synthesizes
    // teardowns on a claim's behalf, and those would reach the object. while any module is kept, an
    // interface's law, an axiom, a struct's invariant and a law of no type stay: a kept conformer may
    // owe the first, a kept law may rest on the second and assume the third, and the fourth is lent as
    // its target's contract
    void retire_laws(Bundle &bundle, const std::set<std::string> &keeping);
};

#endif
