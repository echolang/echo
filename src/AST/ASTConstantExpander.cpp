#include "AST/ASTConstantExpander.h"

#include "AST/ASTArrayLiteral.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCollectionLiteral.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConstantData.h"
#include "AST/ASTConstness.h"
#include "AST/ASTEnumMapType.h"
#include "AST/ASTFile.h"
#include "AST/ASTImport.h"
#include "AST/ASTModule.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTRegion.h"
#include "AST/ASTSymbol.h"
#include "AST/ConstRefExprNode.h"
#include "AST/ConstantDataExprNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/ASTValueType.h"

#include <fmt/core.h>
#include <optional>
#include <vector>

namespace AST
{

ConstDeclNode *find_constant(
    NamespaceManager &namespaces,
    const std::string &name,
    const Namespace *from,
    bool qualified,
    const Reach &reach,
    const Namespace *private_root
)
{
    if (from == nullptr) {
        return nullptr;
    }

    Symbol *symbol = qualified
        ? namespaces.find_symbol(name, *from, reach)
        : namespaces.find_symbol_in_scope(name, *from, reach, private_root);

    if (symbol == nullptr) {
        return nullptr;
    }

    // a slot holds one node per name. get_ptr only asserts the kind, so a struct in a release
    // build was read as a ConstDeclNode and `m::P{ ... }` in a file outside m's sources took
    // `echoc lsp` down
    if (!symbol->node.has_type<ConstDeclNode>()) {
        return nullptr;
    }

    return symbol->node.get_ptr<ConstDeclNode>();
}

ConstantExpander::ConstantExpander(Bundle &bundle)
    : _bundle(bundle), _collector(bundle.collector)
{
}

CodeRef ConstantExpander::code_ref_for(const TokenReference &token)
{
    return CodeRef{_current_module, token.make_slice()};
}

CodeRef ConstantExpander::code_ref_at_declaration(const ConstDeclNode &decl)
{
    // the token names its own file, so a cycle noticed from another file still excerpts the
    // declaration's
    return CodeRef{_current_module, decl.token_name.make_slice()};
}

bool ConstantExpander::module_may_name(const ConstDeclNode &decl) const
{
    if (decl.declared_in.module == nullptr || _current_module == nullptr) {
        return true;
    }

    if (decl.declared_in.module == _current_module) {
        return true;
    }

    const auto declared_at = _module_order.find(decl.declared_in.module);
    const auto used_at = _module_order.find(_current_module);

    if (declared_at == _module_order.end() || used_at == _module_order.end()) {
        return true;
    }

    return declared_at->second < used_at->second;
}

void ConstantExpander::run()
{
    // parse order first, since resolution below is checked against it
    size_t index = 0;
    for (auto &module_ptr : _bundle.modules) {
        _module_order[module_ptr.get()] = index++;
    }

    // **the constants themselves first.** a use site then clones a tree that is already expanded, so one
    // chain of constants is walked once rather than once per reference - and the cycle guard has a single
    // place to live rather than being re-entered from every body
    for (auto &module_ptr : _bundle.modules) {
        _current_module = module_ptr.get();
        _current_file = module_ptr->files().first();

        // by value: expanding one appends clones to this very collection, and of_type hands back a
        // reference to the vector those clones are pushed onto
        const std::vector<ConstDeclNode *> declarations = module_ptr->nodes.of_type<ConstDeclNode>();

        for (ConstDeclNode *decl : declarations) {
            expand_initializer(*decl);
        }
    }

    // then every body, through the one walk that reaches all of them: a function's body hangs off its
    // declaration and every declaration - method, constructor, destructor - is a root child, and
    // visit_type_decl descends into the properties, so a property initializer is covered by the same walk
    for (auto &module_ptr : _bundle.modules) {
        // **a module with no reference in it is skipped whole.** every ConstRefExprNode a body can hold was
        // emplaced into that body's own module by the parser, and the clones loop 1 appends carry none - so
        // an empty arena is proof there is nothing here to expand. This is what keeps the standard library,
        // which declares no constants at all, off the walk on every single compile
        if (module_ptr->nodes.of_type<ConstRefExprNode>().empty()) {
            continue;
        }

        _current_module = module_ptr.get();
        accept_semantic_roots(*module_ptr, *this, _current_file);
    }

    // named-map RHS live on the table, not only in the planted bodies. a user-written accessor
    // means there is no forward match to expand, and uniqueness still has to fold these
    for (auto &module_ptr : _bundle.modules) {
        _current_module = module_ptr.get();
        expand_enum_map_values(*module_ptr);
    }
}

void ConstantExpander::expand_initializer(ConstDeclNode &decl)
{
    switch (decl.expansion) {
    case ConstExpansion::t_expanded:
    case ConstExpansion::t_refused:
        return;

    case ConstExpansion::t_expanding:
        // reached while already being expanded, which is a constant defined in terms of itself. Refused
        // rather than unfolded: substitution has no fixed point to stop at, so this is not a value that
        // could be computed with more effort
        _collector.collect_issue<Issue::GenericError>(
            code_ref_at_declaration(decl),
            fmt::format(
                "The constant '{}' is defined in terms of itself. Its value is copied to each use site, so "
                "a cycle would expand forever.",
                decl.name()
            )
        );

        decl.expansion = ConstExpansion::t_refused;
        decl.value = &_current_module->nodes.emplace_back<VoidExprNode>();
        return;

    case ConstExpansion::t_pending:
        break;
    }

    decl.expansion = ConstExpansion::t_expanding;

    // `self::` inside a struct's constant means that struct
    ComplexType *previous_self = _current_self;
    _current_self = decl.owner;

    decl.value = rewrite_value_edge(decl.value);

    if (TypeNode *written = decl.optional_type_node()) {
        bind_collection_literal_to(decl.value, written->type, _collector);
    }

    try_intern_table(decl);

    _current_self = previous_self;
    decl.expansion = ConstExpansion::t_expanded;
}

void ConstantExpander::expand_enum_map_values(Module &module)
{
    for (File &file : module.files()) {
        _current_file = &file;

        for (auto &map : file.enum_maps) {
            if (map == nullptr) {
                continue;
            }

            ComplexType *previous_self = _current_self;
            _current_self = map->owner;

            for (EnumMap::Association &assoc : map->associations) {
                assoc.value = rewrite_value_edge(assoc.value);
            }

            _current_self = previous_self;
        }
    }
}

ConstDeclNode *ConstantExpander::resolve(ConstRefExprNode &ref)
{
    if (ref.is_self_qualified) {
        if (_current_self == nullptr) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(ref.token_name),
                "'self::' names a constant of the type it is written inside, and this is not inside one."
            );
            return nullptr;
        }

        Namespace *surface = member_surface_namespace(_collector.namespaces, *_current_self);
        ConstDeclNode *decl = surface != nullptr
            ? find_constant(
                _collector.namespaces,
                ref.token_name.value(),
                surface,
                /*qualified=*/true,
                Reach::of(_current_module)
            )
            : nullptr;

        if (decl == nullptr) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(ref.token_name),
                fmt::format(
                    "'{}' has no constant named '{}'.",
                    _current_self->name.value_or("<anonymous>"), ref.token_name.value()
                )
            );
            return nullptr;
        }

        // a `self::` reference is inside the owner's own body, so this can only fail if the type itself
        // straddles modules - asked anyway, because the check belongs to resolution rather than to a spelling
        return refuse_if_later_module(*decl, ref) ? nullptr : decl;
    }

    const Namespace *lookup = ref.lookup_namespace;
    bool qualified = ref.is_qualified;
    std::string imported_name = ref.imported_name;

    // a same-module constant may not have existed when the reference was parsed, so the stamp
    // is missing. by now pass 2 has finished and finalize_file_imports has classified the
    // binding - ask again rather than trusting only the parse-time rewrite
    File *file = ref.token_name.file() != nullptr ? ref.token_name.file() : _current_file;
    if (!qualified) {
        if (file != nullptr
            && apply_item_import(*file, _collector, ref.token_name.value(), lookup, imported_name)) {
            qualified = true;
        }
    }

    const std::string &name = imported_name.empty() ? ref.token_name.value() : imported_name;

    ConstDeclNode *decl = find_constant(
        _collector.namespaces,
        name,
        lookup,
        qualified,
        Reach::of(_current_module),
        file != nullptr ? file->private_namespace : nullptr
    );

    if (decl == nullptr) {
        // declared, but by a module this one does not reach: say which, not that there is nothing
        if (ConstDeclNode *hidden = find_constant(
            _collector.namespaces,
            name,
            lookup,
            qualified,
            Reach::everything(),
            file != nullptr ? file->private_namespace : nullptr
        )) {
            // one compiled after this module cannot become a dependency, so the advice is to move it
            if (refuse_if_later_module(*hidden, ref)) {
                return nullptr;
            }

            _collector.collect_issue<Issue::InaccessibleDeclaration>(
                code_ref_for(ref.token_name),
                reach_refusal(hidden->declared_in, DeclarationOrigin{ _current_module, file }, hidden->name()),
                hidden->declared_in,
                hidden->token_name
            );
            return nullptr;
        }

        _collector.collect_issue<Issue::UnknownConstant>(
            code_ref_for(ref.token_name),
            ref.token_name.value()
        );
        return nullptr;
    }

    if (refuse_if_later_module(*decl, ref) || refuse_if_not_visible(*decl, ref)) {
        return nullptr;
    }

    return decl;
}

// the sibling of the refusal below, and the reason the two are separate: a *later* module is a fact about
// the build's shape that no modifier can change, while this one is a choice the declaration made. asked
// second, so a constant in a module nobody may name yet is reported as that rather than as a private one
bool ConstantExpander::refuse_if_not_visible(const ConstDeclNode &decl, const ConstRefExprNode &ref)
{
    const DeclarationOrigin from { _current_module, _current_file };

    if (nameable_from(decl.visibility, decl.declared_in, from)) {
        return false;
    }

    _collector.collect_issue<Issue::InaccessibleDeclaration>(
        code_ref_for(ref.token_name),
        naming_refusal(decl.visibility, decl.declared_in, from, ref.token_name.value()),
        decl.declared_in,
        std::optional<TokenReference>(decl.token_name)
    );

    return true;
}

bool ConstantExpander::refuse_if_later_module(const ConstDeclNode &decl, const ConstRefExprNode &ref)
{
    if (module_may_name(decl)) {
        return false;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(ref.token_name),
        fmt::format(
            "'{}' is declared in the module '{}', which is compiled after '{}' - a module may only name "
            "symbols from one parsed before it. Move the constant into '{}' or into a module it depends on.",
            ref.token_name.value(), decl.declared_in.module->name, _current_module->name,
            decl.declared_in.module->name
        )
    );

    return true;
}

void ConstantExpander::try_intern_table(ConstDeclNode &decl)
{
    auto *array = array_literal_of(decl.value);

    if (array == nullptr || array->elements.empty() || array->is_variadic_pack) {
        return;
    }

    ValueType dest = ValueType::make_unknown();

    if (TypeNode *written = decl.optional_type_node()) {
        dest = written->type;
    }
    else {
        const CollectionLiteralLookup look = array_literal_type_for(
            *array,
            _collector.core_types,
            _collector.type_registry
        );

        if (look.result != CollectionLiteralLookup::Result::t_ok) {
            return;
        }

        dest = look.type;
    }

    const CollectionFill fill = collection_fill_of(dest, _collector, *array);

    if (fill.kind == CollectionFill::Kind::t_none) {
        return;
    }

    std::optional<std::vector<uint64_t>> bits =
        fold_integer_table(*array, fill.element, _current_module->nodes);

    if (!bits.has_value()) {
        return;
    }

    decl.interned_table = &_current_module->nodes.emplace_back<ConstantDataExprNode>(
        array->token_bracket,
        fill.element,
        std::move(*bits)
    );
}

ExprNode *ConstantExpander::expand_use(ConstRefExprNode &ref)
{
    ConstDeclNode *decl = resolve(ref);

    if (decl == nullptr) {
        // **removed from the tree, not merely reported.** a refused transient that stays reaches
        // PointerAdjuster's throw, which reports a compiler bug over the user's mistake. A void has an
        // accept() that does nothing, so every later walk stops at it
        return &_current_module->nodes.emplace_back<VoidExprNode>();
    }

    // the constant's own value, expanded, before it is copied anywhere - which is also what catches a cycle
    // reached for the first time through a use site rather than through the sweep above
    expand_initializer(*decl);

    if (decl->value == nullptr) {
        return &_current_module->nodes.emplace_back<VoidExprNode>();
    }

    // **into the walked module's arena**, never the declaring one's. A clone belongs to the unit that emits
    // it: putting an application's copy into a library's collection would make the library's object depend
    // on which applications consume it, which tests/module_cache.cpp compares byte for byte
    CloneContext cc(_current_module->nodes, _no_substitution, _collector.type_registry);

    return static_cast<ExprNode *>(decl->value->clone(cc));
}

ExprNode *ConstantExpander::rewrite_value_edge(ExprNode *expr)
{
    // the base's descent first, so a reference nested anywhere inside this expression is expanded before
    // this node is looked at
    expr = RecursiveVisitor::rewrite_value_edge(expr);

    if (expr == nullptr || expr->get_node_type() != NodeType::n_expr_const_ref) {
        return expr;
    }

    return expand_use(static_cast<ConstRefExprNode &>(*expr));
}

void ConstantExpander::visit_index_expr(IndexExprNode &node)
{
    // splice the interned table as the index base before the walk expands the ConstRef as a
    // value. resolve_index then GEPs; other place uses still clone the initializer
    if (node.base != nullptr && node.base->get_node_type() == NodeType::n_expr_const_ref) {
        auto &ref = static_cast<ConstRefExprNode &>(*node.base);
        ConstDeclNode *decl = resolve(ref);

        if (decl != nullptr) {
            expand_initializer(*decl);

            if (decl->interned_table != nullptr) {
                CloneContext cc(_current_module->nodes, _no_substitution, _collector.type_registry);
                node.base = static_cast<ExprNode *>(decl->interned_table->clone(cc));
            }
        }
    }

    RecursiveVisitor::visit_index_expr(node);
}

void ConstantExpander::visitFunctionDecl(FunctionDeclNode &node)
{
    ComplexType *previous_self = _current_self;

    // a member's body may write `self::MAX`; a free function's may not, and gets the null
    // AST::enclosing_type_of already answers with rather than whatever type happened to be walked
    // before it. that is the one owner of "which type is this body inside", shared with the `private`
    // rule. a second copy here would disagree about a constructor
    _current_self = enclosing_type_of(node);

    RecursiveVisitor::visitFunctionDecl(node);

    _current_self = previous_self;
}

void ConstantExpander::visit_type_decl(TypeDeclNode &node)
{
    ComplexType *previous_self = _current_self;
    _current_self = &node.complex_type();

    RecursiveVisitor::visit_type_decl(node);

    // a static is on the layout and not among the properties, and its initializer waits here for its body
    for (VarDeclNode *decl : node.complex_type().static_properties()) {
        statement_edge(decl);
    }

    _current_self = previous_self;
}

};
