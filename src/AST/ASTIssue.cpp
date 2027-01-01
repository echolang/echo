#include "AST/ASTIssue.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConformance.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <cctype>

#define ISSUE_MESSAGE_FNC(className) \
std::string AST::Issue::className::message() const

std::vector<AST::IssueLabel> AST::label_outside_primary(
    const AST::CodeRef &code_ref,
    const TokenReference &at,
    std::string message
)
{
    const auto [primary_line, primary_end] = code_ref.line_range();
    const uint32_t label_line = at.line();

    if (label_line >= primary_line && label_line <= primary_end) {
        return {};
    }

    return { AST::IssueLabel { at.make_slice(), std::move(message) } };
}

std::vector<AST::IssueLabel> AST::label_outside_primary(
    const AST::CodeRef &code_ref,
    const TokenSpan &at,
    std::string message
)
{
    const auto [primary_line, primary_end] = code_ref.line_range();
    const uint32_t label_line = at.first().line();

    if (label_line >= primary_line && label_line <= primary_end) {
        return {};
    }

    return { AST::IssueLabel { at.slice(), std::move(message) } };
}

ISSUE_MESSAGE_FNC(GenericError)
{
    return _message;
}

ISSUE_MESSAGE_FNC(GenericWarning)
{
    return _message;
}

ISSUE_MESSAGE_FNC(GenericInfo)
{
    return _message;
}

ISSUE_MESSAGE_FNC(UnexpectedToken)
{
    if (expected == Token::Type::t_unknown) {
        return "Unexpected token '" + token_type_string(actual) + "' found";
    }

    return "Unexpected token '" + token_type_string(actual) + "' found. Expected '" + token_type_string(expected) + "'";
}

std::string AST::Issue::UnexpectedToken::primary_label() const
{
    if (expected == Token::Type::t_unknown) {
        return "unexpected here";
    }

    return "expected " + token_type_string(expected);
}

// the previous declaration is a *label* - the renderer shows it in its own frame, quoting the line.
// see AST::to_diagnostic for how the token is resolved back to a file
ISSUE_MESSAGE_FNC(VariableRedeclaration)
{
    return fmt::format(
        "The variable '{}' is already declared and cannot be redeclared with a different type",
        previous_declaration->name()
    );
}

std::vector<AST::IssueLabel> AST::Issue::VariableRedeclaration::labels() const
{
    return { IssueLabel { previous_declaration->token_varname.make_slice(), "first declared here" } };
}

ISSUE_MESSAGE_FNC(TypeRedeclaration)
{
    return fmt::format("The type '{}' is already declared", type_name);
}

std::vector<AST::IssueLabel> AST::Issue::TypeRedeclaration::labels() const
{
    // naming the surviving declaration matters: every follow-on error the user sees comes from the
    // first declaration's layout, not from the one they are looking at
    return {
        IssueLabel {
            previous_declaration_token.make_slice(),
            "first declared here, and this is the one that is used" } };
}

ISSUE_MESSAGE_FNC(UnknownVariable)
{
    return fmt::format("The variable '{}' is not declared in the current scope", variable_name);
}

ISSUE_MESSAGE_FNC(CannotEmbed)
{
    return _message;
}

ISSUE_MESSAGE_FNC(CannotCollectAttribute)
{
    return _message;
}

ISSUE_MESSAGE_FNC(UnknownFunction)
{
    return fmt::format("The function '{}' could not be found", function_name);
}

ISSUE_MESSAGE_FNC(UnknownConstant)
{
    return fmt::format(
        "Unknown constant '{}'. A variable carries a '$' - did you mean '${}'? A constant is declared at "
        "file, namespace or struct scope, as `const {} = ...;`",
        constant_name, constant_name, constant_name
    );
}

ISSUE_MESSAGE_FNC(InterpolationWithoutDollar)
{
    return fmt::format(
        "'{}' is not a hole - a hole starts with '{{$'. Bind the value first, or write '\\{{' for a "
        "literal brace",
        snippet
    );
}

std::vector<AST::IssueNote> AST::Issue::InterpolationWithoutDollar::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "write the call or the constant into a variable and interpolate that: "
        "`int32 $t = twice($n);` then `\"{$t}\"`. a constant is not a variable, so `{LIMIT}` cannot "
        "be written `{$LIMIT}`" } };
}

ISSUE_MESSAGE_FNC(UnknownUse)
{
    return _message;
}

ISSUE_MESSAGE_FNC(DuplicateUse)
{
    return _message;
}

ISSUE_MESSAGE_FNC(AmbiguousUse)
{
    return _message;
}

ISSUE_MESSAGE_FNC(InvalidUse)
{
    return _message;
}

ISSUE_MESSAGE_FNC(LossOfPrecision)
{
    return fmt::format("This operation results in a loss of precision: {}", _message);
}

ISSUE_MESSAGE_FNC(InvalidTypeConversion)
{
    return fmt::format("Invalid type conversion: {}", _message);
}

ISSUE_MESSAGE_FNC(ConstViolation)
{
    return fmt::format("Const violation: {}", _message);
}

ISSUE_MESSAGE_FNC(IntegerOverflow)
{
    return fmt::format("Integer overflow: {}", _message);
}

ISSUE_MESSAGE_FNC(IntegerUnderflow)
{
    return fmt::format("Integer underflow: {}", _message);
}

ISSUE_MESSAGE_FNC(UnknownMember)
{
    return fmt::format("The type '{}' has no member named '{}'", type_name, member_name);
}

void AST::report_unknown_member(
    AST::Collector &collector,
    const AST::CodeRef &at,
    const std::string &member_name,
    const std::string &type_name,
    const AST::VarDeclNode *receiver
)
{
    collector.collect_issue<AST::Issue::UnknownMember>(
        at,
        member_name,
        type_name,
        default_interface_name(receiver)
    );
}

std::vector<AST::IssueNote> AST::Issue::UnknownMember::notes() const
{
    if (in_default_of.empty()) {
        return {};
    }

    return { IssueNote { NoteKind::t_note, fmt::format(
        "this is a default body of '{}', checked against each conformer it is instantiated for - a default "
        "can rely only on what '{}' requires",
        in_default_of, in_default_of
    ) } };
}

ISSUE_MESSAGE_FNC(UnknownStaticFunction)
{
    return fmt::format("The type '{}' has no static function named '{}'", type_name, function_name);
}

ISSUE_MESSAGE_FNC(CannotConstructType)
{
    return fmt::format("The type '{}' cannot be constructed", type_name);
}

std::vector<AST::IssueNote> AST::Issue::CannotConstructType::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "only a struct or a class has constructors. T(...) names those after T is bound - "
        "a primitive, an interface, or a type parameter that never became one of those has none" } };
}

std::vector<AST::IssueNote> AST::Issue::UnknownStaticFunction::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "a static function is declared 'static function' in the type's body and called on the type "
        "itself. an ordinary method is reached through a value instead, with '->'" } };
}

ISSUE_MESSAGE_FNC(UnknownStaticProperty)
{
    return fmt::format("The type '{}' has no static property named '{}'", type_name, property_name);
}

std::vector<AST::IssueNote> AST::Issue::UnknownStaticProperty::notes() const
{
    // the second note is the one a reader hits inside an initializer, and it is a *rule* rather than a
    // limitation worth apologising for: a static's initializer may name statics declared before it, and
    // nothing else - which is what makes a cycle between two of them unwritable rather than something
    // the compiler has to go looking for
    return {
        IssueNote { NoteKind::t_help,
            "a static property is declared 'static' in the type's body and read on the type itself. "
            "an ordinary property lives in each value instead, and is reached through one with '->'" },
        IssueNote { NoteKind::t_note,
            "inside a static's initializer only statics declared before it can be named - including "
            "the one being declared, which is not yet one of them" },
    };
}

ISSUE_MESSAGE_FNC(UnboundShorthandCall)
{
    return fmt::format(
        "'.{}(...)' takes its type from where its value goes, and nothing here says what that is",
        function_name
    );
}

std::vector<AST::IssueNote> AST::Issue::UnboundShorthandCall::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "name the type - 'SomeType::" + function_name + "(...)' - or give the destination a declared "
        "type. a shorthand reads its owner from a return type, a declared variable's type, or the "
        "parameter it is passed to" } };
}

ISSUE_MESSAGE_FNC(AmbiguousShorthandCall)
{
    return _message;
}

std::vector<AST::IssueNote> AST::Issue::AmbiguousShorthandCall::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "a shorthand has no type of its own, so it cannot be what tells these apart - and unlike an "
        "ordinary argument there is nothing to cast. name the type at the call instead" } };
}

ISSUE_MESSAGE_FNC(StaticOutsideType)
{
    return fmt::format("'{}' is not declared inside a type, so it cannot be static", function_name);
}

std::vector<AST::IssueNote> AST::Issue::StaticOutsideType::notes() const
{
    // worded for both positions this refuses - a declaration at file scope and one in a body - since
    // what is missing is the same thing in each: a type to do the owning
    return { IssueNote { NoteKind::t_help,
        "'static' says which type owns a declaration, and here there is none to own it. remove the "
        "modifier, or move the declaration into a type's body" } };
}

ISSUE_MESSAGE_FNC(ConstOnStaticFunction)
{
    return fmt::format("'{}' is static, so it has no receiver for 'const' to qualify", function_name);
}

std::vector<AST::IssueNote> AST::Issue::ConstOnStaticFunction::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "'const function' says the method only reads the value it was called on. a static is called "
        "on the type and never on a value, so write 'const' on the parameters that are read-only "
        "instead" } };
}

ISSUE_MESSAGE_FNC(ArgumentTypeMismatch)
{
    return _message;
}

ISSUE_MESSAGE_FNC(UnresolvedTypeParameter)
{
    return _message;
}

ISSUE_MESSAGE_FNC(UnsatisfiedTypeConstraint)
{
    return _message;
}

ISSUE_MESSAGE_FNC(UnmetInterfaceRequirement)
{
    return _message;
}

ISSUE_MESSAGE_FNC(AmbiguousDefault)
{
    return _message;
}
ISSUE_MESSAGE_FNC(PositionalAfterNamed)
{
    return _message;
}

ISSUE_MESSAGE_FNC(UnknownArgumentName)
{
    return _message;
}

ISSUE_MESSAGE_FNC(DuplicateArgumentName)
{
    return _message;
}

ISSUE_MESSAGE_FNC(MissingArgumentLabel)
{
    return _message;
}

ISSUE_MESSAGE_FNC(MissingArgument)
{
    return _message;
}

ISSUE_MESSAGE_FNC(DefaultNeedsItself)
{
    return _message;
}

ISSUE_MESSAGE_FNC(NamedArgumentNotCallable)
{
    return _message;
}

ISSUE_MESSAGE_FNC(PrivatePropertyNeedsInitializer)
{
    return _message;
}

ISSUE_MESSAGE_FNC(DuplicateInit)
{
    return _message;
}

ISSUE_MESSAGE_FNC(InitHasParameterList)
{
    return _message;
}

ISSUE_MESSAGE_FNC(InitHasReturnType)
{
    return _message;
}

ISSUE_MESSAGE_FNC(InitAssignsOnSomePaths)
{
    return _message;
}

ISSUE_MESSAGE_FNC(NoValueToStartWith)
{
    return _message;
}

ISSUE_MESSAGE_FNC(ConstructionLeavesFieldUnassigned)
{
    return _message;
}

ISSUE_MESSAGE_FNC(InitReadsUnassignedField)
{
    return _message;
}

ISSUE_MESSAGE_FNC(DerivedFieldHasDefault)
{
    return _message;
}

ISSUE_MESSAGE_FNC(DuplicateParameterLabel)
{
    return _message;
}

ISSUE_MESSAGE_FNC(ParameterNeedsType)
{
    return _message;
}

ISSUE_MESSAGE_FNC(PromotedParameterNotOnConstructor)
{
    return _message;
}

ISSUE_MESSAGE_FNC(DuplicatePromotedProperty)
{
    return _message;
}

std::vector<AST::IssueLabel> AST::Issue::DuplicatePromotedProperty::labels() const
{
    return { IssueLabel { first_declaration.make_slice(), "first declared here" } };
}

ISSUE_MESSAGE_FNC(CopyConstructorCannotPromote)
{
    return _message;
}

ISSUE_MESSAGE_FNC(PromotedParameterCannotBeStatic)
{
    return _message;
}

ISSUE_MESSAGE_FNC(PromotedParameterCannotCarryAccess)
{
    return _message;
}

ISSUE_MESSAGE_FNC(DuplicateFunctionSignature)
{
    return _message;
}

ISSUE_MESSAGE_FNC(OperatorTakenOver)
{
    return fmt::format(
        "'{}' would take over '{}', which '{}' declares for its own type. Only the module a type is from may "
        "declare its operators again.",
        taking, own, module_name
    );
}

std::vector<AST::IssueNote> AST::Issue::OperatorTakenOver::notes() const
{
    return { IssueNote { NoteKind::t_help,
        is_bracket
            ? "Wrap the type in one of your own, or index it by a type its own operator does not take."
            : "Wrap the type in one of your own and declare the operator for that." } };
}

ISSUE_MESSAGE_FNC(DuplicateExportName)
{
    return fmt::format(
        "'{}' is already exported - two exports cannot share a name, because "
        "the name is the symbol the host looks up",
        export_name
    );
}

std::vector<AST::IssueLabel> AST::Issue::DuplicateExportName::labels() const
{
    return label_outside_primary(code_ref, first_declaration, "first exported here");
}

ISSUE_MESSAGE_FNC(NoMatchingOverload)
{
    return _message;
}

std::vector<AST::IssueNote> AST::Issue::NoMatchingOverload::notes() const
{
    if (reach_note.empty()) {
        return {};
    }

    return { IssueNote { NoteKind::t_help, reach_note } };
}

ISSUE_MESSAGE_FNC(AmbiguousCall)
{
    return _message;
}

ISSUE_MESSAGE_FNC(UnsafePromotion)
{
    return fmt::format(
        "cannot form '{}' from a raw address outside an 'unsafe' block. A borrow is a trusted typed "
        "view: every access through it, here and in everything it is passed to, is optimized as '{}' "
        "- so establishing one over raw storage is a promise only you can make.",
        borrow_type, borrow_type
    );
}

std::vector<AST::IssueNote> AST::Issue::UnsafePromotion::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "inside 'unsafe { }' you assert the address is non-null, aligned, holds a complete and valid "
        "value of that type, stays valid for as long as the borrow is used, and that reading it at "
        "that type is compatible with every other typed access to the same storage. It does not "
        "assert that the borrow is the only one" } };
}

ISSUE_MESSAGE_FNC(UnsafeFunctionPointerCast)
{
    return fmt::format(
        "cannot read a '{}' as a '{}' outside an 'unsafe' block. A C function pointer is a trusted "
        "typed callable: calling through it is the signature you wrote, so establishing one over a "
        "raw word - or extracting the word - is a promise only you can make.",
        from_type, to_type
    );
}

std::vector<AST::IssueNote> AST::Issue::UnsafeFunctionPointerCast::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "inside 'unsafe { }' you assert the word is the address of a function with that signature, "
        "or that you are extracting that address to store it. The compiler does not check either. "
        "'&name' is the safe producer" } };
}

ISSUE_MESSAGE_FNC(UnsafePointerCast)
{
    return fmt::format(
        "cannot read a '{}' as a '{}' outside an 'unsafe' block. {}.",
        from_type, to_type, reason
    );
}

std::vector<AST::IssueNote> AST::Issue::UnsafePointerCast::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "inside 'unsafe { }' you assert that what is written through the address keeps every promise its "
        "storage makes: a const value stays as it is, and a type with an invariant keeps it. The compiler "
        "does not check either" } };
}

ISSUE_MESSAGE_FNC(AssumeRequiresUnsafe)
{
    return _message;
}

std::vector<AST::IssueNote> AST::Issue::AssumeRequiresUnsafe::notes() const
{
    return { IssueNote { NoteKind::t_help, "write it inside an 'unsafe' block" } };
}

ISSUE_MESSAGE_FNC(BindUncheckedRequiresUnsafe)
{
    return _message;
}

std::vector<AST::IssueNote> AST::Issue::BindUncheckedRequiresUnsafe::notes() const
{
    return { IssueNote { NoteKind::t_help, "write it inside an 'unsafe' block" } };
}

ISSUE_MESSAGE_FNC(DuplicateLawName)
{
    return fmt::format("A law called '{}' is already declared here.", law_name);
}

std::vector<AST::IssueLabel> AST::Issue::DuplicateLawName::labels() const
{
    return label_outside_primary(code_ref, first_declaration, "first declaration");
}

ISSUE_MESSAGE_FNC(LawTypeParameters)
{
    return fmt::format("The law '{}' cannot have type parameters of its own.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawTypeParameters::notes() const
{
    return { IssueNote {
        NoteKind::t_note,
        "a law in a type's body is about that type's own parameters; a law about every type of its own "
        "belongs at file scope, `law name<T>(...) => ...;`"
    } };
}

ISSUE_MESSAGE_FNC(InvalidAxiom)
{
    return fmt::format("'{}' cannot be an axiom. {}", law_name, reason);
}

ISSUE_MESSAGE_FNC(LawSameOutsideALaw)
{
    return reason;
}

ISSUE_MESSAGE_FNC(LawDefinedOutsideALaw)
{
    return reason;
}

ISSUE_MESSAGE_FNC(LawDecreasesOutsideAProof)
{
    return reason;
}

ISSUE_MESSAGE_FNC(LawInvariantOutsideALoop)
{
    return reason;
}

ISSUE_MESSAGE_FNC(SpecificationCalledByProgram)
{
    return reason;
}

ISSUE_MESSAGE_FNC(LawClaimNotBool)
{
    return fmt::format("A law's {} has to be a 'bool', and this one is a '{}'.", part, written_type);
}

ISSUE_MESSAGE_FNC(LawReachesUnprovable)
{
    return fmt::format("The law '{}' cannot be checked: it reaches {}.", law_name, reached);
}

std::vector<AST::IssueLabel> AST::Issue::LawReachesUnprovable::labels() const
{
    return label_outside_primary(code_ref, at, "reached here");
}

ISSUE_MESSAGE_FNC(LawOperationNotShownDefined)
{
    return fmt::format("The law '{}' reaches {}, and nothing shows that it cannot happen.", law_name, what);
}

std::vector<AST::IssueLabel> AST::Issue::LawOperationNotShownDefined::labels() const
{
    return label_outside_primary(code_ref, at, "reached here");
}

std::vector<AST::IssueNote> AST::Issue::LawOperationNotShownDefined::notes() const
{
    return { IssueNote { NoteKind::t_help, "a `where` that rules it out shows it, or a proof that splits on it" } };
}

ISSUE_MESSAGE_FNC(LawOperationNotShownInLoop)
{
    return fmt::format(
        "The law '{}' reaches {}, and the invariants of the loop it is in do not show that it cannot happen.",
        law_name,
        what
    );
}

std::vector<AST::IssueLabel> AST::Issue::LawOperationNotShownInLoop::labels() const
{
    return label_outside_primary(code_ref, at, "reached here");
}

std::vector<AST::IssueNote> AST::Issue::LawOperationNotShownInLoop::notes() const
{
    return { IssueNote { NoteKind::t_help, "a round knows only the loop's invariants and its condition: an invariant that rules it out shows it" } };
}

ISSUE_MESSAGE_FNC(LawInvariantNotShownAtStart)
{
    return fmt::format(
        "The law '{}' needs a loop invariant in '{}' to hold where the loop starts, and nothing shows that it does.",
        law_name,
        function
    );
}

std::vector<AST::IssueLabel> AST::Issue::LawInvariantNotShownAtStart::labels() const
{
    return label_outside_primary(code_ref, stated, "not shown where the loop starts");
}

std::vector<AST::IssueNote> AST::Issue::LawInvariantNotShownAtStart::notes() const
{
    if (in_a_round) {
        return { IssueNote {
            NoteKind::t_help,
            "the loop starts in a round of the loop around it, which knows only that loop's invariants and its condition: one of them has to show it"
        } };
    }

    return { IssueNote { NoteKind::t_help, "the values the loop starts from have to satisfy it: a `where` on the law can say so, or the invariant can claim less" } };
}

ISSUE_MESSAGE_FNC(LawInvariantNotKept)
{
    return fmt::format(
        "The law '{}' needs a loop invariant in '{}' to hold again after every round, and a round may break it.",
        law_name,
        function
    );
}

std::vector<AST::IssueLabel> AST::Issue::LawInvariantNotKept::labels() const
{
    return label_outside_primary(code_ref, stated, "may not hold after a round");
}

std::vector<AST::IssueNote> AST::Issue::LawInvariantNotKept::notes() const
{
    std::vector<IssueNote> notes;

    if (!example.empty()) {
        notes.push_back(IssueNote { NoteKind::t_note, fmt::format("it holds where a round starts from {}, and not after it", example) });
    }

    notes.push_back(IssueNote {
        NoteKind::t_help,
        "a round knows only the loop's invariants and its condition, and this has to follow from them one round later, where the loop ends too"
    });

    return notes;
}

ISSUE_MESSAGE_FNC(LawInvariantStageNotShown)
{
    return fmt::format(
        "The law '{}' reaches a loop in '{}' with a loop invariant no round is shown to keep.",
        law_name,
        function
    );
}

std::vector<AST::IssueLabel> AST::Issue::LawInvariantStageNotShown::labels() const
{
    return label_outside_primary(code_ref, stated, "not shown to hold where the next round starts");
}

std::vector<AST::IssueNote> AST::Issue::LawInvariantStageNotShown::notes() const
{
    std::vector<IssueNote> notes;

    if (!first) {
        notes.push_back(IssueNote {
            NoteKind::t_note,
            "the invariants above it were shown first, and a round knows them where it starts and where it ends"
        });
    }

    notes.push_back(IssueNote {
        NoteKind::t_help,
        "an invariant this one needs goes above it: a round knows the ones above where it starts and where it ends, and none below"
    });

    return notes;
}

ISSUE_MESSAGE_FNC(LawLoopRoundNotShown)
{
    return fmt::format(
        "The law '{}' reaches a loop in '{}' whose rounds are not shown to keep its invariants.",
        law_name,
        function
    );
}

std::vector<AST::IssueLabel> AST::Issue::LawLoopRoundNotShown::labels() const
{
    return label_outside_primary(code_ref, at, "this loop");
}

std::vector<AST::IssueNote> AST::Issue::LawLoopRoundNotShown::notes() const
{
    return {
        IssueNote {
            NoteKind::t_note,
            "no values echoc tried start a round that breaks an invariant or an operation, so it cannot name which part is not shown"
        },
        IssueNote {
            NoteKind::t_help,
            "each invariant has to hold again after a round from the invariants and the condition alone, and `law::decreases` can say what a round makes smaller"
        },
        IssueNote {
            NoteKind::t_help,
            "invariants written as `law::invariant` lines of their own are shown one at a time, each from the ones above it"
        },
    };
}

ISSUE_MESSAGE_FNC(LawRefuted)
{
    return fmt::format("The law '{}' is false.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawRefuted::notes() const
{
    if (counterexample.empty()) {
        return {};
    }

    return { IssueNote { NoteKind::t_note, fmt::format("it fails for {}", counterexample) } };
}

ISSUE_MESSAGE_FNC(LawRefutationUnconfirmed)
{
    return fmt::format("The law '{}' could not be proven.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawRefutationUnconfirmed::notes() const
{
    return {
        IssueNote { NoteKind::t_note, fmt::format("the search found it false for {}, which the checker could not confirm", counterexample) },
        IssueNote { NoteKind::t_help, "the checker confirms a counterexample whose claim evaluates to false without an opaque call" },
    };
}

ISSUE_MESSAGE_FNC(LawNotProven)
{
    return fmt::format("The law '{}' could not be proven.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawNotProven::notes() const
{
    return {
        IssueNote { NoteKind::t_note, fmt::format("stuck on: {}", goal) },
        IssueNote { NoteKind::t_help, advice },
    };
}

ISSUE_MESSAGE_FNC(LawNotCertified)
{
    return fmt::format("The law '{}' could not be certified.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawNotCertified::notes() const
{
    if (!reason.empty()) {
        return {
            IssueNote { NoteKind::t_note, fmt::format("the checker refused the certificate the search built: {}", reason) },
            IssueNote { NoteKind::t_help, "a proof body can make the case splits and apply the laws a certificate needs" },
        };
    }

    return {
        IssueNote { NoteKind::t_note, "the checker accepted no certificate for it, and only the checker decides that a law is proven" },
        IssueNote { NoteKind::t_help, "a proof body can make the case splits and apply the laws a certificate needs" },
    };
}

namespace
{
    // a phrase opening a sentence
    std::string capitalized(std::string phrase)
    {
        if (!phrase.empty()) {
            phrase[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(phrase[0])));
        }

        return phrase;
    }
};

ISSUE_MESSAGE_FNC(InvariantNotEstablished)
{
    return fmt::format("{} is not shown to keep the invariant '{}' of '{}'.", capitalized(producer), invariant, type_name);
}

std::vector<AST::IssueNote> AST::Issue::InvariantNotEstablished::notes() const
{
    return {
        IssueNote { NoteKind::t_note, fmt::format("stuck on: {}", goal) },
        IssueNote {
            NoteKind::t_help,
            fmt::format(
                "every law handed a '{}' assumes '{}' of it, so each constructor, and each method that changes one, has to leave it holding",
                type_name,
                invariant
            )
        },
    };
}

ISSUE_MESSAGE_FNC(InvariantBroken)
{
    return fmt::format("{} breaks the invariant '{}' of '{}'.", capitalized(producer), invariant, type_name);
}

std::vector<AST::IssueNote> AST::Issue::InvariantBroken::notes() const
{
    if (counterexample.empty()) {
        return {};
    }

    return { IssueNote { NoteKind::t_note, fmt::format("it does for {}", counterexample) } };
}

ISSUE_MESSAGE_FNC(InvariantObligationUnchecked)
{
    return fmt::format(
        "{} cannot be checked against the invariant '{}' of '{}': {}.",
        capitalized(producer),
        invariant,
        type_name,
        reason
    );
}

std::vector<AST::IssueNote> AST::Issue::InvariantObligationUnchecked::notes() const
{
    return { IssueNote {
        NoteKind::t_note,
        fmt::format("no law handed a '{}' is proven while one of its producers is not checked", type_name)
    } };
}

ISSUE_MESSAGE_FNC(LawRestsOnInvariant)
{
    return fmt::format(
        "The law '{}' holds where its '{}' keeps the invariant '{}', which {} is not shown to keep.",
        law_name,
        type_name,
        invariant,
        producer
    );
}

std::vector<AST::IssueNote> AST::Issue::LawRestsOnInvariant::notes() const
{
    return { IssueNote {
        NoteKind::t_note,
        "the kernel proved it from the invariant, and that holds of every value only once every constructor and changing method keeps it"
    } };
}

ISSUE_MESSAGE_FNC(InvariantOverBorrow)
{
    return fmt::format(
        "The invariant '{}' reads what {} borrows, a '{}': whoever owns that storage writes it with no constructor "
        "or method of the struct running.",
        law_name, field, type_name
    );
}

std::vector<AST::IssueNote> AST::Issue::InvariantOverBorrow::notes() const
{
    return { IssueNote {
        NoteKind::t_help,
        "an invariant speaks of what the struct holds itself, a borrowed run's length included; keep a copy to speak of the contents"
    } };
}

ISSUE_MESSAGE_FNC(InvariantFieldWrite)
{
    return sentence;
}

ISSUE_MESSAGE_FNC(UnsafeExternWrite)
{
    return fmt::format(
        "a '{}' keeps a promise about its storage, and handing its address to an external function that may write through "
        "it is 'unsafe'.",
        type_name
    );
}

std::vector<AST::IssueNote> AST::Issue::UnsafeExternWrite::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "inside 'unsafe { }' you assert that what the function writes keeps that promise; or hand it a 'ptr<const T>'" } };
}

ISSUE_MESSAGE_FNC(UnsafeCall)
{
    if (is_reference) {
        return fmt::format(
            "'{}' is an 'unsafe function', and a call through its address could not say so: taking it is 'unsafe'.",
            function
        );
    }

    return fmt::format("'{}' is an 'unsafe function', and calling it is 'unsafe'.", function);
}

std::vector<AST::IssueNote> AST::Issue::UnsafeCall::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "inside 'unsafe { }' you promise what the function asks of its caller, which its documentation says" } };
}

ISSUE_MESSAGE_FNC(MisplacedUnsafe)
{
    return fmt::format("'{}' cannot be an 'unsafe function': {}.", function, reason);
}

ISSUE_MESSAGE_FNC(InvariantOfAnyBytes)
{
    return fmt::format(
        "'{}' takes a 'plain' type and may make a '{}' of any bytes, which need not keep its invariant '{}'.",
        function,
        type_name,
        law_name
    );
}

std::vector<AST::IssueNote> AST::Issue::InvariantOfAnyBytes::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "build the value with its constructor; inside 'unsafe { }' you assert that the bytes keep the invariant" } };
}

ISSUE_MESSAGE_FNC(ContainerFieldWrite)
{
    return fmt::format(
        "'{}' is a field of '{}', whose length and storage its own code keeps consistent: written from outside the "
        "standard library, it is 'unsafe'.",
        field,
        type_name
    );
}

std::vector<AST::IssueNote> AST::Issue::ContainerFieldWrite::notes() const
{
    return { IssueNote { NoteKind::t_help, "use the container's own operations, or write it inside an 'unsafe' block" } };
}

ISSUE_MESSAGE_FNC(ContainerBuiltFromFields)
{
    return fmt::format(
        "a '{}' is built here from its fields, whose length and storage its own code keeps consistent: built from "
        "outside the standard library, it is 'unsafe'.",
        type_name
    );
}

std::vector<AST::IssueNote> AST::Issue::ContainerBuiltFromFields::notes() const
{
    return { IssueNote { NoteKind::t_help, "make it with the container's own operations, or build it inside an 'unsafe' block" } };
}

std::vector<AST::IssueNote> AST::Issue::InvariantFieldWrite::notes() const
{
    return { IssueNote {
        NoteKind::t_help,
        "call a method of the type that makes the change, or build a new value with one of its constructors"
    } };
}

ISSUE_MESSAGE_FNC(LawGenericTypeOutside)
{
    return fmt::format(
        "The law '{}' is about every type its parameters stand for, and '{}' conforms but is not one it speaks for: {}.",
        law_name, type_name, reason
    );
}

std::vector<AST::IssueNote> AST::Issue::LawGenericTypeOutside::notes() const
{
    return { IssueNote {
        NoteKind::t_help,
        "a law about every type reads each as a value whose answers are functions of their arguments: a "
        "class, a struct holding a handle, and an answer that writes shared state are none"
    } };
}

ISSUE_MESSAGE_FNC(LawObligationUnchecked)
{
    return fmt::format("'{}' cannot be checked against the law '{}' it inherits: {}.", type_name, law_name, reason);
}

std::vector<AST::IssueNote> AST::Issue::LawObligationUnchecked::notes() const
{
    return { IssueNote {
        NoteKind::t_help,
        fmt::format("write `unsafe law {} '<why>';` in the type's body to accept that it is not checked", law_name)
    } };
}

ISSUE_MESSAGE_FNC(LawWaiverUnneeded)
{
    return fmt::format("The law '{}' is proven, so its waiver is not needed.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawWaiverUnneeded::notes() const
{
    return { IssueNote { NoteKind::t_help, fmt::format("remove `unsafe law {}` from the type's body", waived) } };
}

ISSUE_MESSAGE_FNC(LawSpecificationNotApproved)
{
    return fmt::format("The specification of the law '{}' is not approved: {} has no line for it.", law_name, lock);
}

std::vector<AST::IssueNote> AST::Issue::LawSpecificationNotApproved::notes() const
{
    return { IssueNote {
        NoteKind::t_help,
        fmt::format("a person approves a specification with `echoc prove --approve-spec`, and review sees {} change", lock)
    } };
}

ISSUE_MESSAGE_FNC(LawSpecificationChanged)
{
    return fmt::format("The specification of the law '{}' changed since it was approved: its {} moved.", law_name, part);
}

std::vector<AST::IssueNote> AST::Issue::LawSpecificationChanged::notes() const
{
    return { IssueNote {
        NoteKind::t_help,
        fmt::format("a person approves a specification with `echoc prove --approve-spec`, and review sees {} change", lock)
    } };
}

ISSUE_MESSAGE_FNC(LawLockUnreadable)
{
    return fmt::format("{} does not read: {}.", lock, reason);
}

ISSUE_MESSAGE_FNC(LawLockNameShared)
{
    return fmt::format("Another law of this module is also called '{}', and {} keeps one line per name.", law_name, lock);
}

std::vector<AST::IssueLabel> AST::Issue::LawLockNameShared::labels() const
{
    return label_outside_primary(code_ref, first_declaration, "the other one");
}

std::vector<AST::IssueNote> AST::Issue::LawLockNameShared::notes() const
{
    return { IssueNote {
        NoteKind::t_note,
        "a law is named by its namespace, the type that owes it when it is inherited, and its own name"
    } };
}

ISSUE_MESSAGE_FNC(UnknownLawTarget)
{
    return fmt::format("The law '{}' verifies '{}', which names no function.", law_name, target);
}

ISSUE_MESSAGE_FNC(LawTargetNotReached)
{
    return fmt::format("The law '{}' verifies '{}', which its statement never calls.", law_name, target);
}

std::vector<AST::IssueNote> AST::Issue::LawTargetNotReached::notes() const
{
    return { IssueNote {
        NoteKind::t_note,
        "a law verifies the body of a function its premises or claim call; everything else they reach is its specification"
    } };
}

ISSUE_MESSAGE_FNC(LawArgumentsOverlap)
{
    return fmt::format(
        "The law '{}' reads the arguments of '{}' as storage of their own, and this program calls it where two of them may be one.",
        law_name,
        function
    );
}

std::vector<AST::IssueLabel> AST::Issue::LawArgumentsOverlap::labels() const
{
    return label_outside_primary(code_ref, call, "called here");
}

std::vector<AST::IssueNote> AST::Issue::LawArgumentsOverlap::notes() const
{
    return { IssueNote { NoteKind::t_help, "hand one of them a copy at the call, or take the one the function only reads by value" } };
}

ISSUE_MESSAGE_FNC(LawBorrowKeptPastMove)
{
    return left_by_method
        ? fmt::format("{}, and this program leaves {} able to write what one of its methods lent out.", rests, holder)
        : fmt::format("{}, and this program still uses {} naming storage after that storage changed hands.", rests, holder);
}

std::vector<AST::IssueLabel> AST::Issue::LawBorrowKeptPastMove::labels() const
{
    return label_outside_primary(code_ref, moved, left_by_method ? "left by this method" : "moved or given back here");
}

std::vector<AST::IssueNote> AST::Issue::LawBorrowKeptPastMove::notes() const
{
    return { IssueNote {
        NoteKind::t_help,
        left_by_method
            ? "hand out a copy, or a 'const' view of it"
            : "use the borrow before the move, take it again from the new owner, or hand over a copy"
    } };
}

ISSUE_MESSAGE_FNC(LawCertificateRejected)
{
    return stale
        ? fmt::format("The certificate for the law '{}' is stale: it was written before what the law checks changed.", law_name)
        : fmt::format("The checker rejected the certificate offered for the law '{}'.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawCertificateRejected::notes() const
{
    if (!reason.empty()) {
        return {
            IssueNote { NoteKind::t_note, fmt::format("the checker refused it at {}", reason) },
            IssueNote {
                NoteKind::t_help,
                "remove it from proofs/ to let echoc build one, or write `echoc prove --emit-obligations <dir>` to see what is checked"
            },
        };
    }

    return { IssueNote {
        NoteKind::t_help,
        "remove it from proofs/ to let echoc build one, or write `echoc prove --emit-obligations <dir>` to see what is checked"
    } };
}

ISSUE_MESSAGE_FNC(LawCheckerUnavailable)
{
    return fmt::format("No law can be proven: {}.", reason);
}

std::vector<AST::IssueNote> AST::Issue::LawCheckerUnavailable::notes() const
{
    return { IssueNote {
        NoteKind::t_help,
        "echoc looks for 'echo-checker' beside itself, or where ECHO_CHECKER names it"
    } };
}

ISSUE_MESSAGE_FNC(LawCheckerStopped)
{
    return fmt::format("The law '{}' is not proven: the checker {} while searching for a proof of it.", law_name, how);
}

std::vector<AST::IssueNote> AST::Issue::LawCheckerStopped::notes() const
{
    return {
        IssueNote { NoteKind::t_note, "the rest of the run was checked again without this search" },
        IssueNote { NoteKind::t_help, "`echoc prove --emit-obligations <dir>` writes the statement the checker was given" },
    };
}

ISSUE_MESSAGE_FNC(LawSearchSpent)
{
    return fmt::format("The law '{}' is not proven: its search spent every step a search may take.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawSearchSpent::notes() const
{
    return {
        IssueNote { NoteKind::t_note, "the bound is a count, so the answer is the same on every machine" },
        IssueNote { NoteKind::t_help, "a proof body that splits the cases or applies another law leaves less to search for" },
    };
}

ISSUE_MESSAGE_FNC(LawStoppedWith)
{
    return fmt::format("Where the search for '{}' stopped, it still had to show {}.", law_name, goal);
}

std::vector<AST::IssueNote> AST::Issue::LawStoppedWith::notes() const
{
    std::vector<IssueNote> out;

    for (const std::string &fact : known) {
        out.push_back(IssueNote { NoteKind::t_note, fmt::format("known there: {}", fact) });
    }

    return out;
}

ISSUE_MESSAGE_FNC(LawCheckerStoppedSearch)
{
    return fmt::format("The checker {} while searching for {}, which is left unproven.", how, what);
}

std::vector<AST::IssueNote> AST::Issue::LawCheckerStoppedSearch::notes() const
{
    return {
        IssueNote { NoteKind::t_note, "a law that needs it is not proven, and the rest of the run was checked again without it" },
        IssueNote { NoteKind::t_help, "`echoc prove --emit-obligations <dir>` writes the statement the checker was given" },
    };
}

ISSUE_MESSAGE_FNC(LawPremisesUnsatisfiable)
{
    return fmt::format("The premises of the law '{}' can never all hold, so it says nothing.", law_name);
}

ISSUE_MESSAGE_FNC(NotAProofStep)
{
    return fmt::format("This is not a step the proof of '{}' can take.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::NotAProofStep::notes() const
{
    return { IssueNote {
        NoteKind::t_note,
        "a proof body holds 'match' and 'if' to split cases, calls to laws, 'assert' and local declarations"
    } };
}

ISSUE_MESSAGE_FNC(LawApplicationNotSmaller)
{
    return fmt::format("The proof of '{}' applies the law to itself without stepping to a smaller value.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawApplicationNotSmaller::notes() const
{
    return {
        IssueNote {
            NoteKind::t_note,
            "every application of a law inside its own proof has to pass a part of the same parameter, "
            "a binding of a 'match' over it"
        },
        IssueNote { NoteKind::t_help, "or begin the proof with `law::decreases(<measure>);` and make that smaller" },
    };
}

ISSUE_MESSAGE_FNC(LawMeasureNotSmaller)
{
    return fmt::format("The proof of '{}' applies the law to itself where its measure is not shown smaller.", law_name);
}

std::vector<AST::IssueNote> AST::Issue::LawMeasureNotSmaller::notes() const
{
    return {
        IssueNote { NoteKind::t_note, fmt::format("not shown: {}", shown) },
        IssueNote { NoteKind::t_help, "a branch whose condition makes the measure smaller, or an `assert` that it is" },
    };
}

ISSUE_MESSAGE_FNC(CircularLawApplication)
{
    return fmt::format("The proof of '{}' applies '{}', whose own proof rests on '{}'.", law_name, applied, law_name);
}

ISSUE_MESSAGE_FNC(LawBlockedBy)
{
    return fmt::format("The proof of '{}' applies '{}', which is not proven.", law_name, applied);
}

ISSUE_MESSAGE_FNC(LawPremiseNotShown)
{
    return fmt::format("'{}' is applied here, and its premise {} is not known to hold.", applied, premise);
}

ISSUE_MESSAGE_FNC(ProofStepNotShown)
{
    return fmt::format("This does not follow from what is known here: {}", goal);
}

ISSUE_MESSAGE_FNC(ProofMatchesNoLaw)
{
    return fmt::format(
        "'{}' declares no interface that states a law called '{}', so there is nothing for this proof to prove.",
        type_name, law_name
    );
}

ISSUE_MESSAGE_FNC(ProofParametersDiffer)
{
    return fmt::format("The proof of '{}' has to take the law's own parameters: ({}).", law_name, wanted);
}

ISSUE_MESSAGE_FNC(LawOutsideDeclarationScope)
{
    return fmt::format(
        "The law '{}' cannot be declared inside a body or a block - it states a fact about the program, "
        "so it belongs at file or namespace scope.",
        law_name
    );
}

ISSUE_MESSAGE_FNC(DuplicateTestName)
{
    return fmt::format("This file already declares a test called '{}'.", test_name);
}

std::vector<AST::IssueNote> AST::Issue::DuplicateTestName::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "a test's name has to be unique within its own file and nowhere wider, so another file of this "
        "module may well have one of the same name" } };
}

ISSUE_MESSAGE_FNC(TopLevelCodeOutsideEntry)
{
    return fmt::format(
        "'{}' declares targets, so '{}' is shared by all of them and the code at its top level would "
        "never run. Only a target's entry file becomes a program.",
        module_name, file_name
    );
}

std::vector<AST::IssueNote> AST::Issue::TopLevelCodeOutsideEntry::notes() const
{
    return { IssueNote { NoteKind::t_help,
        "move it into the entry file of the target it belongs to, or into a function this one calls. "
        "Declarations are what a shared file is for, and every target already sees all of them" } };
}

ISSUE_MESSAGE_FNC(PrivateMember)
{
    return fmt::format(
        "'${}' is private to '{}' and cannot be reached from here. Its type keeps an invariant that "
        "depends on nothing outside it writing that field - go through a method of '{}' instead.",
        member_name, type_name, type_name
    );
}

ISSUE_MESSAGE_FNC(PrivateMethod)
{
    return fmt::format(
        "'{}' is private to '{}' and cannot be called from here. Only that type's own bodies reach it - "
        "if it is part of what '{}' offers, drop the 'private'.",
        member_name, type_name, type_name
    );
}

ISSUE_MESSAGE_FNC(InaccessibleDeclaration)
{
    return _message;
}

std::vector<AST::IssueLabel> AST::Issue::InaccessibleDeclaration::labels() const
{
    if (!declaration_token.has_value()) {
        return {};
    }

    return label_outside_primary(code_ref, declaration_token.value(), "declared here");
}

ISSUE_MESSAGE_FNC(ConflictingAccess)
{
    return _message;
}

std::vector<AST::IssueLabel> AST::Issue::ConflictingAccess::labels() const
{
    return label_outside_primary(code_ref, other_argument_token, "the other access is here");
}

std::vector<AST::IssueNote> AST::Issue::ConflictingAccess::notes() const
{
    if (remedy.empty()) {
        return {};
    }

    return { IssueNote { NoteKind::t_help, remedy } };
}

namespace
{
    std::vector<AST::IssueNote> help_if(const std::string &remedy)
    {
        if (remedy.empty()) {
            return {};
        }

        return { AST::IssueNote { AST::NoteKind::t_help, remedy } };
    }

    std::vector<AST::IssueNote> note_if(const std::string &text)
    {
        if (text.empty()) {
            return {};
        }

        return { AST::IssueNote { AST::NoteKind::t_note, text } };
    }
};

ISSUE_MESSAGE_FNC(AddressOfTemporary) { return _message; }

ISSUE_MESSAGE_FNC(TemporaryMember) { return _message; }
std::vector<AST::IssueNote> AST::Issue::TemporaryMember::notes() const { return help_if(remedy); }

ISSUE_MESSAGE_FNC(ReadsItself)
{
    return fmt::format("'{}' is declared here, and its initializer reads it before it holds anything.", variable_name);
}

std::vector<AST::IssueNote> AST::Issue::ReadsItself::notes() const { return help_if(remedy); }

ISSUE_MESSAGE_FNC(AssignToNonPlace) { return _message; }
ISSUE_MESSAGE_FNC(UseAfterMove) { return _message; }
ISSUE_MESSAGE_FNC(ConditionalMove) { return _message; }
ISSUE_MESSAGE_FNC(PartialMove) { return _message; }
std::vector<AST::IssueNote> AST::Issue::PartialMove::notes() const { return help_if(remedy); }
ISSUE_MESSAGE_FNC(LostOperand) { return _message; }
ISSUE_MESSAGE_FNC(MoveOfTemporary) { return _message; }
ISSUE_MESSAGE_FNC(MoveRequired) { return _message; }

ISSUE_MESSAGE_FNC(CannotCopy) { return _message; }
std::vector<AST::IssueNote> AST::Issue::CannotCopy::notes() const { return help_if(remedy); }

ISSUE_MESSAGE_FNC(NotIterable) { return _message; }
ISSUE_MESSAGE_FNC(ForeachBinding) { return _message; }
ISSUE_MESSAGE_FNC(ForeachKey) { return _message; }
ISSUE_MESSAGE_FNC(ForeachConstBorrow) { return _message; }

ISSUE_MESSAGE_FNC(BodylessFunction) { return _message; }
ISSUE_MESSAGE_FNC(ExternHasBody) { return _message; }
ISSUE_MESSAGE_FNC(ExternGeneric) { return _message; }
ISSUE_MESSAGE_FNC(DestructorHasParameters) { return _message; }
ISSUE_MESSAGE_FNC(DestructorHasReturnType) { return _message; }
ISSUE_MESSAGE_FNC(DuplicateDestructor) { return _message; }
ISSUE_MESSAGE_FNC(InvalidImplicitConversion) { return _message; }

ISSUE_MESSAGE_FNC(DuplicateImplicitConversion)
{
    return fmt::format("'{}' already converts from '{}'", target_type, source_type);
}

std::vector<AST::IssueLabel> AST::Issue::DuplicateImplicitConversion::labels() const
{
    return label_outside_primary(code_ref, first_declaration, "first conversion");
}

std::vector<AST::IssueNote> AST::Issue::DuplicateImplicitConversion::notes() const
{
    return { IssueNote { NoteKind::t_note, "a pair has one conversion" } };
}
ISSUE_MESSAGE_FNC(InvalidAttributeValue) { return _message; }

ISSUE_MESSAGE_FNC(UnknownAttribute) { return _message; }

std::vector<AST::IssueNote> AST::Issue::UnknownAttribute::notes() const
{
    if (written_name != "core" && written_name != "builtin" && written_name != "intrinsic") {
        return {};
    }

    return { IssueNote { NoteKind::t_note, fmt::format(
        "'{}' belongs to the standard library, spelled 'echoc::{}'; a program cannot write it.",
        written_name, written_name
    ) } };
}

ISSUE_MESSAGE_FNC(ManifestAttributeInSource) { return _message; }
ISSUE_MESSAGE_FNC(MisplacedAttribute) { return _message; }

ISSUE_MESSAGE_FNC(ViewOutlivesStorage)
{
    return fmt::format("A value may outlive the storage it names: {}.", what);
}

ISSUE_MESSAGE_FNC(DanglingView)
{
    return fmt::format("Dangling borrow: {}.", what);
}

std::vector<AST::IssueNote> AST::Issue::DanglingView::notes() const
{
    if (is_temporary) {
        return { IssueNote { NoteKind::t_help,
            "keep the value in a variable that lives as long as the borrow, or copy what the borrow names" } };
    }

    return { IssueNote { NoteKind::t_help,
        "copy what the borrow names, or declare the value where it outlives the borrow" } };
}

ISSUE_MESSAGE_FNC(DeprecatedUse)
{
    if (replacement.empty()) {
        return fmt::format("'{}' is deprecated.", function_name);
    }

    return fmt::format("'{}' is deprecated. Write '{}'.", function_name, replacement);
}

ISSUE_MESSAGE_FNC(UnknownManifestAttribute) { return _message; }
ISSUE_MESSAGE_FNC(ReservedAttributeNamespace) { return _message; }
ISSUE_MESSAGE_FNC(ReservedAxiom) { return _message; }
ISSUE_MESSAGE_FNC(InvalidModelAxiom) { return _message; }
ISSUE_MESSAGE_FNC(RepeatedManifestAttribute) { return _message; }
ISSUE_MESSAGE_FNC(MissingModuleAttribute) { return _message; }
ISSUE_MESSAGE_FNC(UnusableModuleName) { return _message; }
ISSUE_MESSAGE_FNC(InvalidManifestScope) { return _message; }
ISSUE_MESSAGE_FNC(EmptySourcePattern) { return _message; }
ISSUE_MESSAGE_FNC(UnresolvableDependency) { return _message; }

ISSUE_MESSAGE_FNC(PackageNotVendored) { return _message; }

std::vector<AST::IssueNote> AST::Issue::PackageNotVendored::notes() const
{
    std::vector<IssueNote> out = { IssueNote { NoteKind::t_note, "run `epm install`" } };

    if (on_path_dependency) {
        out.push_back(IssueNote { NoteKind::t_note,
            "this #[requires:] is on a path dependency; `epm install` at the program vendors it" });
    }

    return out;
}

ISSUE_MESSAGE_FNC(DuplicateModuleName) { return _message; }
ISSUE_MESSAGE_FNC(ModuleDependencyCycle) { return _message; }
ISSUE_MESSAGE_FNC(NoSuchManifest) { return _message; }
ISSUE_MESSAGE_FNC(UnusableTargetName) { return _message; }
ISSUE_MESSAGE_FNC(TargetEntryNotASource) { return _message; }
ISSUE_MESSAGE_FNC(UnresolvableHookTool) { return _message; }

ISSUE_MESSAGE_FNC(HookToolBuildFailed) { return _message; }
std::vector<AST::IssueNote> AST::Issue::HookToolBuildFailed::notes() const { return note_if(output); }

ISSUE_MESSAGE_FNC(HookFailed) { return _message; }
std::vector<AST::IssueNote> AST::Issue::HookFailed::notes() const { return note_if(output); }

ISSUE_MESSAGE_FNC(UntokenizableManifest) { return _message; }
