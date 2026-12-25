#include "AST/ASTUnassignedLocals.h"

#include "AST/ASTCollector.h"
#include "AST/ASTConstruction.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTCopy.h"
#include "AST/ASTFile.h"
#include "AST/ASTIssue.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTRegion.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTZeroValue.h"
#include "AST/AssignNode.h"
#include "AST/ConstIfNode.h"
#include "AST/ExprNode.h"
#include "AST/ForStatementNode.h"
#include "AST/ForeachNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LoopControlNode.h"
#include "AST/MatchExprNode.h"
#include "AST/ReleaseNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"
#include "Compiler/JobCount.h"

#include <fmt/core.h>

#include <atomic>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
    typedef std::unordered_set<const AST::VarDeclNode *> UninitSet;

    struct UninitPath
    {
        UninitSet fallthrough;
        bool falls_through = true;
    };

    // the ways out of a loop's body other than its end. none where nothing gets there
    struct LoopWays
    {
        std::optional<UninitSet> breaks;
        std::optional<UninitSet> continues;
    };

    void join_way(std::optional<UninitSet> &into, const UninitSet &way)
    {
        if (!into.has_value()) {
            into.emplace();
        }

        into->insert(way.begin(), way.end());
    }

    AST::CodeRef code_ref(AST::Module &module, const TokenReference &token)
    {
        return AST::CodeRef { &module, token.make_slice() };
    }

    bool tracks_class_local(const AST::VarDeclNode &node)
    {
        if (node.init_expr != nullptr || !node.has_type()) {
            return false;
        }

        if (!node.type().is_class() || node.type().is_nullable()) {
            return false;
        }

        if (node.token_varname.value() == "$this") {
            return false;
        }

        AST::ComplexType *ct = node.type().get_complex_type();
        const bool bare_generic = ct != nullptr && ct->is_generic() && !ct->is_instantiated();
        return !bare_generic;
    }

    // storage zero-filled where it is declared, by a type with no value among those zeroes
    bool tracks_no_zero(const AST::VarDeclNode &node)
    {
        if ((node.init_expr != nullptr && node.literal_fills == 0) || node.binds_unwrapped || !node.has_type() || node.initializer_refused) {
            return false;
        }

        return node.token_varname.value() != "$this" && AST::zero_value_refusal(node.type()).has_value();
    }

    // `fixed_array<T, N>()`, N zeroes by its own account
    bool is_zeroed_fixed_array(const AST::FunctionDeclNode *decl, const AST::Collector &collector)
    {
        const AST::ComplexType *fixed = collector.core_types.declared_template(AST::CoreTypeKind::t_fixed_array);

        return decl != nullptr
            && decl->is_constructor()
            && decl->args.empty()
            && fixed != nullptr
            && decl->return_type != nullptr
            && decl->return_type->type.has_complex_type()
            && decl->return_type->type.get_complex_type()->template_or_self() == fixed;
    }

    UninitPath join_uninit(
        const UninitPath &then_r,
        const UninitPath *else_r,
        const UninitSet &incoming
    )
    {
        UninitPath result;
        result.fallthrough = incoming;

        if (else_r == nullptr) {
            if (then_r.falls_through) {
                result.fallthrough.insert(
                    then_r.fallthrough.begin(),
                    then_r.fallthrough.end()
                );
            }
            return result;
        }

        if (then_r.falls_through && else_r->falls_through) {
            result.fallthrough = then_r.fallthrough;
            result.fallthrough.insert(
                else_r->fallthrough.begin(),
                else_r->fallthrough.end()
            );
        }
        else if (then_r.falls_through) {
            result.fallthrough = then_r.fallthrough;
        }
        else if (else_r->falls_through) {
            result.fallthrough = else_r->fallthrough;
        }
        else {
            result.falls_through = false;
        }

        return result;
    }

    // the writes a literal's declaration still has ahead of it
    typedef std::unordered_map<const AST::VarDeclNode *, size_t> PendingFills;

    // one report per local: a loop is walked twice, and a match reads its subject twice
    typedef std::unordered_set<const AST::VarDeclNode *> ReportedLocals;

    class UnassignedWalk : public AST::RecursiveVisitor
    {
    public:
        UninitPath result;
        AST::Collector &collector;
        AST::Module &module;
        PendingFills &fills;
        ReportedLocals &reported;
        bool in_release = false;
        bool as_statement = false;

        // the variable whose initializer is being walked
        AST::VarDeclNode *seating = nullptr;

        // the borrow walked next is a receiver's
        bool lends_to_a_reader = false;

        // inside an `unsafe` block of this body
        bool in_unsafe;

        // the innermost loop around what is walked
        LoopWays *loop = nullptr;

        // the body is the compiler's, so only what an author wrote inside it is asked about
        bool synthesized;

        UnassignedWalk(
            UninitSet incoming,
            AST::Collector &collector,
            AST::Module &module,
            PendingFills &fills,
            ReportedLocals &reported,
            bool synthesized,
            bool in_unsafe = false
        ) :
            result { std::move(incoming), true },
            collector(collector),
            module(module),
            fills(fills),
            reported(reported),
            in_unsafe(in_unsafe),
            synthesized(synthesized)
        {}

        void statement_edge(AST::Node *node) override
        {
            const bool previous = as_statement;
            as_statement = true;
            AST::RecursiveVisitor::statement_edge(node);
            as_statement = previous;
        }

        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}

        void visit_closure_expr(AST::ClosureExprNode &node) override
        {
            const UninitSet prev = result.fallthrough;
            AST::RecursiveVisitor::visit_closure_expr(node);
            result.fallthrough = prev;
        }

        void visitVarDecl(AST::VarDeclNode &node) override
        {
            // the constructor a filled literal starts from is not a read
            if (node.literal_fills == 0) {
                AST::VarDeclNode *outer = seating;
                seating = &node;
                collect_value(node.init_expr);
                seating = outer;
            }

            // `$dst` of a copy is filled by the loop below it. a literal's own storage is the author's
            const bool the_compilers = synthesized && node.literal_fills == 0 && !AST::written_origin_of(node).is_known();

            if (!the_compilers && (tracks_class_local(node) || tracks_no_zero(node))) {
                result.fallthrough.insert(&node);
                fills[&node] = node.literal_fills;
            }
        }

        // its own address is a value a variable may start with: `Node $n = Node(&$n);`
        void visit_addr_of_expr(AST::AddrOfExprNode &node) override
        {
            AST::VarDeclNode *outer = seating;

            if (seating != nullptr && !lends_to_a_reader && AST::place_root_of(node.operand) == seating) {
                seating->lent_to_its_initializer = true;
                seating = nullptr;
            }

            lends_to_a_reader = false;
            AST::RecursiveVisitor::visit_addr_of_expr(node);
            seating = outer;
        }

        // what a call left in the variable ends before its answer is stored, which reads nothing of the author's
        void visit_temporary_bind(AST::TemporaryBindExprNode &node) override
        {
            for (AST::VarDeclNode *temporary : node.temporaries) {
                if (seating != nullptr && temporary->literal_fills == 0) {
                    collect_value(temporary->init_expr);
                }
                else {
                    statement_edge(temporary);
                }
            }

            AST::VarDeclNode *outer = std::exchange(seating, nullptr);
            statement_edges(node.statements);
            seating = outer;

            value_edge(node.body);
            statement_edges(node.teardown);
        }

        void visitVarRef(AST::VarRefNode &node) override
        {
            if (seating != nullptr && node.is_var() && &node.get_var().decl() == seating && reported.insert(seating).second) {
                collector.collect_issue<AST::Issue::ReadsItself>(
                    code_ref(module, node.get_var().use_token()),
                    seating->name_full(),
                    ""
                );
            }

            if (!in_release && node.is_var()) {
                AST::VarDeclNode &decl = node.get_var().decl();

                const std::optional<std::string> no_zero = result.fallthrough.count(&decl) > 0 && !tracks_class_local(decl)
                    ? AST::zero_value_refusal(decl.type())
                    : std::nullopt;

                if (no_zero.has_value()) {
                    result.fallthrough.erase(&decl);
                }

                if (no_zero.has_value() && reported.insert(&decl).second) {
                    collector.collect_issue<AST::Issue::NoValueToStartWith>(
                        code_ref(module, node.get_var().use_token()),
                        fmt::format(
                            "'{}' is read before it is assigned: a '{}' has no value to start with, as {}.",
                            decl.name_full(), decl.type().get_type_desciption(), *no_zero
                        )
                    );
                }
                else if (result.fallthrough.count(&decl) > 0) {
                    collector.collect_issue<AST::Issue::GenericError>(
                        code_ref(module, node.get_var().use_token()),
                        fmt::format(
                            "'{}' has type '{}' which owns a resource, so it needs an initializer",
                            decl.name_full(),
                            decl.type().get_type_desciption()
                        )
                    );
                    result.fallthrough.erase(&decl);
                }
            }

            AST::RecursiveVisitor::visitVarRef(node);
        }

        void visit_release(AST::ReleaseNode &node) override
        {
            const bool prev = in_release;
            in_release = true;
            AST::RecursiveVisitor::visit_release(node);
            in_release = prev;
        }

        void visit_assign(AST::AssignNode &node) override
        {
            statement_edge(node.target_bind);
            collect_value(node.value_expr);

            AST::VarDeclNode *seated = nullptr;
            if (node.target != nullptr) {
                AST::ExprNode *place = AST::strip_implicit_casts(node.target);
                if (place != nullptr && place->get_node_type() == AST::NodeType::n_varref) {
                    seated = AST::place_root_of(place);
                }
            }

            if (AST::VarDeclNode *filled = filled_by(node)) {
                if (--fills[filled] == 0) {
                    result.fallthrough.erase(filled);
                }

                return;
            }

            // the old value's end reads it, and a class's zero is a null that end skips
            if (seated != nullptr && seated->has_type() && !seated->type().is_class()) {
                statement_edge(node.teardown_old);
            }

            if (seated != nullptr) {
                result.fallthrough.erase(seated);
            }

            collect_value(node.target);
            statement_edge(node.teardown_old);
        }

        // `ptr<uint8>(&$out)` in `unsafe`: whoever writes through it promises what the local holds from there on
        void visitTypeCast(AST::TypeCastNode &node) override
        {
            if (in_unsafe && !node.is_implcit && node.cast_to.is_pointer() && node.cast_to.is_nullable()) {
                AST::ExprNode *lent = AST::strip_implicit_casts(node.expr);

                if (lent != nullptr && lent->get_node_type() == AST::NodeType::n_expr_addrof) {
                    AST::ExprNode *place = AST::strip_implicit_casts(static_cast<AST::AddrOfExprNode *>(lent)->operand);

                    if (place != nullptr && place->get_node_type() == AST::NodeType::n_varref) {
                        result.fallthrough.erase(AST::place_root_of(place));
                    }
                }
            }

            AST::RecursiveVisitor::visitTypeCast(node);
        }

        void visitScope(AST::ScopeNode &node) override
        {
            const bool outer_unsafe = std::exchange(in_unsafe, in_unsafe || node.is_unsafe);
            walk_children(node);
            in_unsafe = outer_unsafe;
        }

        void walk_children(AST::ScopeNode &node)
        {
            UninitSet current = result.fallthrough;

            for (const AST::NodeReference &child : node.children) {
                UninitPath step = walk_statement(child.node(), current);
                if (!step.falls_through) {
                    result.falls_through = false;
                    result.fallthrough = std::move(step.fallthrough);
                    return;
                }

                current = std::move(step.fallthrough);
            }

            result.fallthrough = std::move(current);
        }

        void visitReturn(AST::ReturnNode &node) override
        {
            collect_value(node.expr);
            statement_edges(node.unwind);
            result.falls_through = false;
        }

        void visit_loop_control(AST::LoopControlNode &node) override
        {
            if (loop != nullptr) {
                join_way(node.kind == AST::LoopControlKind::t_break ? loop->breaks : loop->continues, result.fallthrough);
            }

            result.falls_through = false;
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            lends_to_a_reader = node.decl != nullptr && node.decl->has_receiver() && !node.arguments.empty()
                && node.arguments[0] != nullptr && node.arguments[0]->get_node_type() == AST::NodeType::n_expr_addrof;
            AST::RecursiveVisitor::visitFunctionCallExpr(node);
            lends_to_a_reader = false;

            if (is_zeroed_fixed_array(node.decl, collector) && (!synthesized || AST::written_origin_of(node).is_known())) {
                const AST::ValueType built = node.decl->return_type->type;

                if (const std::optional<std::string> refusal = AST::zero_value_refusal(built)) {
                    collector.collect_issue<AST::Issue::NoValueToStartWith>(
                        code_ref(module, node.token_function_name),
                        fmt::format(
                            "a '{}' has no value to start with, as {}. Write its elements as a literal.",
                            built.get_type_desciption(), *refusal
                        )
                    );
                }
            }

            if (as_statement && AST::expression_never_returns(node)) {
                result.falls_through = false;
            }
        }

        void visitIfStatement(AST::IfStatementNode &node) override
        {
            join_if(node.condition, node.if_scope, node.else_scope);
        }

        void visit_const_if(AST::ConstIfNode &node) override
        {
            join_if(node.condition, node.if_scope, node.else_scope);
        }

        void visit_guard(AST::GuardNode &node) override
        {
            const UninitSet incoming = result.fallthrough;
            collect_node(node.decl);
            collect_value(node.subject);
            collect_value(node.presence_test);
            const UninitSet after_success = result.fallthrough;

            UninitPath else_r = walk_statement(node.else_scope, incoming);
            if (else_r.falls_through) {
                UninitSet joined = after_success;
                joined.insert(else_r.fallthrough.begin(), else_r.fallthrough.end());
                result.fallthrough = std::move(joined);
            }
            else {
                result.fallthrough = after_success;
            }
        }

        void visit_match(AST::MatchExprNode &node) override
        {
            const UninitSet incoming = result.fallthrough;
            collect_node(node.subject);

            bool any_falls = false;
            bool first = true;
            UninitSet joined;

            for (const AST::MatchExprNode::Arm &arm : node.arms) {
                UninitPath arm_r = walk_statement(arm.scope, incoming);
                collect_value_with(arm.value, arm_r.fallthrough);

                const bool arm_dies = arm.value != nullptr
                    && AST::expression_never_returns(*arm.value);
                if (arm_dies || !arm_r.falls_through) {
                    continue;
                }

                any_falls = true;
                if (first) {
                    joined = std::move(arm_r.fallthrough);
                    first = false;
                }
                else {
                    joined.insert(arm_r.fallthrough.begin(), arm_r.fallthrough.end());
                }
            }

            if (!any_falls) {
                result.falls_through = false;
                return;
            }

            result.fallthrough = std::move(joined);
        }

        void visitWhileStatement(AST::WhileStatementNode &node) override
        {
            walk_loop(node.condition, node.loop_scope, nullptr);
        }

        void visit_for_statement(AST::ForStatementNode &node) override
        {
            walk_loop(node.condition, node.loop_scope, node.step);
        }

        void visit_foreach(AST::ForeachNode &node) override
        {
            walk_loop(node.source, node.body, nullptr);
        }

    private:
        // `head` is what a round begins with. a round assigns at most, so what is unassigned ahead of the loop
        // is all that may be at the head of any round and behind the loop
        void walk_loop(AST::ExprNode *head, AST::ScopeNode *body, AST::ScopeNode *step)
        {
            const UninitSet incoming = result.fallthrough;
            LoopWays ways;
            LoopWays *outer = std::exchange(loop, &ways);

            collect_value(head);
            const UninitPath round = walk_statement(body, incoming);

            if (round.falls_through) {
                join_way(ways.continues, round.fallthrough);
            }

            // the step runs behind the body, never ahead of it
            if (step != nullptr && ways.continues.has_value()) {
                walk_statement(step, *ways.continues);
            }

            loop = outer;

            if (!AST::condition_is_always_true(head)) {
                result.fallthrough = incoming;
                return;
            }

            result.falls_through = ways.breaks.has_value();
            result.fallthrough = ways.breaks.value_or(incoming);
        }

        // the declaration one of whose literal's elements this statement writes
        AST::VarDeclNode *filled_by(const AST::AssignNode &node)
        {
            if (!node.is_initialization || node.target == nullptr || node.target->get_node_type() != AST::NodeType::n_expr_index) {
                return nullptr;
            }

            AST::VarDeclNode *decl = AST::place_root_of(node.target);
            const auto pending = fills.find(decl);

            return pending != fills.end() && pending->second > 0 ? decl : nullptr;
        }

        void collect_value(AST::ExprNode *expr)
        {
            collect_node(expr);
        }

        void collect_node(AST::Node *node)
        {
            if (node == nullptr) {
                return;
            }

            const bool previous = as_statement;
            as_statement = false;
            node->accept(*this);
            as_statement = previous;
        }

        void collect_value_with(AST::ExprNode *expr, const UninitSet &uninitialized)
        {
            if (expr == nullptr) {
                return;
            }

            const UninitSet saved = result.fallthrough;
            result.fallthrough = uninitialized;
            collect_value(expr);
            result.fallthrough = saved;
        }

        void join_if(
            AST::ExprNode *condition,
            AST::ScopeNode *then_scope,
            AST::ScopeNode *else_scope
        )
        {
            const UninitSet incoming = result.fallthrough;
            collect_value(condition);
            UninitPath then_r = walk_statement(then_scope, incoming);
            if (else_scope == nullptr) {
                result = join_uninit(then_r, nullptr, incoming);
                return;
            }

            UninitPath else_r = walk_statement(else_scope, incoming);
            result = join_uninit(then_r, &else_r, incoming);
        }

        UninitPath walk_statement(AST::Node *node, UninitSet incoming)
        {
            UnassignedWalk inner(std::move(incoming), collector, module, fills, reported, synthesized, in_unsafe);
            inner.loop = loop;
            inner.statement_edge(node);
            return std::move(inner.result);
        }
    };
}

namespace
{
    // a piece of an initializer that stands ahead of the declaration, as a hole of a text does, names the
    // variable before it is there: its storage starts out as zeroes, where those are a value of its type
    class NamedAhead : public AST::RecursiveVisitor
    {
    public:
        NamedAhead(AST::Collector &collector, AST::Module &module) : _collector(collector), _module(module) {}

        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}

        // what ends the value a call left there reads nothing of the author's
        void visit_release(AST::ReleaseNode &) override {}

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            if (node.decl == nullptr || !AST::RunningCode::is_teardown(*node.decl)) {
                AST::RecursiveVisitor::visitFunctionCallExpr(node);
            }
        }

        void visitVarRef(AST::VarRefNode &node) override
        {
            if (node.is_var()) {
                _named.emplace(&node.get_var().decl(), &node.get_var().use_token());

                if (_pieces > 0) {
                    _in_a_piece.emplace(&node.get_var().decl(), &node.get_var().use_token());
                }
            }

            AST::RecursiveVisitor::visitVarRef(node);
        }

        void visit_temporary_bind(AST::TemporaryBindExprNode &node) override
        {
            for (AST::VarDeclNode *temporary : node.temporaries) {
                statement_edge(temporary);
            }

            _pieces++;
            statement_edges(node.statements);
            _pieces--;

            value_edge(node.body);
            statement_edges(node.teardown);
        }

        void visitVarDecl(AST::VarDeclNode &node) override
        {
            const Names &unfit = _named.count(&node) > 0 ? _named : _in_a_piece;
            const int outer = std::exchange(_pieces, 0);

            AST::RecursiveVisitor::visitVarDecl(node);
            _pieces = outer;

            if (_named.count(&node) == 0 || !node.has_type()) {
                return;
            }

            node.lent_to_its_initializer = true;
            const auto read = unfit.find(&node);

            if (read != unfit.end() && AST::zero_value_refusal(node.type()).has_value()) {
                _collector.collect_issue<AST::Issue::ReadsItself>(
                    code_ref(_module, *read->second),
                    node.name_full(),
                    ""
                );
            }
        }

    private:
        typedef std::unordered_map<const AST::VarDeclNode *, const TokenReference *> Names;

        Names _named;

        // the ones in a piece of an initializer that is evaluated ahead of the rest of it
        Names _in_a_piece;
        int _pieces = 0;
        AST::Collector &_collector;
        AST::Module &_module;
    };
}

AST::VarNode *AST::own_name_in(ExprNode &initializer, const VarDeclNode &decl)
{
    struct Names : RecursiveVisitor
    {
        const VarDeclNode *wanted = nullptr;
        VarNode *found = nullptr;

        void visitVarRef(VarRefNode &node) override
        {
            if (found == nullptr && node.is_var() && &node.get_var().decl() == wanted) {
                found = &node.get_var();
            }

            RecursiveVisitor::visitVarRef(node);
        }
    };

    Names names;
    names.wanted = &decl;
    initializer.accept(names);

    return names.found;
}

namespace
{
    // a function whose locals are asked about, or the statements of a file
    struct AskedBody
    {
        AST::FunctionDeclNode *function = nullptr;
        AST::ScopeNode *root = nullptr;
    };

    std::vector<AskedBody> asked_bodies(AST::Module &module, const AST::Collector &collector)
    {
        std::vector<AskedBody> bodies;

        AST::for_each_semantic_root(module, [&](AST::File &, AST::ScopeNode &root) {
            bodies.push_back({ .root = &root });
        });

        for (AST::FunctionDeclNode *fn : module.nodes.of_type<AST::FunctionDeclNode>()) {
            if (fn == nullptr || fn->body == nullptr || !AST::function_needs_typing(*fn)) {
                continue;
            }

            if (is_zeroed_fixed_array(fn, collector)) {
                continue;
            }

            bodies.push_back({ .function = fn });
        }

        return bodies;
    }

    void check_body(const AskedBody &body, AST::Module &module, AST::Collector &collector)
    {
        PendingFills fills;
        ReportedLocals reported;

        if (body.function == nullptr) {
            UnassignedWalk({}, collector, module, fills, reported, false).visitScope(*body.root);
            NamedAhead(collector, module).visitScope(*body.root);
            return;
        }

        AST::FunctionDeclNode &fn = *body.function;

        UnassignedWalk walk({}, collector, module, fills, reported, fn.has_synthesized_body());
        walk.statement_edge(fn.body);
        NamedAhead(collector, module).visitScope(*fn.body);

        // the memberwise one runs an 'init' somebody wrote. a synthesized copy runs none
        if (fn.is_constructor() && !(fn.is_implicitly_generated && AST::is_copy_function(&fn))) {
            AST::check_construction_reads(fn, collector, module);
        }
    }

    // so many bodies are worth a thread
    constexpr size_t k_bodies_a_share = 128;

    bool has_unassigned_locals(AST::Module &module, const AST::Collector &collector)
    {
        const std::vector<AskedBody> bodies = asked_bodies(module, collector);
        const size_t shares = Compiler::share_count(bodies.size(), k_bodies_a_share);
        std::atomic<bool> found = false;

        Compiler::run_shares(bodies.size(), shares, [&](size_t, size_t first, size_t last) {
            AST::Collector issues;
            issues.core_types = collector.core_types;

            for (size_t i = first; i < last && issues.issues.empty(); i++) {
                check_body(bodies[i], module, issues);
            }

            if (!issues.issues.empty()) {
                found = true;
            }
        });

        return found;
    }
}

void AST::check_unassigned_locals(Module &module, Collector &collector)
{
    // nearly every module has nothing to report, and only a report has an order to keep
    if (!has_unassigned_locals(module, collector)) {
        return;
    }

    for (const AskedBody &body : asked_bodies(module, collector)) {
        check_body(body, module, collector);
    }
}
