#include "AST/ASTObjectPrivacy.h"

#include "AST/ASTBundle.h"
#include "AST/ASTFunctionEmission.h"
#include "AST/ASTModule.h"
#include "AST/ASTReturnedPlace.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "Token.h"

#include <algorithm>
#include <string_view>


namespace AST
{

namespace
{
    // `mv $this` - and `mv ($this` - anywhere in a written body, or a receiver taken by `mv`
    bool spells_receiver_move(const FunctionDeclNode &fn)
    {
        if (!fn.args.empty() && fn.args[0] != nullptr && fn.args[0]->takes_ownership) {
            return true;
        }

        const auto span = written_body_span(fn);
        if (!span.has_value()) {
            // no written brace to scan. a synthesized body moves nothing the caller sees; anything
            // else is answered as if it did
            return !fn.has_synthesized_body();
        }

        const TokenCollection &tokens = fn.body->token_brace->get_collection_ref();

        for (size_t i = span->first; i + 1 < span->second; i++) {
            if (tokens.tokens[i].type != Token::Type::t_mv) {
                continue;
            }

            const Token::Type next = tokens.tokens[i + 1].type;
            if (next == Token::Type::t_open_paren || tokens.token_values[i + 1] == "$this") {
                return true;
            }
        }

        return false;
    }

    // `word` anywhere in the body
    bool body_names(const FunctionDeclNode &fn, const std::pair<size_t, size_t> &span, std::string_view word)
    {
        const TokenCollection &tokens = fn.body->token_brace->get_collection_ref();

        for (size_t i = span.first + 1; i < span.second; i++) {
            if (tokens.token_values[i] == word) {
                return true;
            }
        }

        return false;
    }

    // the files of `tokens` with a `use` naming `of`, and with a `use` or `namespace` naming `attr`
    void files_whose_statements_name(
        const TokenCollection &tokens,
        std::unordered_set<const File *> &importing_of,
        std::unordered_set<const File *> &naming_attr
    )
    {
        for (size_t i = 0; i < tokens.tokens.size(); i++) {
            const Token::Type head = tokens.tokens[i].type;

            if (head != Token::Type::t_use && head != Token::Type::t_namespace) {
                continue;
            }

            for (size_t j = i + 1; j < tokens.tokens.size(); j++) {
                const Token::Type type = tokens.tokens[j].type;

                if (type == Token::Type::t_semicolon || type == Token::Type::t_open_brace) {
                    break;
                }

                if (head == Token::Type::t_use && tokens.token_values[j] == "of") {
                    importing_of.insert(tokens.tokens[i].file);
                }
                else if (tokens.token_values[j] == "attr") {
                    naming_attr.insert(tokens.tokens[i].file);
                }
            }
        }
    }
}

std::optional<std::pair<size_t, size_t>> written_body_span(const FunctionDeclNode &fn)
{
    if (fn.body == nullptr || !fn.body->token_brace.has_value()) {
        return std::nullopt;
    }

    const TokenReference &open = *fn.body->token_brace;
    const TokenCollection &tokens = open.get_collection_ref();

    if (tokens.tokens[open.get_handle()].type != Token::Type::t_open_brace) {
        return std::nullopt;
    }

    // the brace balance Parser::Cursor::skip_till_end_of_scope counts
    size_t depth = 0;

    for (size_t i = open.get_handle() + 1; i < tokens.tokens.size(); i++) {
        const Token::Type type = tokens.tokens[i].type;

        if (type == Token::Type::t_open_brace) {
            depth++;
        }
        else if (type == Token::Type::t_close_brace) {
            if (depth == 0) {
                return std::make_pair(open.get_handle(), i);
            }

            depth--;
        }
    }

    return std::nullopt;
}

ObjectPrivacy::ObjectPrivacy(const Bundle &bundle)
{
    // modules declaring a shared body that may call `attr::of`
    std::unordered_set<const Module *> declares_attr_in_shared_body;

    for (const auto &module_ptr : bundle.modules) {
        const TokenCollection &tokens = module_ptr->tokens;

        files_whose_statements_name(tokens, _files_importing_of, _files_naming_attr);

        for (FunctionDeclNode *fn : module_ptr->nodes.of_type<FunctionDeclNode>()) {
            if (fn == nullptr || fn->template_ref != nullptr) {
                continue;
            }

            if (fn->declared_in.module == module_ptr.get()
                && declares_attr_in_shared_body.count(module_ptr.get()) == 0
                && function_emission_kind(fn) != FunctionEmission::t_module_local && may_call_attr_of(*fn)) {
                declares_attr_in_shared_body.insert(module_ptr.get());
            }

            if (fn->has_receiver() && fn->owner_type != nullptr && spells_receiver_move(*fn)) {
                _consumable.insert(fn->owner_type->template_or_self());
            }
        }
    }

    // from the modules each one reaches, which are what its key folds: a sibling outside it must not
    // move its answer, nor through it its interface digest
    for (const auto &module_ptr : bundle.modules) {
        const Module &module = *module_ptr;

        if (std::any_of(declares_attr_in_shared_body.begin(), declares_attr_in_shared_body.end(), [&module](const Module *declaring) {
                return module.reaches(*declaring);
            })) {
            _sees_attr_in_shared_body.insert(&module);
        }
    }
}

std::optional<std::pair<size_t, size_t>> ObjectPrivacy::span_of(const FunctionDeclNode &fn) const
{
    if (fn.body == nullptr || !fn.body->token_brace.has_value()) {
        return std::nullopt;
    }

    const TokenReference &open = *fn.body->token_brace;
    const auto key = std::make_pair(&open.get_collection_ref(), open.get_handle());

    auto found = _spans.find(key);
    if (found == _spans.end()) {
        found = _spans.emplace(key, written_body_span(fn)).first;
    }

    return found->second;
}

bool ObjectPrivacy::may_call_attr_of(const FunctionDeclNode &fn) const
{
    const auto span = span_of(fn);
    if (!span.has_value()) {
        return false;
    }

    const File *file = fn.body->token_brace->token().file;

    if (_files_importing_of.count(file) != 0) {
        return true;
    }

    return body_names(fn, *span, "of")
        && (body_names(fn, *span, "attr") || _files_naming_attr.count(file) != 0);
}

bool ObjectPrivacy::is_consumable(const ComplexType *type) const
{
    return type != nullptr && _consumable.count(type->template_or_self()) != 0;
}

bool ObjectPrivacy::body_is_object_private(const FunctionDeclNode &fn) const
{
    if (function_emission_kind(&fn) != FunctionEmission::t_module_local) {
        return false;
    }

    // an instance this body asks for is minted by analysing it, and may plant an `attr::of` the
    // entry unit then owes a table
    if (_sees_attr_in_shared_body.count(fn.declared_in.module) != 0) {
        return false;
    }

    if (fn.body == nullptr || fn.is_init() || borrow_result_reads_body(fn)
        || element_answer_reads_body(fn)) {
        return false;
    }

    if (fn.has_receiver()) {
        if (fn.owner_type == nullptr) {
            return false;
        }

        const ComplexType *owner = fn.owner_type->template_or_self();

        if (owner->type_init() != nullptr || is_consumable(owner)) {
            return false;
        }
    }

    if (!fn.is_closure) {
        const auto span = span_of(fn);

        return span.has_value() && !body_names(fn, *span, "of")
            && _files_importing_of.count(fn.body->token_brace->token().file) == 0;
    }

    // a closure is its enclosing body's, and only when written inside that body: a parameter
    // default is cloned into every caller, closure and all
    const FunctionDeclNode *enclosing = fn.enclosing_function;

    if (enclosing == nullptr || !fn.declaration_token.has_value()) {
        return false;
    }

    const auto span = span_of(*enclosing);
    if (!span.has_value()) {
        return false;
    }

    const TokenReference &site = *fn.declaration_token;

    if (!site.belongs_to(enclosing->body->token_brace->get_collection_ref())
        || site.get_handle() <= span->first || site.get_handle() >= span->second) {
        return false;
    }

    return body_is_object_private(*enclosing);
}

std::vector<PrivateBody> ObjectPrivacy::private_bodies(const Module &module) const
{
    std::vector<PrivateBody> out;

    for (FunctionDeclNode *fn : module.nodes.of_type<FunctionDeclNode>()) {
        if (fn != nullptr && fn->declared_in.module == &module && body_is_object_private(*fn)) {
            out.push_back(PrivateBody{ fn, span_of(*fn) });
        }
    }

    return out;
}

void mark_dormant_bodies(Bundle &bundle, const ObjectPrivacy &privacy)
{
    for (auto &module_ptr : bundle.modules) {
        if (!module_ptr->object_reused) {
            continue;
        }

        for (const PrivateBody &body : privacy.private_bodies(*module_ptr)) {
            body.fn->body_dormant = true;
        }
    }
}

};
