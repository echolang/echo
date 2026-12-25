#ifndef ASTLAWCARRIER_H
#define ASTLAWCARRIER_H

#pragma once

#include "AST/ASTDeclarationOrigin.h"
#include "AST/ASTValueType.h"
#include "Token.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace AST
{
    class Bundle;
    class FunctionDeclNode;
    class Module;
    class Namespace;
    class TypeParamDecl;

    // **what a generic law is proven of in place of a type parameter: its carrier.** a struct of no
    // fields that nothing else can name, conforming to each interface of the parameter's constraint and
    // to nothing more, each requirement answered by a member without a body. so the law's body resolves
    // against the constraint alone, and a law reads each answer as a function it knows only through the
    // constraint's laws. minted on first ask and kept on the declaration. parameters of one name and one
    // constraint, declared in one namespace of one module, share theirs, so a law about it is read by the
    // others. `apart` is what the parameters beside this one stand at: two of one declaration are two
    // types, whatever they are called. `ns` and `origin` are those of what declares the parameter, a
    // generic law or a generic conformer
    ComplexType *law_carrier_of(
        Bundle &bundle,
        Module &home,
        TypeParamDecl &param,
        Namespace *ns,
        const DeclarationOrigin &origin,
        const TokenReference &at,
        const std::vector<ValueType> &apart
    );

    // one carrier per parameter, in order, or why one of them can have none
    struct LawCarriers
    {
        std::vector<ValueType> carriers;
        std::string refusal;
    };

    LawCarriers law_carriers_of(
        Bundle &bundle,
        Module &home,
        const std::vector<TypeParamDecl *> &params,
        Namespace *ns,
        const DeclarationOrigin &origin,
        const TokenReference &at
    );

    // each law of each carrier's constraint, a template over its interface with what the carrier's
    // conformance binds it to: what a law proven at those carriers holds under
    std::vector<std::pair<FunctionDeclNode *, std::vector<ValueType>>> law_carrier_assumptions(
        const std::vector<ValueType> &carriers
    );

    // why `param` can have no carrier: a value parameter, or a constraint that is not a list of
    // interfaces without associated types. none when it can
    std::optional<std::string> law_carrier_refusal(const TypeParamDecl &param);

    // the law of the requirement's interface claiming `law::defined` of a call of it, else null
    const FunctionDeclNode *requirement_domain(const FunctionDeclNode &requirement);

    // the type is a carrier, or holds one anywhere: a type argument, a pointee, a payload
    bool mentions_law_carrier(const ValueType &type);

    // the carriers a type holds, anywhere in it
    void law_carriers_in(const ValueType &type, std::vector<const ComplexType *> &out);

    // a declaration over a carrier: a carrier's answer, or something instantiated at a carrier or owned by a
    // type that holds one. only a law reads it, so it has no symbol
    bool is_over_law_carrier(const FunctionDeclNode &decl);

    // a generic law at file scope in a module that checks its laws, and what it is proven at: one
    // carrier per type parameter. the monomorphizer mints the instance, and of each law of each carrier's
    // constraint one more, which the prover hands the kernel as what the instance assumes. two readers
    struct GenericLawInstance
    {
        FunctionDeclNode *law = nullptr;
        Module *module = nullptr;

        // the carriers, in parameter order. empty when `unchecked` says why there is no instance
        std::vector<ValueType> arguments;
        std::string unchecked;

        // each law of a carrier's constraint, a template over its interface, and what the carrier's
        // conformance binds it to
        std::vector<std::pair<FunctionDeclNode *, std::vector<ValueType>>> assumed;
    };

    std::vector<GenericLawInstance> generic_law_instances(Bundle &bundle);

    // one type of the program a carrier stands for, and the laws of the carrier's constraint at it: a
    // law proven at the carrier assumed them, so each must hold of this type too
    struct LawRangeMember
    {
        ValueType type;
        std::string name;

        // the type's declaration, or null for a primitive conforming by its operators
        const ComplexType *declared = nullptr;

        // the conformance answering each interface of the constraint, in its order. none for a primitive
        std::vector<ValueType> answering;

        // each law of the constraint, a template over its interface, and what this type's conformance binds.
        // none for a type of a kind no law reads, which no law is minted at
        std::vector<std::pair<FunctionDeclNode *, std::vector<ValueType>>> assumed;

        // a declared type or a primitive: a kind a law can be read at. a pointer, a vector, a weak
        // reference or a callable conforming by its operators is in the range all the same
        bool readable = true;
    };

    // a type a law may be minted at: a declared one, or a primitive. at any other kind a generic body
    // reads its parameter's value through the address it is, and is not the law the carriers stated
    bool law_readable_kind(const ValueType &type);

    // every type of the program conforming to each interface a carrier stands for: each declared type
    // and interned instance, and each type of any other kind a constrained parameter is bound to,
    // conforming by its operators. a carrier, or a type still
    // over a parameter, is none. two readers that must agree: the monomorphizer mints each law at each
    // type, and the prover asks for each
    std::vector<LawRangeMember> law_carrier_range(Bundle &bundle, const ComplexType &carrier);

    // the type a concrete instance of a template puts in each carrier's place, where an instance of the
    // same template at the carriers is that instance with each carrier replaced. none where they differ
    // in anything else, or a carrier is left unbound
    std::optional<std::vector<ValueType>> carrier_binding(
        const FunctionDeclNode &at_carriers,
        const FunctionDeclNode &concrete,
        const std::vector<ValueType> &carriers
    );
};

#endif
