#ifndef ASTTYPEINVARIANT_H
#define ASTTYPEINVARIANT_H

#pragma once

#include "AST/ASTPlaceExpr.h"
#include "AST/ASTValueType.h"

#include <optional>
#include <string>
#include <vector>

namespace AST
{
    class Bundle;
    class ComplexType;
    class ContainerModels;
    class ExprNode;
    class FunctionDeclNode;
    class Module;

    // `law name() => claim;` in a struct's body: what every value of the struct holds, over `$this`
    bool law_is_invariant(const FunctionDeclNode &law);

    // the invariants a struct states, in the order written. empty for any other type
    std::vector<FunctionDeclNode *> type_invariants(const ComplexType &type);

    // the first invariant a plain type keeps at any depth, which bytes nobody checked may break. null for none
    const FunctionDeclNode *invariant_any_bytes_break(const ValueType &type);

    // one way a value of a type with an invariant is made or changed, which has to establish it
    struct InvariantProducer
    {
        // a constructor, or a method that may change its receiver. null for the zero value a
        // declaration with no initializer holds
        FunctionDeclNode *decl = nullptr;

        // what its obligation is called after: `constructor`, a method's name, `$zero`. a second
        // overload of one name is `$2`, by declaration order
        std::string name;
    };

    // **every producer of a value of `type`**: its constructors (the memberwise one included, `init`
    // being planted in each), each method whose receiver it may write, and the zero value. a field of
    // the type is written through `$this` of one of these and nowhere else (invariant_write_refusal),
    // a synthesized copy is the value it copies, and every other function reaches a value through
    // one of these: so these and nothing else owe the invariant
    std::vector<InvariantProducer> invariant_producers(Bundle &bundle, const ComplexType &type);

    // is this a constructor of a type with an invariant, or a method that may change one's receiver
    bool is_invariant_producer(const FunctionDeclNode &decl);

    // one invariant owed by one producer, minted as a law by the prover
    struct InvariantObligation
    {
        ComplexType *type = nullptr;
        Module *module = nullptr;
        FunctionDeclNode *invariant = nullptr;
        InvariantProducer producer;
    };

    // what an invariant obligation is called in its module: the type, namespace included, the
    // producer, then the invariant
    std::string invariant_obligation_name(const InvariantObligation &obligation);

    // the producer as a diagnostic names it: `the constructor 'Clock(int32)'`
    std::string invariant_producer_words(const InvariantObligation &obligation);

    // every obligation of every struct that states an invariant, in declaration order
    std::vector<InvariantObligation> invariant_obligations(Bundle &bundle);

    // empty when this write may stand, otherwise the sentence. `place` is what an assignment writes or
    // a mutable borrow lends: a field of a type with an invariant is written only through `$this`,
    // inside the type's own constructors and methods, so every other value of it is one a producer made
    std::optional<std::string> invariant_write_refusal(
        ExprNode *place,
        const FunctionDeclNode *current_function,
        const ChainBases &chains
    );

    // does a value of `outer` hold one of `inner` in storage of its own, at any depth
    bool value_stores(const ValueType &outer, const ValueType &inner, const ContainerModels &models);

    // every type a value of this one can write through an address or a view it holds, at any depth
    std::vector<ValueType> written_through(const ValueType &type, const ContainerModels &models);

    // empty unless `method`, of a type with an invariant, answers a mutable address of something other
    // than the type, or a value that can hold a mutable way to what the type stores at any depth: a
    // caller would write a field through it with no member access in sight
    std::optional<std::string> invariant_address_result_refusal(
        const FunctionDeclNode &method,
        const ContainerModels &models
    );
};

#endif
