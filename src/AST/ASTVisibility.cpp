#include "AST/ASTVisibility.h"

#include "AST/ASTCollector.h"
#include "AST/ASTDeclarationOrigin.h"
#include "AST/ASTFile.h"
#include "AST/ASTFunctionRegistry.h"
#include "AST/ASTIssue.h"
#include "AST/ASTModule.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTReach.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"

#include <fmt/core.h>

namespace
{
    // how a file and a module are named in a diagnostic. the file's *filename* rather than its path,
    // because a path is what the renderer already draws above the excerpt and because a golden must not
    // depend on which directory the corpus was run from
    //
    // beside the one function that words a refusal rather than beside the record they read, there being
    // nothing else in the compiler that spells an origin into English
    std::string describe_origin_file(const AST::DeclarationOrigin &origin)
    {
        if (origin.file == nullptr) {
            return "<unknown file>";
        }

        return origin.file->get_path().filename().string();
    }

    std::string describe_origin_module(const AST::DeclarationOrigin &origin)
    {
        if (origin.module == nullptr) {
            return "<unknown module>";
        }

        return origin.module->name;
    }

    // declared in a file only a test scope of its module lists, asked from another module: built on its
    // own, the asking module has none of that module's tests
    bool in_tests_of_another_module(const AST::DeclarationOrigin &origin, const AST::DeclarationOrigin &from)
    {
        return origin.file != nullptr && origin.file->tests_only && origin.module != from.module;
    }
};

std::optional<AST::Visibility> AST::visibility_of_token(Token::Type type)
{
    switch (type) {
        case Token::Type::t_public:
            return AST::Visibility::t_public;

        // the level a declaration has anyway. accepted rather than refused because a module's surface is
        // worth saying out loud - it is the one line of a library a consumer reads
        case Token::Type::t_internal:
            return AST::Visibility::t_module;

        // the *declaration* reading of `private`. a member narrows it to t_owner, which is
        // AST::member_visibility's line - the position is the only thing that tells the two apart
        case Token::Type::t_private:
            return AST::Visibility::t_file;

        default:
            return std::nullopt;
    }
}

AST::Visibility AST::declaration_visibility(const std::optional<AST::Visibility> &written)
{
    return written.value_or(AST::Visibility::t_module);
}

AST::Visibility AST::member_visibility(const std::optional<AST::Visibility> &written)
{
    if (written == AST::Visibility::t_file) {
        return AST::Visibility::t_owner;
    }

    // `internal` on a member is the module axis the top level already has: this module, and no
    // further. a public type may have internal fields; a second module that can name the type still
    // cannot name those members
    if (written == AST::Visibility::t_module) {
        return AST::Visibility::t_module;
    }

    // a member with nothing written, or `public` written out, carries no restriction of its own: what bounds
    // it is the visibility of the type that owns it, which is that type's answer to give
    return AST::Visibility::t_public;
}

bool AST::reachable_from(const AST::DeclarationOrigin &origin, const AST::DeclarationOrigin &from)
{
    // an unknown origin on either side reaches everywhere, for the reason visible_from gives
    if (!origin.is_known() || !from.is_known()) {
        return true;
    }

    return !in_tests_of_another_module(origin, from) && from.module->reaches(*origin.module);
}

bool AST::hidden_in_framework(const AST::DeclarationOrigin &origin, const AST::DeclarationOrigin &from)
{
    // a private member of an interface: only programs built from the framework's source name it
    return origin.is_known() && from.is_known() && origin.module->framework_private && origin.module->is_interface
        && !origin.module->shares_framework_with(*from.module);
}

bool AST::nameable_from(
    AST::Visibility visibility,
    const AST::DeclarationOrigin &origin,
    const AST::DeclarationOrigin &from
)
{
    return !AST::hidden_in_framework(origin, from) && AST::nameable_as_member_from(visibility, origin, from);
}

bool AST::nameable_as_member_from(
    AST::Visibility visibility,
    const AST::DeclarationOrigin &origin,
    const AST::DeclarationOrigin &from
)
{
    return AST::reachable_from(origin, from) && AST::visible_from(visibility, origin, from);
}

bool AST::visible_from(
    AST::Visibility visibility,
    const AST::DeclarationOrigin &origin,
    const AST::DeclarationOrigin &from
)
{
    switch (visibility) {
        case AST::Visibility::t_public:
            return true;

        // **an unknown origin on either side reaches everywhere.** the declaration side is a compiler-minted
        // one, which never carries a modifier anyway; the asking side is a site the walk could not place -
        // and refusing there would refuse a program for a reason the program cannot see or fix
        // a framework is one image of several modules, and `internal` is that image's
        case AST::Visibility::t_module:
            return !origin.is_known() || !from.is_known() || origin.same_module(from)
                || origin.module->shares_framework_with(*from.module);

        case AST::Visibility::t_file:
            return !origin.is_known() || !from.is_known() || origin.same_file(from);

        // not this function's axis - see the header. answering "yes" rather than asserting keeps a caller
        // that has not split the two arms from silently refusing every private member in the program
        case AST::Visibility::t_owner:
            return true;
    }

    return true;
}

std::string AST::reach_refusal(
    const AST::DeclarationOrigin &origin,
    const AST::DeclarationOrigin &from,
    const std::string &what
)
{
    if (AST::reachable_from(origin, from) && !AST::hidden_in_framework(origin, from)) {
        return "";
    }

    const std::string declared = describe_origin_module(origin);
    const std::string asking = describe_origin_module(from);

    if (AST::hidden_in_framework(origin, from)) {
        return fmt::format(
            "'{}' is declared in '{}', a module private to the framework '{}', so a program cannot name it. "
            "Name what '{}' offers in its place.",
            what, declared, origin.module->framework, origin.module->framework
        );
    }

    if (in_tests_of_another_module(origin, from)) {
        return fmt::format(
            "'{}' is declared in a test file of the module '{}', and only that module's own tests can "
            "name it. Built on its own, '{}' has none of the tests of '{}'.",
            what, declared, asking, declared
        );
    }

    return fmt::format(
        "'{}' is declared in the module '{}', which the module '{}' does not depend on, so it cannot "
        "name it. Add '{}' to the '#[depends:]' or '#[requires:]' of '{}'.",
        what, declared, asking, declared, asking
    );
}

namespace
{
    // the declaration `call`'s filtered lookup missed, or null
    const AST::FunctionDeclNode *hidden_from(
        const AST::FunctionRegistry &functions,
        const AST::FunctionCallExprNode &call,
        const AST::Reach &reach
    )
    {
        if (call.lookup_namespace == nullptr) {
            return nullptr;
        }

        return functions.out_of_reach(
            call.lookup_name(),
            *call.lookup_namespace,
            reach,
            AST::private_namespace_of(call.token_function_name)
        );
    }

    // no sentence when `from` reaches it anyway (a minted token, or one another module's file wrote):
    // the caller's unknown-name wording stands rather than a blank refusal
    std::string note_for(
        const AST::FunctionDeclNode &hidden,
        const AST::Reach &reach,
        const AST::DeclarationOrigin &from
    )
    {
        if (hidden.declared_in.module == nullptr) {
            return {};
        }

        if (reach.is_instance()) {
            return fmt::format(
                "'{}' is declared in the module '{}', which a generic instance does not see: an instance "
                "sees what its template's module and its type arguments' modules see. declare it beside "
                "the type it takes, or in an 'extension' of that type",
                hidden.signature_description(), hidden.declared_in.module->name
            );
        }

        return AST::reach_refusal(hidden.declared_in, from, hidden.signature_description());
    }
}

std::string AST::out_of_reach_note(
    const AST::FunctionRegistry &functions,
    const AST::FunctionCallExprNode &call,
    const AST::Reach &reach
)
{
    if (reach.is_everything()) {
        return {};
    }

    const FunctionDeclNode *hidden = hidden_from(functions, call, reach);

    return hidden == nullptr ? std::string() : note_for(*hidden, reach, origin_of(call.token_function_name));
}

bool AST::report_unreachable_function(
    AST::Collector &collector,
    const AST::CodeRef &at,
    const AST::FunctionCallExprNode &call,
    const AST::Reach &reach
)
{
    const FunctionDeclNode *hidden = hidden_from(collector.functions, call, reach);
    if (hidden == nullptr) {
        return false;
    }

    const std::string note = note_for(*hidden, reach, origin_of(call.token_function_name));
    if (note.empty()) {
        return false;
    }

    collector.collect_issue<Issue::InaccessibleDeclaration>(
        at,
        note,
        hidden->declared_in,
        hidden->declaration_site_token()
    );
    return true;
}

std::string AST::naming_refusal(
    AST::Visibility visibility,
    const AST::DeclarationOrigin &origin,
    const AST::DeclarationOrigin &from,
    const std::string &what
)
{
    // first, because it is true whatever the declaration says of itself: a `private` in a module that
    // is not there is not there
    const std::string unreachable = AST::reach_refusal(origin, from, what);

    return unreachable.empty() ? AST::visibility_refusal(visibility, origin, from, what) : unreachable;
}

std::string AST::visibility_refusal(
    AST::Visibility visibility,
    const AST::DeclarationOrigin &origin,
    const AST::DeclarationOrigin &from,
    const std::string &what
)
{
    if (AST::visible_from(visibility, origin, from)) {
        return "";
    }

    // **the wording names the word that is missing, not one that is wrong**, because at this level nothing
    // was written: a declaration belongs to its own module unless its author said otherwise, so what the
    // reader is looking for is a `public` that is absent
    if (visibility == AST::Visibility::t_module && origin.module->in_framework()) {
        return fmt::format(
            "'{}' is internal to the framework '{}', so the module '{}' cannot name it. Write 'public' on "
            "the declaration to make it part of what '{}' offers.",
            what, origin.module->framework, describe_origin_module(from), origin.module->framework
        );
    }

    if (visibility == AST::Visibility::t_module) {
        return fmt::format(
            "'{}' is internal to the module '{}', so the module '{}' cannot name it. Write 'public' on the "
            "declaration to make it part of what '{}' offers.",
            what, describe_origin_module(origin), describe_origin_module(from),
            describe_origin_module(origin)
        );
    }

    return fmt::format(
        "'{}' is private to '{}', so it can only be named in that file. Remove the 'private' to reach it "
        "from the rest of its module, or write 'public' to reach it from anywhere.",
        what, describe_origin_file(origin)
    );
}

void AST::refuse_invisible_property(
    Collector &collector,
    const CodeRef &at,
    Visibility visibility,
    const DeclarationOrigin &origin,
    const DeclarationOrigin &from,
    const std::string &what,
    const std::optional<TokenReference> &declaration_token
)
{
    // not this function's axis. t_owner is AST::can_reach_private_member; t_public and t_file
    // are not a property's module-axis question
    if (visibility != Visibility::t_module) {
        return;
    }

    if (visible_from(visibility, origin, from)) {
        return;
    }

    collector.collect_issue<Issue::InaccessibleDeclaration>(
        at,
        visibility_refusal(visibility, origin, from, what),
        origin,
        declaration_token
    );
}
