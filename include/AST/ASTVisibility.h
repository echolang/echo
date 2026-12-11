#ifndef ASTVISIBILITY_H
#define ASTVISIBILITY_H

#pragma once

#include "AST/ASTDeclarationOrigin.h"
#include "Token.h"

#include <optional>
#include <string>

namespace AST
{
    class Collector;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class FunctionRegistry;
    class Namespace;
    class Reach;
    struct CodeRef;

    // **the scope a declaration is reachable from**, and the whole of what a visibility modifier says.
    //
    // three levels on a declaration and one ladder: the file it was written in, the module that owns that
    // file, or every module. **the middle one is the default**, and that is the design decision the rest of
    // this follows from - a module's interface is something its author states rather than everything they
    // happened to write, and `public` is the word that states it. `internal` is then the redundant spelling,
    // accepted because a declaration that means it should be able to say so.
    //
    // the fourth value is the *member* axis. it is in the same enum rather than a second one because one
    // field carries both and the parser is what knows which: `private` on a method is `t_owner` and
    // `private` on a free function is `t_file`, told apart by position and nowhere else. held apart, every
    // reader of the flag would have to re-ask "is this a member" to know what it meant
    enum class Visibility
    {
        // `public`. every module. also the level of a *member* that says nothing - a member is reachable
        // exactly where the type that owns it is, and it is the type that carries that answer
        //
        // **the default of the field on every carrier**, so anything the compiler mints for itself - a
        // synthesized deinit, a copy constructor, a field-wise constructor, an instantiation - is reachable
        // from wherever it is referenced without anyone having to remember to say so
        t_public,

        // nothing written on a declaration, or `internal` written out. the module that declared it
        t_module,

        // `private` on a top-level declaration. the file that declared it
        t_file,

        // `private` on a property or a method. the type that declared it
        t_owner,
    };

    // which level a visibility keyword names, before a position narrows it. nothing for a token that is not
    // one, so a caller can ask it of any token
    //
    // deliberately *before* the narrowing: `private` names the file here and the owner type on a member, and
    // the two are told apart by where it was written - which is a question about a position, not a token
    std::optional<Visibility> visibility_of_token(Token::Type type);

    // the level a **top-level declaration** carries. `t_module` when nothing was written, which is the whole
    // of the default
    Visibility declaration_visibility(const std::optional<Visibility> &written);

    // and the level a **member** carries. `t_public` when nothing was written - a member has no restriction
    // of its own and is reached exactly where its type is, which is the type's answer to give. `internal`
    // is `t_module`: this module, and no further, the same rung a top-level declaration already has
    Visibility member_visibility(const std::optional<Visibility> &written);

    // **does `from`'s module reach the module of `origin`?** (AST::Module::reach) and is it not naming
    // what another module's test files declare. no modifier reaches across that, `public` included.
    // the lookups themselves already filter by reach (AST::Reach), so this refuses what was found some
    // other way: a conversion, which is looked up on the type rather than by name.
    //
    // **asked only where source names a declaration**: a type name, a constant, a `use`, a call
    // written in an ordinary body. `from` is that source's own module there. a generic instance's
    // body, a closure inside one and anything the compiler minted are written in one module and
    // compiled for another, so they are not asked
    bool reachable_from(const DeclarationOrigin &origin, const DeclarationOrigin &from);

    // that rule, worded, or empty - the split visible_from / visibility_refusal takes
    std::string reach_refusal(
        const DeclarationOrigin &origin,
        const DeclarationOrigin &from,
        const std::string &what
    );

    // a call whose filtered lookup missed a declaration `reach` hides: an instance names the
    // type-argument rule, a module names the missing depends. empty when nothing was hidden
    std::string out_of_reach_note(
        const FunctionRegistry &functions,
        const FunctionCallExprNode &call,
        const Reach &reach
    );

    // the same, reported: InaccessibleDeclaration at `at` and true, or false and nothing
    bool report_unreachable_function(
        Collector &collector,
        const CodeRef &at,
        const FunctionCallExprNode &call,
        const Reach &reach
    );

    // both questions at once, for a site where source names a declaration and one origin answers
    // both: reachable_from, then visible_from. naming_refusal words whichever said no
    bool nameable_from(Visibility visibility, const DeclarationOrigin &origin, const DeclarationOrigin &from);

    // **a private framework member, named from its interface.** only the framework's own modules, and
    // programs built from its source, name what `#[target: framework { private: [...] }]` lists. a
    // program still names a method or case of a type it already holds, so nameable_as_member_from
    // skips this
    bool hidden_in_framework(const DeclarationOrigin &origin, const DeclarationOrigin &from);

    // nameable_from for a member of a type: reach and visibility. framework privacy is hidden_in_framework
    bool nameable_as_member_from(Visibility visibility, const DeclarationOrigin &origin, const DeclarationOrigin &from);

    std::string naming_refusal(
        Visibility visibility,
        const DeclarationOrigin &origin,
        const DeclarationOrigin &from,
        const std::string &what
    );

    // **may a site written in `from` name a declaration of this visibility declared in `origin`?**
    //
    // `t_owner` is not answered here. That axis asks about *types* and not about files, so it is
    // AST::can_reach_private_member, which already existed for a private property and already knows to go
    // through `template_or_self()`. Answering it here as well would be the second answer this file exists
    // to prevent - and it would need the enclosing type, which a file and a module cannot supply
    bool visible_from(Visibility visibility, const DeclarationOrigin &origin, const DeclarationOrigin &from);

    // the same rule, worded, or empty when there is nothing to refuse - the split
    // AST::const_receiver_refused / AST::const_receiver_refusal takes, and for its reason: the resolver
    // asks the question while it still has candidates to consider, and formatting a sentence per member
    // call in the program to test it for emptiness is what that split avoids
    //
    // `what` is the thing being named, already spelled the way the diagnostic wants it - a signature for a
    // function, a bare name for a type - because this cannot know which of those it was handed
    std::string visibility_refusal(
        Visibility visibility,
        const DeclarationOrigin &origin,
        const DeclarationOrigin &from,
        const std::string &what
    );

    // **refuses a site that cannot name this property on the module axis.** no-op when the
    // property is not `t_module`, or when visible_from says yes. the owner axis stays
    // AST::can_reach_private_member; the two are not folded together.
    //
    // `what` is already spelled (`Node::$empty`, `Node::kind`) because this cannot know which
    // site named it. `declaration_token` is the label when the caller has one (a static's
    // VarDeclNode); a layout Property has none
    //
    // two readers: TypeChecker::check_member_visibility for an instance property, and the
    // parse-time Type::$name walk. the sentence, origin and issue live here so a third
    // spelling does not grow a third copy
    void refuse_invisible_property(
        Collector &collector,
        const CodeRef &at,
        Visibility visibility,
        const DeclarationOrigin &origin,
        const DeclarationOrigin &from,
        const std::string &what,
        const std::optional<TokenReference> &declaration_token
    );
};

#endif
