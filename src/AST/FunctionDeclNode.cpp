#include "AST/FunctionDeclNode.h"

#include "AST/ASTAccess.h"
#include "AST/ASTConstness.h"
#include "AST/ASTMangler.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTTypeParam.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <string>
#include <vector>

bool AST::FunctionDeclNode::is_interface_requirement() const
{
    // a default is owned by its interface but is a body, called directly
    return owner_type != nullptr && owner_type->is_interface_kind() && !is_default();
}

void AST::FunctionDeclNode::replace_args(std::vector<VarDeclNode *> next)
{
    if (next.empty() && !args.empty()) {
        return;
    }

    // **a planted `$__caller` survives the rebuild.** a function plants it after its parameters are
    // parsed, but a constructor publishes its markers as soon as the node exists, before the list is
    // read - so the written list arriving here would drop it, and `implicit_arg_count` would then
    // count the first *written* parameter as the hidden one
    VarDeclNode *caller = nullptr;
    if (tracks_caller) {
        for (VarDeclNode *arg : args) {
            if (arg != nullptr && arg->name() == "__caller") {
                caller = arg;
            }
        }
    }

    args = std::move(next);
    // `$__caller` is planted after replace_args; pass 3 rebuilds the written list first
    assert(written_implicit_arg_count() <= args.size());

    if (caller != nullptr) {
        const bool present = std::find(args.begin(), args.end(), caller) != args.end();
        if (!present) {
            args.insert(args.begin() + static_cast<std::ptrdiff_t>(caller_arg_index()), caller);
        }
    }
}

const std::string AST::FunctionDeclNode::node_description()
{
    std::string buffer = std::string(AST::receiver_is_const(*this) ? "const " : "")
        + "function " + namespaced_func_name() + " -> " + get_return_type_description() + "\n";

    if (args.size() > 0) {
        for (auto arg : args) {
            // parse_parameter_list keeps a slot even when parse_varexpr failed, so arity is
            // preserved for recovery. a dump that walks the list must not assume every entry is a
            // declaration
            if (arg == nullptr) {
                buffer += " - ?\n";
                continue;
            }

            buffer += " - " + arg->node_description() + "\n";
        }
    }

    if (body) {
        buffer += body->node_description();
    }

    return buffer;
}

std::vector<std::string> AST::FunctionDeclNode::written_parameter_spellings() const
{
    std::vector<std::string> spellings;

    for (size_t i = implicit_arg_count(); i < args.size(); i++) {
        if (args[i] == nullptr) {
            // parse_parameter_list keeps a slot even when parse_varexpr failed, so arity is
            // preserved for recovery. parameter_type and access_effect_of already tolerate a
            // hole; this string is what BodylessFunction prints
            spellings.push_back("?");
            continue;
        }

        std::string spelling;

        // `mv` is part of how a call has to be written, so it belongs in the signature a diagnostic
        // shows even though it is not part of the type and not something a call resolves on. an
        // access effect is the same case and renders through the same branch - and through
        // AST::declared_access_effect rather than access_effect_of, because a `const T&` already
        // says `read` in its type and printing both would be one fact twice
        const AST::AccessEffect effect = AST::declared_access_effect(*args[i]);
        if (effect != AST::AccessEffect::t_none) {
            spelling += AST::access_effect_spelling(effect);
            spelling += " ";
        }

        if (args[i]->has_label()) {
            spelling += args[i]->label();
            spelling += ": ";
        }

        if (args[i]->constructs_in_place) {
            spelling += "construct ";
        }

        // `read` rewrites the pointee to const at parse; the keyword already said that, so
        // printing `read const T&` is one fact twice
        AST::ValueType shown = args[i]->type();
        if (effect == AST::AccessEffect::t_read && shown.is_pointer() && shown.pointee().is_const()) {
            shown = AST::ValueType::make_pointer(
                AST::ValueType::make_mutable(shown.pointee()),
                shown.is_nullable()
            );
        }
        spelling += shown.get_type_desciption();

        // a labelled parameter's `$name` is not how a caller writes it, so it belongs next to the
        // label in the signature a diagnostic shows. an unlabelled one stays `int32` as it always
        // was - the `$name:` sugar is optional, and listing it on every candidate would reword
        // every overload golden for a fact the call site does not have to use
        if (args[i]->has_label()) {
            spelling += " ";
            spelling += args[i]->name_full();
        }

        spellings.push_back(std::move(spelling));
    }

    return spellings;
}

const std::string AST::FunctionDeclNode::signature_description() const
{
    // a method is rendered the way it is written, which means neither the implicit receiver nor the
    // owner's type parameters appear: `Box<T>::map<U>(int32)`, not `map<T, U>(Box<T>&, int32)`. this
    // string reaches NoMatchingOverload, AmbiguousCall, DuplicateFunctionSignature and the debug
    // dumps, so a leaked `$this` would be visible in every one of them
    std::string buffer;

    if (is_unsafe) {
        buffer += "unsafe ";
    }

    // **not cosmetic.** a method may be overloaded on its receiver's const-ness - `at()` beside
    // `const at()` - and those two differ in nothing else this string renders, since the receiver
    // itself is deliberately absent from it. without the prefix, NoMatchingOverload and
    // AmbiguousCall would list the same line twice and name nothing the author could act on
    if (AST::receiver_is_const(*this)) {
        buffer += "const ";
    }

    if (owner_type != nullptr) {
        buffer += owner_type->namespaced_name() + ECO_NAMESPACE_SEPARATOR;
        buffer += func_name();
    }
    else {
        buffer += namespaced_func_name();
    }

    // a method's `<...>` is its own parameters (`$b->map<U>()`). a constructor's is the *type's*:
    // `Box<int32>(5)` names Box, so the inherited prefix is what belongs on the name
    if (is_constructor() && inherited_type_param_count > 0) {
        buffer += "<";
        for (size_t i = 0; i < inherited_type_param_count; i++) {
            buffer += (i > 0 ? ", " : "") + type_parameters[i]->name;
        }
        buffer += ">";
    } else if (own_type_param_count() > 0) {
        buffer += "<";
        for (size_t i = inherited_type_param_count; i < type_parameters.size(); i++) {
            buffer += (i > inherited_type_param_count ? ", " : "") + type_parameters[i]->name;
        }
        buffer += ">";
    }

    buffer += "(";
    const std::vector<std::string> params = written_parameter_spellings();
    for (size_t i = 0; i < params.size(); i++) {
        buffer += (i > 0 ? ", " : "") + params[i];
    }
    buffer += ")";

    return buffer;
}

const std::string AST::FunctionDeclNode::decorated_func_name() const
{
    // the mangling itself lives in AST::mangle_function_name, which is the single place that
    // knows how a declaration becomes a symbol. this stays as the spelling every caller already
    // uses
    return AST::mangle_function_name(this);
}

const std::string AST::FunctionDeclNode::namespaced_func_name() const
{
    if (ast_namespace) {
        std::string ns = ast_namespace->full_name();
        if (!ns.empty()) {
            return ns + ECO_NAMESPACE_SEPARATOR + func_name();
        }
    }

    return func_name();
}
