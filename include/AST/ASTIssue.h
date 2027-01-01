#ifndef ASTISSUE_H
#define ASTISSUE_H

#pragma once

#include "AST/ASTCodeRef.h"
#include "AST/ASTDeclarationOrigin.h"

#include <optional>
#include <vector>

// **the class name is the diagnostic code.** a code has to be stable, unique and spelled once, and the
// C++ name already is all three - so it is taken rather than invented, and there is no registry to keep in
// step with the classes. `AST::Issue::GenericError` overrides it back to nothing, because "unclassified"
// is what that kind means and a tool must not be told otherwise
#define ISSUE_CODE_OF(className) \
    std::optional<std::string> code() const override { return std::string(#className); }

// the trailing `...` is where a kind declares the optional extras it answers - a `labels()` or a
// `notes()` override, spelled as it would be in the class body. Empty for almost every kind, which is the
// point: the two that carry a second location say so in one line instead of leaving the macro behind
#define MAKE_ISSUE_DEF1(className, severity, arg1Type, arg1Name, ...) \
class className : public IssueRecord { \
public: \
    arg1Type arg1Name; \
    className(const CodeRef &code_ref, arg1Type arg1Name) : IssueRecord(severity, code_ref), arg1Name(arg1Name) {}; \
    ~className() {}; \
    ISSUE_CODE_OF(className) \
    std::string message() const override; \
    __VA_ARGS__ \
};

#define MAKE_ISSUE_DEF2(className, severity, arg1Type, arg1Name, arg2Type, arg2Name, ...) \
class className : public IssueRecord { \
public: \
    arg1Type arg1Name; \
    arg2Type arg2Name; \
    className(const CodeRef &code_ref, arg1Type arg1Name, arg2Type arg2Name) : IssueRecord(severity, code_ref), arg1Name(arg1Name), arg2Name(arg2Name) {}; \
    ~className() {}; \
    ISSUE_CODE_OF(className) \
    std::string message() const override; \
    __VA_ARGS__ \
};

#define MAKE_ISSUE_DEF3(className, severity, arg1Type, arg1Name, arg2Type, arg2Name, arg3Type, arg3Name, ...) \
class className : public IssueRecord { \
public: \
    arg1Type arg1Name; \
    arg2Type arg2Name; \
    arg3Type arg3Name; \
    className(const CodeRef &code_ref, arg1Type arg1Name, arg2Type arg2Name, arg3Type arg3Name) : IssueRecord(severity, code_ref), arg1Name(arg1Name), arg2Name(arg2Name), arg3Name(arg3Name) {}; \
    ~className() {}; \
    ISSUE_CODE_OF(className) \
    std::string message() const override; \
    __VA_ARGS__ \
};

#define MAKE_ISSUE_DEF4(className, severity, arg1Type, arg1Name, arg2Type, arg2Name, arg3Type, arg3Name, arg4Type, arg4Name, ...) \
class className : public IssueRecord { \
public: \
    arg1Type arg1Name; \
    arg2Type arg2Name; \
    arg3Type arg3Name; \
    arg4Type arg4Name; \
    className(const CodeRef &code_ref, arg1Type arg1Name, arg2Type arg2Name, arg3Type arg3Name, arg4Type arg4Name) : IssueRecord(severity, code_ref), arg1Name(arg1Name), arg2Name(arg2Name), arg3Name(arg3Name), arg4Name(arg4Name) {}; \
    ~className() {}; \
    ISSUE_CODE_OF(className) \
    std::string message() const override; \
    __VA_ARGS__ \
};

// the same shape with no code, for a kind whose name is not a classification. **Not a variant of
// MAKE_ISSUE_DEF1 with a flag**: the whole difference is that this one has nothing to tell a tool, and a
// parameter reading `false` at three sites hides that behind punctuation
#define MAKE_UNCODED_ISSUE_DEF(className, severity) \
class className : public IssueRecord { \
public: \
    const std::string _message; \
    className(const CodeRef &code_ref, const std::string _message) : IssueRecord(severity, code_ref), _message(_message) {}; \
    ~className() {}; \
    std::string message() const override; \
};


namespace AST
{
    class Collector;
    class VarDeclNode;
    enum class ValueTypePrimitive;
    class ValueType;

    enum class IssueSeverity
    {
        Error,
        Warning,
        Info
    };

    // a line under the message, after the source frame. `t_help` is a remedy the reader can act on,
    // `t_note` is a fact that explains the refusal - the split every diagnostic renderer since gcc has
    // made, and the one an editor uses to decide what to offer as a fix
    enum class NoteKind
    {
        t_note,
        t_help
    };

    struct IssueNote
    {
        NoteKind kind;
        std::string message;
    };

    // a *second* place the reader has to look at - the previous declaration, the other candidate, the
    // borrow that is still live. carried as a token slice rather than a CodeRef because the sites that
    // have one to give are holding a token: the token names its file, which is a question the issue
    // has no business answering
    struct IssueLabel
    {
        TokenSlice span;
        std::string message;
    };

    // **a label is a *second place to look at*, and a span on a line the primary frame already draws is
    // not one** - the renderer gives every label a frame of its own, so it would come out as the same
    // source line printed twice. `$a->extend($a)` and a declaration refused from the line below it are
    // both exactly that case.
    //
    // one function rather than the rule spelled in each `labels()` override, the answer being about the
    // renderer's one-frame-per-label behaviour and not about any one kind
    std::vector<IssueLabel> label_outside_primary(
        const CodeRef &code_ref,
        const TokenReference &at,
        std::string message
    );

    std::vector<IssueLabel> label_outside_primary(
        const CodeRef &code_ref,
        const TokenSpan &at,
        std::string message
    );

    class IssueRecord
    {
    public:

        const IssueSeverity severity;
        const CodeRef code_ref;

        IssueRecord(IssueSeverity severity, const CodeRef &code_ref) :
            severity(severity),
            code_ref(code_ref)
        {}
        virtual ~IssueRecord() {};

        const std::string severity_string() const
        {
            switch (severity) {
            case IssueSeverity::Error:
                return "Error";
            case IssueSeverity::Warning:
                return "Warning";
            case IssueSeverity::Info:
                return "Info";
            default:
                return "Unknown";
            }
        }

        bool is_critical() const {
            return severity == IssueSeverity::Error;
        }

        virtual std::string message() const = 0;

        // **the four renderable extras, all optional.** a kind that overrides none of them renders exactly
        // as it always did - a message and a frame - which is why 148 GenericError sites needed no edit to
        // move onto the new renderer. They exist so that the information a kind already holds stops being
        // formatted into English: a second location becomes a label instead of "on line 4 column 3", and a
        // remedy becomes a `help` line instead of a third sentence.
        //
        // defaulted here rather than pure, deliberately: a diagnostic that says only what is wrong is a
        // complete diagnostic, and forcing every kind to answer would get 148 empty overrides
        virtual std::optional<std::string> code() const { return std::nullopt; }

        // the few words that go beside the underline, in the frame. Short - it shares a line with the
        // source - where `message()` is the sentence above it
        virtual std::string primary_label() const { return {}; }

        virtual std::vector<IssueNote> notes() const { return {}; }
        virtual std::vector<IssueLabel> labels() const { return {}; }
    };

    namespace Issue
    {
        // **the three that carry no code**, because their name is not a classification: 148 of the ~203
        // reporting sites raise a GenericError, and telling an editor that they are all one diagnostic
        // kind would be a fact it would act on. Absent says the true thing - this one has not been
        // classified yet
        MAKE_UNCODED_ISSUE_DEF(GenericError, IssueSeverity::Error);
        MAKE_UNCODED_ISSUE_DEF(GenericWarning, IssueSeverity::Warning);
        MAKE_UNCODED_ISSUE_DEF(GenericInfo, IssueSeverity::Info);

        MAKE_ISSUE_DEF2(UnexpectedToken, IssueSeverity::Error, Token::Type, expected, Token::Type, actual, std::string primary_label() const override;);
        MAKE_ISSUE_DEF1(VariableRedeclaration, IssueSeverity::Error, const VarDeclNode *, previous_declaration, std::vector<IssueLabel> labels() const override;);
        // a second declaration of a type name that is already declared in this namespace. carries a
        // name and the previous declaration's token rather than a TypeDeclNode *, so a `class` or
        // an `enum` can reuse the kind unchanged - hence the type-neutral name
        MAKE_ISSUE_DEF2(TypeRedeclaration, IssueSeverity::Error, const std::string, type_name, const TokenReference, previous_declaration_token, std::vector<IssueLabel> labels() const override;);
        MAKE_ISSUE_DEF1(UnknownVariable, IssueSeverity::Error, const std::string, variable_name);
        MAKE_ISSUE_DEF1(UnknownFunction, IssueSeverity::Error, const std::string, function_name);
        MAKE_ISSUE_DEF1(CannotEmbed, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(CannotCollectAttribute, IssueSeverity::Error, const std::string, _message);
        // a bare identifier in an operand position that names no constant. its own kind rather than a
        // GenericError because it is one of the two things a reader could have meant, and the message has to
        // offer the other: a value carries a `$`, so a missing one lands here rather than at UnknownVariable
        MAKE_ISSUE_DEF1(UnknownConstant, IssueSeverity::Error, const std::string, constant_name);

        // `{twice($n)}` or `{LIMIT}` in a `"` string. a hole opens only on `{$`, so these used to
        // print as source text with no diagnostic - which is how every sampler hashed the same key.
        // the snippet is the `{...}` that looked like a hole; the help is the bind, never `{$LIMIT}`
        MAKE_ISSUE_DEF1(InterpolationWithoutDollar, IssueSeverity::Error, const std::string, snippet, std::vector<IssueNote> notes() const override;);

        MAKE_ISSUE_DEF1(UnknownUse, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(DuplicateUse, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(AmbiguousUse, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(InvalidUse, IssueSeverity::Error, const std::string, _message);
        // MAKE_ISSUE_DEF2(ValueTypeConflict, IssueSeverity::Error, const ValueType *, expected, ValueType *, actual);

        MAKE_ISSUE_DEF1(LossOfPrecision, IssueSeverity::Warning, const std::string, _message);
        MAKE_ISSUE_DEF1(InvalidTypeConversion, IssueSeverity::Error, const std::string, _message);
        // writing to storage the type says is read-only. not a conversion - the types match, the
        // permission does not - so it does not belong under InvalidTypeConversion
        MAKE_ISSUE_DEF1(ConstViolation, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(IntegerOverflow, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(IntegerUnderflow, IssueSeverity::Error, const std::string, _message);

        // semantic analysis diagnostics (recorded by the type-check pass, never thrown)
        // `in_default_of` names the interface when reached through a default's `$this`, else empty
        MAKE_ISSUE_DEF3(UnknownMember, IssueSeverity::Error, const std::string, member_name, const std::string, type_name, const std::string, in_default_of, std::vector<IssueNote> notes() const override;);
        // the same shape as UnknownMember on purpose: "no such member" and "no such static" are one
        // kind of mistake on two axes, and a reader who wrote the wrong one of `->` and `::` needs the
        // two messages to look alike enough to see which they got
        MAKE_ISSUE_DEF2(UnknownStaticFunction, IssueSeverity::Error, const std::string, function_name, const std::string, type_name, std::vector<IssueNote> notes() const override;);
        // `T(...)` after substitution named a type that has no constructors - a primitive, an
        // interface, or a type whose implicit constructor was refused (a private field without a
        // default) and that wrote none of its own. its own kind because UnknownFunction would name
        // the type-parameter token (`T`)
        // rather than the type it became, and the remedy is not "declare a function of that name"
        MAKE_ISSUE_DEF1(CannotConstructType, IssueSeverity::Error, const std::string, type_name, std::vector<IssueNote> notes() const override;);
        MAKE_ISSUE_DEF1(ArgumentTypeMismatch, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(UnresolvedTypeParameter, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(UnsatisfiedTypeConstraint, IssueSeverity::Error, const std::string, _message);

        // a declared `: SomeInterface` whose requirements the type does not answer. its own kind rather
        // than a GenericError because it is the one diagnostic that makes a *declared* conformance mean
        // anything - every use site trusts the claim without re-deriving it, so this is where the claim
        // is paid for
        MAKE_ISSUE_DEF1(UnmetInterfaceRequirement, IssueSeverity::Error, const std::string, _message);

        // two conformances offer a default of one name the type does not declare
        MAKE_ISSUE_DEF1(AmbiguousDefault, IssueSeverity::Error, const std::string, _message);

        // overload resolution. a name that is not declared at all stays UnknownFunction - these
        // three are the cases where candidates exist but none or several of them answer the call
        MAKE_ISSUE_DEF1(DuplicateFunctionSignature, IssueSeverity::Error, const std::string, _message);

        // an operator over another module's type, for operands that type's own operator already takes. the
        // closer one is chosen, inside that module's bodies too
        MAKE_ISSUE_DEF4(OperatorTakenOver, IssueSeverity::Error, const std::string, taking, const std::string, own, const std::string, module_name, const bool, is_bracket, std::vector<IssueNote> notes() const override;);

        // two `#[export]`s of one name in the bundle. its own kind rather than a GenericError
        // because the first site is a *label*: the sentence says the name is taken, and the
        // collector's dedup key is that sentence - so a second location folded into the English
        // would make two clashes at one line read as one
        MAKE_ISSUE_DEF2(DuplicateExportName, IssueSeverity::Error, const std::string, export_name, const TokenReference, first_declaration, std::vector<IssueLabel> labels() const override;);
        // defaulted note so bind failures stay one-argument; CallResolver fills the help line
        class NoMatchingOverload : public IssueRecord {
        public:
            const std::string _message;
            const std::string reach_note;

            NoMatchingOverload(
                const CodeRef &code_ref,
                const std::string _message,
                const std::string reach_note = {}
            ) :
                IssueRecord(IssueSeverity::Error, code_ref), _message(_message), reach_note(reach_note)
            {};
            ~NoMatchingOverload() {};
            ISSUE_CODE_OF(NoMatchingOverload)
            std::string message() const override;
            std::vector<IssueNote> notes() const override;
        };
        MAKE_ISSUE_DEF1(AmbiguousCall, IssueSeverity::Error, const std::string, _message);

        // named / labelled arguments. their own kinds rather than NoMatchingOverload's second
        // reading: a name the callee does not have, a label the callee required, and a hole the
        // callee still owes are three different mistakes, and an issue's message is part of the
        // collector's dedup key
        MAKE_ISSUE_DEF1(PositionalAfterNamed, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(UnknownArgumentName, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(DuplicateArgumentName, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(MissingArgumentLabel, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(MissingArgument, IssueSeverity::Error, const std::string, _message);
        // a parameter's default that calls back into the same default, so filling it in never ends
        MAKE_ISSUE_DEF1(DefaultNeedsItself, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(NamedArgumentNotCallable, IssueSeverity::Error, const std::string, _message);

        // a private property is omitted from the implicit constructor, so it must already have a
        // value or the type must declare a constructor that assigns it
        MAKE_ISSUE_DEF1(PrivatePropertyNeedsInitializer, IssueSeverity::Error, const std::string, _message);

        MAKE_ISSUE_DEF1(DuplicateInit, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(InitHasParameterList, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(InitHasReturnType, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(InitAssignsOnSomePaths, IssueSeverity::Error, const std::string, _message);
        // storage whose zeroes are no value of its type, read before anything was written there
        MAKE_ISSUE_DEF1(NoValueToStartWith, IssueSeverity::Error, const std::string, _message);

        // `$s = $s * 3;` with no `$s` above it declares one, and `int64 $s = $s * 3;` reads what it is filling
        MAKE_ISSUE_DEF2(ReadsItself, IssueSeverity::Error, const std::string, variable_name, const std::string, remedy, std::vector<IssueNote> notes() const override;);

        MAKE_ISSUE_DEF1(ConstructionLeavesFieldUnassigned, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(InitReadsUnassignedField, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(DerivedFieldHasDefault, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(DuplicateParameterLabel, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ParameterNeedsType, IssueSeverity::Error, const std::string, _message);

        // a visibility word on a constructor parameter declares a property of the type.
        // each refusal is its own kind because the remedy is a different drop
        MAKE_ISSUE_DEF1(PromotedParameterNotOnConstructor, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF2(DuplicatePromotedProperty, IssueSeverity::Error, const std::string, _message, const TokenReference, first_declaration, std::vector<IssueLabel> labels() const override;);
        MAKE_ISSUE_DEF1(CopyConstructorCannotPromote, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(PromotedParameterCannotBeStatic, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(PromotedParameterCannotCarryAccess, IssueSeverity::Error, const std::string, _message);

        // two `test` blocks of one name in one file. its own kind rather than DuplicateFunctionSignature's
        // second reading, because a test is in no overload set: that message talks about a signature and a
        // candidate, and here there is neither - only a name that has to be unique somewhere, and the
        // *somewhere* is the file rather than the module, which is the half worth saying
        MAKE_ISSUE_DEF1(DuplicateTestName, IssueSeverity::Error, const std::string, test_name, std::vector<IssueNote> notes() const override;);

        // an `axiom` where nothing may be assumed. AST::axiom_refusal is the sentence
        MAKE_ISSUE_DEF2(InvalidAxiom, IssueSeverity::Error, const std::string, law_name, const std::string, reason);

        // an `axiom` in a module that may not state one, or one that names no container and model
        MAKE_ISSUE_DEF1(ReservedAxiom, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(InvalidModelAxiom, IssueSeverity::Error, const std::string, _message);

        // a law's name is its identity, so parameter types do not make an overload of it
        MAKE_ISSUE_DEF2(DuplicateLawName, IssueSeverity::Error, const std::string, law_name, const TokenReference, first_declaration, std::vector<IssueLabel> labels() const override;);

        // `law name<T>(...)`: a template body is unresolved, so there is nothing to check a proof against
        MAKE_ISSUE_DEF1(LawTypeParameters, IssueSeverity::Error, const std::string, law_name, std::vector<IssueNote> notes() const override;);

        // an integer is accepted where a `bool` is returned, and a claim is a planted return
        MAKE_ISSUE_DEF2(LawClaimNotBool, IssueSeverity::Error, const std::string, part, const std::string, written_type);

        // the law reaches code outside the provable fragment. `at` is what it reached
        MAKE_ISSUE_DEF3(LawReachesUnprovable, IssueSeverity::Error, const std::string, law_name, const std::string, reached, const TokenReference, at, std::vector<IssueLabel> labels() const override;);

        // an operation defined only for some operands (`/`, `%`, a shift, a call that stops the
        // program) that the law's premises do not keep defined. `at` is the operation
        MAKE_ISSUE_DEF3(LawOperationNotShownDefined, IssueSeverity::Error, const std::string, law_name, const std::string, what, const TokenReference, at, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // the same inside a loop with invariants, where a round knows nothing else
        MAKE_ISSUE_DEF3(LawOperationNotShownInLoop, IssueSeverity::Error, const std::string, law_name, const std::string, what, const TokenReference, at, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // a `law::invariant` that the values its loop starts from are not shown to satisfy. `stated` is what
        // it states; `in_a_round` where the loop starts in a round of another, which knows only that one's invariants
        MAKE_ISSUE_DEF4(LawInvariantNotShownAtStart, IssueSeverity::Error, const std::string, law_name, const std::string, function, const TokenSpan, stated, const bool, in_a_round, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // a `law::invariant` that a round may break. `example` is where a round starts that holds it before
        // and not after, empty when the search found none it could name
        MAKE_ISSUE_DEF4(LawInvariantNotKept, IssueSeverity::Error, const std::string, law_name, const std::string, function, const TokenSpan, stated, const std::string, example, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // a `law::invariant` of a loop with several that no round was shown to keep, from it and the ones
        // above it, which were shown first. `stated` is what it states, `first` whether it is the first
        MAKE_ISSUE_DEF4(LawInvariantStageNotShown, IssueSeverity::Error, const std::string, law_name, const std::string, function, const TokenSpan, stated, const bool, first, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // a loop with invariants whose rounds are not shown defined, with nothing found that breaks one.
        // `at` is the loop
        MAKE_ISSUE_DEF3(LawLoopRoundNotShown, IssueSeverity::Error, const std::string, law_name, const std::string, function, const TokenReference, at, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // a value of every variable for which the claim is false
        MAKE_ISSUE_DEF2(LawRefuted, IssueSeverity::Error, const std::string, law_name, const std::string, counterexample, std::vector<IssueNote> notes() const override;);

        // a counterexample the search found and the kernel's evaluator did not confirm
        MAKE_ISSUE_DEF2(LawRefutationUnconfirmed, IssueSeverity::Error, const std::string, law_name, const std::string, counterexample, std::vector<IssueNote> notes() const override;);

        // neither shown nor refuted. `goal` is where the search stopped, `advice` what to try
        MAKE_ISSUE_DEF3(LawNotProven, IssueSeverity::Error, const std::string, law_name, const std::string, goal, const std::string, advice, std::vector<IssueNote> notes() const override;);

        // the search found a proof the kernel did not accept, or none it could write down: `proven`
        // comes from the kernel alone
        // `reason` the first step the checker refused of the certificate the search built, empty when it built none
        MAKE_ISSUE_DEF2(LawNotCertified, IssueSeverity::Error, const std::string, law_name, const std::string, reason, std::vector<IssueNote> notes() const override;);

        // a constructor, or a method that changes its receiver, not shown to keep its type's invariant.
        // `producer` as a reader names it, `goal` where the search stopped
        MAKE_ISSUE_DEF4(InvariantNotEstablished, IssueSeverity::Error, const std::string, producer, const std::string, type_name, const std::string, invariant, const std::string, goal, std::vector<IssueNote> notes() const override;);

        // the same where values were found at which it breaks it, `counterexample` empty for the zero value
        MAKE_ISSUE_DEF4(InvariantBroken, IssueSeverity::Error, const std::string, producer, const std::string, type_name, const std::string, invariant, const std::string, counterexample, std::vector<IssueNote> notes() const override;);

        // a producer the fragment cannot read, so every law handed a value of its type rests on nothing
        MAKE_ISSUE_DEF4(InvariantObligationUnchecked, IssueSeverity::Error, const std::string, producer, const std::string, type_name, const std::string, invariant, const std::string, reason, std::vector<IssueNote> notes() const override;);

        // a law shown only where its parameters keep their types' invariants, one of which is not
        // established. `producer` names the first one that does not
        MAKE_ISSUE_DEF4(LawRestsOnInvariant, IssueSeverity::Error, const std::string, law_name, const std::string, type_name, const std::string, invariant, const std::string, producer, std::vector<IssueNote> notes() const override;);

        // proven of arguments that are storage of their own, and called with two that may be one
        MAKE_ISSUE_DEF3(LawArgumentsOverlap, IssueSeverity::Error, const std::string, law_name, const std::string, function, const TokenReference, call, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // a law read with every allocation reached through its owner, and a program that keeps a borrow into
        // one past its move. `rests` is what the law needs, `holder` what still names it. AST::KeptBorrows
        MAKE_ISSUE_DEF4(LawBorrowKeptPastMove, IssueSeverity::Error, const std::string, rests, const std::string, holder, const bool, left_by_method, const TokenReference, moved, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // a field of a type with an invariant written other than through `$this` of the type's own member
        // a struct's invariant read through storage somebody else owns. AST::invariant_borrow finds it
        MAKE_ISSUE_DEF3(InvariantOverBorrow, IssueSeverity::Error, const std::string, law_name, const std::string, field, const std::string, type_name, std::vector<IssueNote> notes() const override;);
        MAKE_ISSUE_DEF1(InvariantFieldWrite, IssueSeverity::Error, const std::string, sentence, std::vector<IssueNote> notes() const override;);

        // a value whose storage keeps a promise lent to C as an address it may write through
        MAKE_ISSUE_DEF1(UnsafeExternWrite, IssueSeverity::Error, const std::string, type_name, std::vector<IssueNote> notes() const override;);

        // an `unsafe function` called, or its address taken, outside `unsafe`
        MAKE_ISSUE_DEF2(UnsafeCall, IssueSeverity::Error, const std::string, function, const bool, is_reference, std::vector<IssueNote> notes() const override;);

        // `unsafe` on a function the compiler or an interface's caller calls, where nobody could write the block
        MAKE_ISSUE_DEF2(MisplacedUnsafe, IssueSeverity::Error, const std::string, function, const std::string, reason);

        // a type with an invariant handed to a `plain` parameter, whose function may make one of any bytes
        MAKE_ISSUE_DEF3(InvariantOfAnyBytes, IssueSeverity::Error, const std::string, function, const std::string, type_name, const std::string, law_name, std::vector<IssueNote> notes() const override;);

        // a field of a standard library container written from outside it and outside `unsafe`: its
        // length and storage are kept consistent by its own code alone
        MAKE_ISSUE_DEF2(ContainerFieldWrite, IssueSeverity::Error, const std::string, field, const std::string, type_name, std::vector<IssueNote> notes() const override;);

        // the same container built from its fields by the field-wise constructor, which keeps nothing
        MAKE_ISSUE_DEF1(ContainerBuiltFromFields, IssueSeverity::Error, const std::string, type_name, std::vector<IssueNote> notes() const override;);

        // an inherited law the fragment cannot read, which the conformer did not waive
        MAKE_ISSUE_DEF3(LawObligationUnchecked, IssueSeverity::Error, const std::string, type_name, const std::string, law_name, const std::string, reason, std::vector<IssueNote> notes() const override;);

        // a law about every type its parameter stands for, and a type of the program in its range it does
        // not speak for: values shared by copies, or answers that are not functions of their arguments
        MAKE_ISSUE_DEF3(LawGenericTypeOutside, IssueSeverity::Error, const std::string, law_name, const std::string, type_name, const std::string, reason, std::vector<IssueNote> notes() const override;);

        // a waiver of an inherited law the kernel proved anyway. `waived` is the name as the waiver wrote it
        MAKE_ISSUE_DEF2(LawWaiverUnneeded, IssueSeverity::Warning, const std::string, law_name, const std::string, waived, std::vector<IssueNote> notes() const override;);

        // a law the module's lock has no line for. `lock` is the file, `laws.lock` or a width's own
        MAKE_ISSUE_DEF2(LawSpecificationNotApproved, IssueSeverity::Error, const std::string, law_name, const std::string, lock, std::vector<IssueNote> notes() const override;);

        // a law whose specification is not the one the lock approves. `part` is what moved
        MAKE_ISSUE_DEF3(LawSpecificationChanged, IssueSeverity::Error, const std::string, law_name, const std::string, part, const std::string, lock, std::vector<IssueNote> notes() const override;);

        // the lock exists and does not read
        MAKE_ISSUE_DEF2(LawLockUnreadable, IssueSeverity::Error, const std::string, lock, const std::string, reason);

        // two laws of one module whose names agree, so the lock cannot keep a line for each
        MAKE_ISSUE_DEF3(LawLockNameShared, IssueSeverity::Error, const std::string, law_name, const std::string, lock, const TokenReference, first_declaration, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // a law filed under a name that denotes no function
        MAKE_ISSUE_DEF2(UnknownLawTarget, IssueSeverity::Error, const std::string, law_name, const std::string, target);

        // a `verifies` target the law's statement never calls, so the law says nothing about its body
        MAKE_ISSUE_DEF2(LawTargetNotReached, IssueSeverity::Error, const std::string, law_name, const std::string, target, std::vector<IssueNote> notes() const override;);

        // a certificate offered from proofs/ that the kernel refused. `stale` when it was written for
        // what the law checked before a body changed, `reason` the first step the kernel refused
        MAKE_ISSUE_DEF3(LawCertificateRejected, IssueSeverity::Error, const std::string, law_name, bool, stale, const std::string, reason, std::vector<IssueNote> notes() const override;);

        // there is no kernel to ask, so no law can be proven
        MAKE_ISSUE_DEF1(LawCheckerUnavailable, IssueSeverity::Error, const std::string, reason, std::vector<IssueNote> notes() const override;);

        // the checker crashed or went quiet in this law's search: the law is not proven, and the rest of
        // the run was checked again without it. `how` ends a sentence: "crashed (exit 134)"
        MAKE_ISSUE_DEF2(LawCheckerStopped, IssueSeverity::Error, const std::string, law_name, const std::string, how, std::vector<IssueNote> notes() const override;);

        // a law's search spent the steps a search may take before it found a certificate
        MAKE_ISSUE_DEF1(LawSearchSpent, IssueSeverity::Error, const std::string, law_name, std::vector<IssueNote> notes() const override;);

        // the same in a search for a lemma, a totality or a vacuity: `what` names it, and it is left unproven
        MAKE_ISSUE_DEF3(LawStoppedWith, IssueSeverity::Info, const std::string, law_name, const std::vector<std::string>, known, const std::string, goal, std::vector<IssueNote> notes() const override;);
        MAKE_ISSUE_DEF2(LawCheckerStoppedSearch, IssueSeverity::Warning, const std::string, what, const std::string, how, std::vector<IssueNote> notes() const override;);

        // a law whose premises contradict each other holds for no reason worth stating
        MAKE_ISSUE_DEF1(LawPremisesUnsatisfiable, IssueSeverity::Warning, const std::string, law_name);

        // a proof body holds case splits, applied laws, `assert` and locals, and nothing else
        MAKE_ISSUE_DEF1(NotAProofStep, IssueSeverity::Error, const std::string, law_name, std::vector<IssueNote> notes() const override;);

        // an application of a law to itself, in a proof by `law::decreases`, where the measure is not
        // shown smaller. `shown` is what was owed
        MAKE_ISSUE_DEF2(LawMeasureNotSmaller, IssueSeverity::Error, const std::string, law_name, const std::string, shown, std::vector<IssueNote> notes() const override;);

        // a law applied to itself has to be applied to a part of one of its own parameters
        MAKE_ISSUE_DEF1(LawApplicationNotSmaller, IssueSeverity::Error, const std::string, law_name, std::vector<IssueNote> notes() const override;);

        // two laws whose proofs each rest on the other prove nothing
        MAKE_ISSUE_DEF2(CircularLawApplication, IssueSeverity::Error, const std::string, law_name, const std::string, applied);

        // the applied law is not proven itself, so nothing may rest on it
        MAKE_ISSUE_DEF2(LawBlockedBy, IssueSeverity::Error, const std::string, law_name, const std::string, applied);

        // a law is applied where one of its premises is not known to hold
        MAKE_ISSUE_DEF2(LawPremiseNotShown, IssueSeverity::Error, const std::string, applied, const std::string, premise);

        // an `assert` in a proof that does not follow from what is known at that point
        MAKE_ISSUE_DEF1(ProofStepNotShown, IssueSeverity::Error, const std::string, goal);

        // a `proof` in a type body that names no law of an interface the type declares
        MAKE_ISSUE_DEF2(ProofMatchesNoLaw, IssueSeverity::Error, const std::string, law_name, const std::string, type_name);

        // a conformer's proof has to take what the law it proves takes
        MAKE_ISSUE_DEF2(ProofParametersDiffer, IssueSeverity::Error, const std::string, law_name, const std::string, wanted);

        // a law written inside a body or a block
        MAKE_ISSUE_DEF1(LawOutsideDeclarationScope, IssueSeverity::Error, const std::string, law_name);

        // `law::same` outside a law or a proof. AST::law_same_refusal is the sentence
        MAKE_ISSUE_DEF1(LawSameOutsideALaw, IssueSeverity::Error, const std::string, reason);

        // `law::defined` outside a law or a proof. AST::law_defined_refusal is the sentence
        MAKE_ISSUE_DEF1(LawDefinedOutsideALaw, IssueSeverity::Error, const std::string, reason);

        // `law::decreases` outside a proof or a loop's leading steps. AST::law_decreases_refusal is the sentence
        MAKE_ISSUE_DEF1(LawDecreasesOutsideAProof, IssueSeverity::Error, const std::string, reason);

        // `law::invariant` anywhere but a loop's leading steps. AST::law_invariant_refusal is the sentence
        MAKE_ISSUE_DEF1(LawInvariantOutsideALoop, IssueSeverity::Error, const std::string, reason);

        // a `law function` called by code that runs. AST::specification_call_refusal is the sentence
        MAKE_ISSUE_DEF1(SpecificationCalledByProgram, IssueSeverity::Error, const std::string, reason);

        // a `.f(...)` that nothing gave an owner to. its own kind because the remedy is not "fix the
        // name" but "say where this value goes" - a reader shown UnknownFunction here goes looking for
        // a declaration that exists, under a type they were not told to name
        MAKE_ISSUE_DEF1(UnboundShorthandCall, IssueSeverity::Error, const std::string, function_name, std::vector<IssueNote> notes() const override;);

        // an overload set that cannot be chosen between *because* an argument is an unbound shorthand.
        // its own kind rather than AmbiguousCall's second reading, because AmbiguousCall's remedy is
        // "an explicit cast on the argument picks one" - and a shorthand has no type to cast from, so
        // the one thing that message tells the reader to do is the one thing they cannot
        MAKE_ISSUE_DEF1(AmbiguousShorthandCall, IssueSeverity::Error, const std::string, _message, std::vector<IssueNote> notes() const override;);

        // `static` written where no type owns the declaration. its own kind rather than a GenericError
        // because the remedy is structural - the declaration has to move inside a type - and a tool that
        // can offer that wants to know which diagnostic it is looking at
        MAKE_ISSUE_DEF1(StaticOutsideType, IssueSeverity::Error, const std::string, function_name, std::vector<IssueNote> notes() const override;);

        // `const static function`. its own kind because the two modifiers are not redundant, they
        // contradict: `const` qualifies a receiver and a static has none, so neither one is the mistake
        // on its own and a message about either alone would be wrong
        MAKE_ISSUE_DEF1(ConstOnStaticFunction, IssueSeverity::Error, const std::string, function_name, std::vector<IssueNote> notes() const override;);

        // a `T&` formed from a raw address outside an `unsafe` block. its own kind because it is *the*
        // semantic boundary of the type model: a borrow's type is a contract every later access is
        // optimized against, and this is the one place a program can assert that contract over storage
        // the compiler cannot check
        MAKE_ISSUE_DEF1(UnsafePromotion, IssueSeverity::Error, const std::string, borrow_type, std::vector<IssueNote> notes() const override;);

        // ptr<T> <-> extern function<...> outside `unsafe`. its own kind because the promise is
        // a typed callable, not a T& whose later accesses carry a type family. rewording
        // UnsafePromotion would move every promotion golden for a sentence that is a lie here
        MAKE_ISSUE_DEF2(UnsafeFunctionPointerCast, IssueSeverity::Error, const std::string, from_type, const std::string, to_type, std::vector<IssueNote> notes() const override;);

        // ptr<A> as a writable ptr<B> for another B, or a pointee's const dropped, outside `unsafe`: a write through
        // the result reaches storage the type system says is a const table or another type's fields
        MAKE_ISSUE_DEF3(UnsafePointerCast, IssueSeverity::Error, const std::string, from_type, const std::string, to_type, const std::string, reason, std::vector<IssueNote> notes() const override;);

        // `assume<T>` outside `unsafe`. its own kind because the recovery is a promise the type
        // system cannot check, which is a different question from UnsafePromotion's raw-storage
        // borrow. the sentence is the diagnostic; the remedy lives in notes() so the collector's
        // dedup key is the message alone
        MAKE_ISSUE_DEF1(AssumeRequiresUnsafe, IssueSeverity::Error, const std::string, _message, std::vector<IssueNote> notes() const override;);

        // `abi::bind_unchecked` outside `unsafe`. its own kind because the seat
        // is a promise the type system cannot check, the same question
        // AssumeRequiresUnsafe answers for `assume`, and a shared kind would
        // make the json code a lie for one of them
        MAKE_ISSUE_DEF1(BindUncheckedRequiresUnsafe, IssueSeverity::Error, const std::string, _message, std::vector<IssueNote> notes() const override;);

        // top-level code in a file that is no target's entry. its own kind because it is the diagnostic
        // that makes `#[target:]` mean something: a module declaring targets shares every non-entry file
        // between all of them, so code at the root of one would be checked and then emitted into no
        // program at all. That is what a non-entry *module's* file root has always silently got, and a
        // manifest naming its entries is the one place there is enough said to refuse it instead
        MAKE_ISSUE_DEF2(TopLevelCodeOutsideEntry, IssueSeverity::Error, const std::string, module_name, const std::string, file_name, std::vector<IssueNote> notes() const override;);

        // a `private` property reached from outside the type that declared it. its own kind because it
        // is the diagnostic that makes an invariant enforceable rather than merely documented - every
        // aliasing conclusion `mem::buffer<T>` licenses rests on this refusal existing
        MAKE_ISSUE_DEF2(PrivateMember, IssueSeverity::Error, const std::string, member_name, const std::string, type_name);
        // a `Type::$x` naming a static the type does not declare. the mirror of
        // UnknownStaticFunction beside it, and its own kind for the same reason: the search was of
        // a type's static storage and not of any namespace, so neither UnknownVariable nor
        // UnknownMember is describing what was actually looked for
        MAKE_ISSUE_DEF2(UnknownStaticProperty, IssueSeverity::Error, const std::string, property_name, const std::string, type_name, std::vector<IssueNote> notes() const override;);

        // a `private` **method** called from outside the type that declared it. a kind of its own rather
        // than PrivateMember's second reading, for two reasons that are the same reason: the advice
        // differs - "go through a method" is what PrivateMember says, and a method *is* one - and an
        // issue's message is part of the collector's dedup key, so one kind cannot carry two sentences
        MAKE_ISSUE_DEF2(PrivateMethod, IssueSeverity::Error, const std::string, member_name, const std::string, type_name);

        // a declaration named from outside the file or module it is reachable from. one kind for both
        // scopes, the sentence coming from AST::visibility_refusal - which is the rule, so a diagnostic
        // that worded it here would be a second answer to "what does this modifier mean"
        //
        // `declaration_token` is a *label*: the second place to look is where the declaration was written,
        // and the message already says which scope it named. the token names its own file, so a
        // refusal across modules draws the declaration in *its* file rather than the caller's
        //
        // `declared_in` still travels: visibility's module axis reads it, and a token-less origin
        // (a compiler-minted declaration) has no label to draw
        MAKE_ISSUE_DEF3(InaccessibleDeclaration, IssueSeverity::Error, const std::string, _message, const DeclarationOrigin, declared_in, const std::optional<TokenReference>, declaration_token, std::vector<IssueLabel> labels() const override;);

        // two arguments of one call name overlapping storage, and at least one of them is written
        // through. its own kind rather than a GenericError because it is the diagnostic that makes an
        // access effect mean anything - every optimisation the effect eventually licenses rests on
        // this refusal, so it is where the promise is paid for
        //
        // the second argument's token is a *label* and the remedy a *note*: the sentence says what is
        // wrong once, and the collector's dedup key is that sentence - so a second location folded
        // into the English would make two conflicts at one line read as one
        MAKE_ISSUE_DEF3(ConflictingAccess, IssueSeverity::Error, const std::string, _message, const TokenReference, other_argument_token, const std::string, remedy,
            std::vector<IssueLabel> labels() const override;
            std::vector<IssueNote> notes() const override;);

        // -- D1 families -------------------------------------------------------------------------

        // `&` / `:$` / `weak(...)` of something that is not a place
        MAKE_ISSUE_DEF1(AddressOfTemporary, IssueSeverity::Error, const std::string, _message);
        // address or increment of a member of a temporary
        MAKE_ISSUE_DEF2(TemporaryMember, IssueSeverity::Error, const std::string, _message, const std::string, remedy, std::vector<IssueNote> notes() const override;);
        MAKE_ISSUE_DEF1(AssignToNonPlace, IssueSeverity::Error, const std::string, _message);

        MAKE_ISSUE_DEF1(UseAfterMove, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ConditionalMove, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(PartialMove, IssueSeverity::Error, const std::string, _message,
            std::string remedy;
            PartialMove(const CodeRef &code_ref, const std::string &message, const std::string &remedy) : PartialMove(code_ref, message) { this->remedy = remedy; }
            std::vector<IssueNote> notes() const override;
        );
        MAKE_ISSUE_DEF1(LostOperand, IssueSeverity::Error, const std::string, _message);
        // `mv` of a value that is already a temporary - a call result, not a field
        MAKE_ISSUE_DEF1(MoveOfTemporary, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(MoveRequired, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF2(CannotCopy, IssueSeverity::Error, const std::string, _message, const std::string, remedy, std::vector<IssueNote> notes() const override;);

        MAKE_ISSUE_DEF1(NotIterable, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ForeachBinding, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ForeachKey, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ForeachConstBorrow, IssueSeverity::Error, const std::string, _message);

        MAKE_ISSUE_DEF1(BodylessFunction, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ExternHasBody, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ExternGeneric, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(DestructorHasParameters, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(DestructorHasReturnType, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(DuplicateDestructor, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(InvalidImplicitConversion, IssueSeverity::Error, const std::string, _message);

        // a (source, target) pair already has a conversion, in either direction, in the type or
        // in an extension. the first declaration is a label so the sentence stays the dedup key
        MAKE_ISSUE_DEF3(DuplicateImplicitConversion, IssueSeverity::Error, const std::string, target_type, const std::string, source_type, const TokenReference, first_declaration, std::vector<IssueLabel> labels() const override; std::vector<IssueNote> notes() const override;);

        // AttributeReader refusals, from a source `#[...]` or a manifest - one drain
        MAKE_ISSUE_DEF1(InvalidAttributeValue, IssueSeverity::Error, const std::string, _message);

        // a name the compiler does not read, at the name. the sentence is the diagnostic; a bare
        // `core` / `builtin` / `intrinsic` carries a note so the message stays the dedup key
        MAKE_ISSUE_DEF2(UnknownAttribute, IssueSeverity::Error, const std::string, _message, const std::string, written_name, std::vector<IssueNote> notes() const override;);

        // a manifest name written in a source file. its own kind because the recovery is "put it
        // in a module.eco", which is a different sentence from "unknown attribute"
        MAKE_ISSUE_DEF1(ManifestAttributeInSource, IssueSeverity::Error, const std::string, _message);

        // `#[unique]` on a function, `#[export]` on a property
        MAKE_ISSUE_DEF1(MisplacedAttribute, IssueSeverity::Error, const std::string, _message);

        // a call (or `&name`) whose declaration carries `#[deprecated]` or
        // `#[deprecated: "replacement"]`. warning: the program still compiles. empty replacement
        // is the bare form. TypeChecker is the only reporter
        MAKE_ISSUE_DEF2(DeprecatedUse, IssueSeverity::Warning, const std::string, function_name, const std::string, replacement);

        // a view, window, borrow or a value holding one may outlive the storage it names. raised only
        // under `ECO_VIEW_LIFETIMES`, by Compiler::check_view_lifetimes
        MAKE_ISSUE_DEF1(ViewOutlivesStorage, IssueSeverity::Warning, const std::string, what);

        // the same where it is certain: a borrow of a local or a temporary, used after that ended
        MAKE_ISSUE_DEF2(DanglingView, IssueSeverity::Error, const std::string, what, bool, is_temporary, std::vector<IssueNote> notes() const override;);

        // -- M9 manifest -------------------------------------------------------------------------

        MAKE_ISSUE_DEF1(UnknownManifestAttribute, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ReservedAttributeNamespace, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(RepeatedManifestAttribute, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(MissingModuleAttribute, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(UnusableModuleName, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(InvalidManifestScope, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(EmptySourcePattern, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(UnresolvableDependency, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF2(PackageNotVendored, IssueSeverity::Error, const std::string, _message, bool, on_path_dependency, std::vector<IssueNote> notes() const override;);
        MAKE_ISSUE_DEF1(DuplicateModuleName, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(ModuleDependencyCycle, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(NoSuchManifest, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(UnusableTargetName, IssueSeverity::Error, const std::string, _message);
        MAKE_ISSUE_DEF1(TargetEntryNotASource, IssueSeverity::Error, const std::string, _message);

        // `run:` names no tool this module may run. select_public_tool's sentence, on the hook
        MAKE_ISSUE_DEF1(UnresolvableHookTool, IssueSeverity::Error, const std::string, _message);

        // the child `echoc build` of a hook's tool failed. output is a note, so json stays one stream
        MAKE_ISSUE_DEF2(HookToolBuildFailed, IssueSeverity::Error, const std::string, _message, const std::string, output, std::vector<IssueNote> notes() const override;);

        // the hook's tool exited non-zero. json: output as a note. otherwise already streamed
        MAKE_ISSUE_DEF2(HookFailed, IssueSeverity::Error, const std::string, _message, const std::string, output, std::vector<IssueNote> notes() const override;);
        // TokenException from a module.eco. a source file's twin is FrontEndFailure; a manifest reports
        // through the collector
        MAKE_ISSUE_DEF1(UntokenizableManifest, IssueSeverity::Error, const std::string, _message);

    };

    // UnknownMember, with the default-body note when `receiver` is a default's `$this`
    void report_unknown_member(
        Collector &collector,
        const CodeRef &at,
        const std::string &member_name,
        const std::string &type_name,
        const VarDeclNode *receiver = nullptr
    );
};
#endif
