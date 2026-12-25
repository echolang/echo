#ifndef ASTLAWAGREEMENT_H
#define ASTLAWAGREEMENT_H

#pragma once

#include "AST/ASTValueType.h"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace AST
{
    class Bundle;
    class FunctionCallExprNode;
    class FunctionDeclNode;

    struct ChosenCall
    {
        const FunctionDeclNode *decl = nullptr;

        // is_settled_call or calls_a_types_own_operator, of each call here that chose it
        bool settled = false;
    };

    // can no other module take this call over. it writes its type arguments, so only a template answers it, it
    // finds the callee where it looks first, and each argument is its parameter's type as it stands, so
    // another template at best ties, which is an error
    bool is_settled_call(const FunctionCallExprNode &call);

    // could one call choose either, by how many arguments it hands over: a default may be left out
    bool fit_one_call(const FunctionDeclNode &a, const FunctionDeclNode &b);

    // every declaration the calls of a body chose, a closure's among them, and the initializer of each static
    // it reads. what the compiler plants to copy and to end a value is left out
    std::vector<ChosenCall> chosen_calls(const FunctionDeclNode &decl);

    // a function a law reaches at its carriers, and the program's instance of it with a type in each
    // carrier's place
    struct LawPlacement
    {
        const FunctionDeclNode *at_carriers = nullptr;
        const FunctionDeclNode *at_types = nullptr;
        std::vector<std::pair<const ComplexType *, ValueType>> bound;
    };

    // every instance the program makes of what a law's statement calls at its carriers
    std::vector<LawPlacement> law_placements(Bundle &bundle, const std::vector<const FunctionDeclNode *> &roots);

    // what a body may do with a type standing in a carrier's place
    enum class LawTypeUse
    {
        // anything: a law reads it as a value
        t_any,

        // hand one on, and neither copy one nor end one, either of which may run code of the type's own
        t_hand_on,

        // name it, as in `size<T>()`, and hold none
        t_name,
    };

    // does a function at its carriers, or one it calls, hold an optional of a carrier. `T?` where `T` may
    // be absent already is `T`, and a law tells the two apart. `reads_body` is false for a callee a law
    // reads as something other than its body
    bool forms_optional(
        const FunctionDeclNode &at_carriers,
        const std::function<bool(const FunctionDeclNode &)> &reads_body
    );

    // **is the body the program runs at these types the body the law was proven of.** a law at carriers
    // reads the declarations the carriers' body chose, and the same source at a type of the program may
    // choose others: a closer overload, one its module adds, one a constraint lets in. both bodies were
    // resolved by the one overload resolution there is, so they are compared call by call, by where each
    // call is written, through every callee. a call agrees where both chose one declaration, two instances of
    // one template at the same types, or the carrier's answer to a requirement and the type's own.
    // an operation a law reads as its container's model is compared too: the model is of the body as its
    // module wrote it. the sentence says which call is another at the types, none when no call is. `may` is what the bodies may do with the
    // types, for one no law reads as a value
    std::optional<std::string> law_disagreement(
        Bundle &bundle,
        const LawPlacement &placement,
        LawTypeUse may = LawTypeUse::t_any
    );
};

#endif
