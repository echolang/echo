#include "AST/ASTFrameworkAvailability.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConstness.h"
#include "AST/ASTFramework.h"
#include "AST/ASTIssue.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRegion.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/IfStatementNode.h"
#include "AST/TypeNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <map>
#include <set>

std::optional<uint64_t> AST::parse_framework_version(std::string_view text)
{
    std::array<uint32_t, 3> version = { 0, 0, 0 };
    size_t part = 0;

    while (!text.empty()) {
        if (part == version.size()) {
            return std::nullopt;
        }

        const size_t dot = text.find('.');
        const std::string_view digits = text.substr(0, dot);
        const auto [end, failed] = std::from_chars(digits.data(), digits.data() + digits.size(), version[part]);

        if (digits.empty() || failed != std::errc() || end != digits.data() + digits.size() || version[part] >= (1u << 20)) {
            return std::nullopt;
        }

        part++;

        if (dot == std::string_view::npos) {
            return (static_cast<uint64_t>(version[0]) << 40) | (static_cast<uint64_t>(version[1]) << 20) | version[2];
        }

        text.remove_prefix(dot + 1);

        if (text.empty()) {
            return std::nullopt;
        }
    }

    return std::nullopt;
}

std::optional<AST::FrameworkVersion> AST::framework_version_of(std::string_view text)
{
    const std::optional<uint64_t> packed = parse_framework_version(text);

    if (!packed.has_value()) {
        return std::nullopt;
    }

    return FrameworkVersion{ std::string(text), *packed };
}

const AST::FrameworkVersion &AST::available_since_of(const FunctionDeclNode &fn)
{
    const FunctionDeclNode &declared = *fn.template_or_self();
    const ComplexType *owner = enclosing_type_of(declared);

    if (owner == nullptr || owner->template_or_self()->available_since.empty()) {
        return declared.available_since;
    }

    const FrameworkVersion &type_since = owner->template_or_self()->available_since;

    if (declared.available_since.empty() || type_since.packed > declared.available_since.packed) {
        return type_since;
    }

    return declared.available_since;
}

bool AST::newer_than_minimum(const FrameworkVersion &since, const Module &home)
{
    return !since.empty() && !home.framework_minimum.empty() && since.packed > home.framework_minimum.packed;
}

std::optional<std::pair<std::string, uint64_t>> AST::framework_availability_asked(const FunctionCallExprNode &call)
{
    if (call.arguments.size() != 2) {
        return std::nullopt;
    }

    const std::optional<std::string> framework = literal_string_value(call.arguments[0]);
    const std::optional<std::string> version = literal_string_value(call.arguments[1]);
    const auto parsed = version ? parse_framework_version(*version) : std::nullopt;

    if (!framework.has_value() || !parsed.has_value()) {
        return std::nullopt;
    }

    return std::make_pair(*framework, *parsed);
}

namespace
{
    // the framework and version an `if` condition asks about, when it is `available(...)`
    std::optional<std::pair<std::string, uint64_t>> availability_asked(AST::ExprNode *condition)
    {
        condition = AST::strip_implicit_casts(condition);

        if (condition == nullptr || condition->get_node_type() != AST::NodeType::n_expr_call) {
            return std::nullopt;
        }

        auto *call = static_cast<AST::FunctionCallExprNode *>(condition);

        if (AST::builtin_kind_of(call->decl) != AST::BuiltinKind::t_framework_available) {
            return std::nullopt;
        }

        return AST::framework_availability_asked(*call);
    }

    // a body each program compiles in, and the version of its own framework it may assume
    struct ShippedBody
    {
        const AST::FunctionDeclNode *fn;
        // null: any version
        const AST::FrameworkVersion *floor;
    };

    // a walk of one module's bodies, or, given a shipped body, of its calls into its own framework
    class AvailabilityWalk : public AST::RecursiveVisitor
    {
    public:
        AvailabilityWalk(
            AST::Module &module,
            AST::Collector &collector,
            std::set<const AST::FunctionDeclNode *> &walked_closures,
            const ShippedBody *shipped = nullptr
        ) :
            _module(module),
            _collector(collector),
            _walked_closures(walked_closures),
            _shipped(shipped)
        {}

        void walk_body(AST::Node *body)
        {
            statement_edge(body);
        }

        void visitIfStatement(AST::IfStatementNode &node) override
        {
            value_edge(node.condition);

            const auto asked = availability_asked(node.condition);

            if (asked.has_value()) {
                const uint64_t outer = _known[asked->first];
                _known[asked->first] = std::max(outer, asked->second);
                statement_edge(node.if_scope);
                _known[asked->first] = outer;
            }
            else {
                statement_edge(node.if_scope);
            }

            statement_edge(node.else_scope);
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            check(node.decl, node.token_function_name);
            AST::RecursiveVisitor::visitFunctionCallExpr(node);
        }

        void visit_function_ref_expr(AST::FunctionRefExprNode &node) override
        {
            check(node.decl, node.token_name);
            AST::RecursiveVisitor::visit_function_ref_expr(node);
        }

        // naming a system type is using the system interface. only the identifiers: the node's own
        // token is its first word (`const`, `ptr`)
        void visitType(AST::TypeNode &node) override
        {
            for (AST::TypeNode *leaf : node.written_names) {
                if (leaf != nullptr && _shipped == nullptr) {
                    check_named(*leaf);
                }
            }

            AST::RecursiveVisitor::visitType(node);
        }

        void check_named(const AST::TypeNode &node)
        {
            if (!node.type_token.has_value() || !node.type.has_complex_type()) {
                return;
            }

            const AST::ComplexType *named = node.type.get_complex_type()->template_or_self();
            const AST::Module *home = named->declared_in.module;

            if (home == nullptr || home->shares_framework_with(_module) || !home->is_interface
                || home->spi_allowed || !named->is_spi) {
                return;
            }

            // what the author spelled. an alias names its target; a type parameter resolved in an
            // instance (`T` in `array<T>`, holding an spi type) names nothing
            const std::string written = node.written_spelling.empty()
                ? std::string(node.type_token->value()) : node.written_spelling;
            const std::string spelled = named->namespaced_name();

            if (node.alias == nullptr && last_segment(written) != last_segment(spelled)) {
                return;
            }

            if (!_refused_types.insert(named).second) {
                return;
            }

            _collector.collect_issue<AST::Issue::GenericError>(
                AST::CodeRef{ &_module, node.type_token->make_slice() },
                spi_refusal(spelled, home->framework)
            );
        }

        // walk a closure where it is written, so the `if`s around it still hold
        void visit_closure_expr(AST::ClosureExprNode &node) override
        {
            AST::RecursiveVisitor::visit_closure_expr(node);

            if (node.decl != nullptr && _walked_closures.insert(node.decl).second) {
                statement_edge(node.decl->body);
            }
        }

        // a nested declaration's body is walked from the arena
        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}

    private:
        void check(const AST::FunctionDeclNode *callee, const TokenReference &at)
        {
            if (callee == nullptr) {
                return;
            }

            const AST::Module *home = callee->declared_in.module;

            if (_shipped != nullptr) {
                check_shipped(*callee, at, home);
                return;
            }

            if (home == nullptr || home->shares_framework_with(_module)
                || (!home->is_interface && home->framework_minimum.empty())) {
                return;
            }

            // `#[spi]` is for programs built from the framework's source. skip `$deinit` / `$copy`:
            // a program cannot spell those, and the compiler calls them wherever a value is dropped
            if (home->is_interface && !home->spi_allowed && AST::is_spi(*callee) && !callee->func_name().starts_with('$')) {
                _collector.collect_issue<AST::Issue::GenericError>(
                    AST::CodeRef{ &_module, at.make_slice() },
                    spi_refusal(std::string(at.value()), home->framework)
                );
                return;
            }

            const AST::FrameworkVersion &since = AST::available_since_of(*callee);

            if (!AST::newer_than_minimum(since, *home)) {
                return;
            }

            const auto known = _known.find(home->framework);

            if (known != _known.end() && known->second >= since.packed) {
                return;
            }

            _collector.collect_issue<AST::Issue::GenericError>(
                AST::CodeRef{ &_module, at.make_slice() },
                fmt::format(
                    "'{}' is in '{}' since {}, and this program runs on '{}' {} as well. Call it inside "
                    "'if (std::framework::available('{}', '{}')) {{ ... }}'.",
                    at.value(), home->framework, since.text, home->framework,
                    home->framework_minimum.text, home->framework, since.text
                )
            );
        }

        // the program that compiles the body in may run on a version older than the callee
        void check_shipped(const AST::FunctionDeclNode &callee, const TokenReference &at, const AST::Module *home)
        {
            if (home == nullptr || !home->shares_framework_with(_module)) {
                return;
            }

            const AST::FrameworkVersion &since = AST::available_since_of(callee);

            if (since.empty() || (_shipped->floor != nullptr && since.packed <= _shipped->floor->packed)) {
                return;
            }

            const auto known = _known.find(home->framework);

            if (known != _known.end() && known->second >= since.packed) {
                return;
            }

            const std::string body = _shipped->fn->func_name();
            const std::string runs_on = _shipped->floor != nullptr
                ? fmt::format("'{}' {}", home->framework, _shipped->floor->text)
                : fmt::format("any version of '{}'", home->framework);

            _collector.collect_issue<AST::Issue::GenericError>(
                AST::CodeRef{ &_module, at.make_slice() },
                fmt::format(
                    "'{}' is in '{}' since {}, and '{}' is compiled into each program that calls it, which may "
                    "run on {}. Call it inside 'if (std::framework::available('{}', '{}')) {{ ... }}', or mark "
                    "'{}' '#[available: \"{}\"]'.",
                    at.value(), home->framework, since.text, body, runs_on,
                    home->framework, since.text, body, since.text
                )
            );
        }

        static std::string_view last_segment(std::string_view name)
        {
            const size_t angle = name.find('<');
            name = name.substr(0, angle);
            const size_t colons = name.rfind("::");
            return colons == std::string_view::npos ? name : name.substr(colons + 2);
        }

        static std::string spi_refusal(const std::string &what, const std::string &framework)
        {
            return fmt::format(
                "'{}' is the system interface of '{}' ('#[spi]'), which promises nothing from one version to the "
                "next. A program that means to use it writes 'spi: true' on its '#[requires: \"{}\" {{ ... }}]'.",
                what, framework, framework
            );
        }

        AST::Module &_module;
        AST::Collector &_collector;
        std::set<const AST::FunctionDeclNode *> &_walked_closures;
        const ShippedBody *_shipped;

        // a type named more than once in a body is refused once
        std::set<const AST::ComplexType *> _refused_types;

        // newest version the enclosing `if`s have established, per framework
        std::map<std::string, uint64_t> _known;
    };

    // the version a shipped body may assume of its own framework: its own `#[available:]`, and where a
    // program compiles it in from an image, that program's minimum if later. nullopt when the program
    // runs on every version it may call, so nothing it calls is imported weakly
    std::optional<const AST::FrameworkVersion *> shipped_floor(
        const AST::FunctionDeclNode &fn,
        const AST::Module &module,
        bool linked_from_image
    )
    {
        const AST::FrameworkVersion &since = AST::available_since_of(fn);
        const AST::FrameworkVersion *floor = since.empty() ? nullptr : &since;

        if (!linked_from_image) {
            return floor;
        }

        if (module.framework_minimum.empty()) {
            return std::nullopt;
        }

        if (floor == nullptr || module.framework_minimum.packed > floor->packed) {
            return &module.framework_minimum;
        }

        return floor;
    }

    void check_shipped_availability(AST::Module &module, AST::Collector &collector, bool linked_from_image)
    {
        for (AST::FunctionDeclNode *fn : AST::shipped_bodies_to_check(module, linked_from_image)) {
            const std::optional<const AST::FrameworkVersion *> floor = shipped_floor(*fn, module, linked_from_image);

            if (!floor.has_value()) {
                continue;
            }

            const ShippedBody shipped{ fn, *floor };
            std::set<const AST::FunctionDeclNode *> walked_closures;
            AvailabilityWalk walk(module, collector, walked_closures, &shipped);
            walk.walk_body(fn->body);
        }
    }
};

void AST::check_framework_availability(Module &module, const Bundle &bundle, Collector &collector, bool linked_from_image)
{
    check_shipped_availability(module, collector, linked_from_image);

    const bool refusable = std::any_of(bundle.modules.begin(), bundle.modules.end(), [](const auto &other) {
        return other->is_interface || !other->framework_minimum.empty();
    });

    // an interface's bodies, and an image's, were checked in the framework's own build
    if (module.is_interface || linked_from_image || !refusable) {
        return;
    }

    std::set<const FunctionDeclNode *> walked_closures;

    for_each_semantic_root(module, [&](File &, ScopeNode &root) {
        AvailabilityWalk walk(module, collector, walked_closures);
        walk.visitScope(root);
    });

    const auto unwalked = [&](const FunctionDeclNode *fn) {
        return fn != nullptr && fn->body != nullptr && fn->declared_in.module == &module
            && !AST::body_is_dormant(*fn) && !walked_closures.contains(fn);
    };

    // closures last: one a walked body holds was walked there, under its `if`s. what is left is in
    // no body (a parameter default)
    for (const bool closures : { false, true }) {
        for (FunctionDeclNode *fn : module.nodes.of_type<FunctionDeclNode>()) {
            if (unwalked(fn) && fn->is_closure == closures) {
                AvailabilityWalk walk(module, collector, walked_closures);
                walk.walk_body(fn->body);
            }
        }
    }
}
