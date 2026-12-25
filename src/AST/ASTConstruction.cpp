#include "AST/ASTConstruction.h"

#include "AST/ASTCollector.h"
#include "AST/ASTConstructor.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTIssue.h"
#include "AST/ASTModule.h"
#include "AST/ASTNullability.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTUnseenCode.h"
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
#include "AST/MemberAccessNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"

#include <fmt/core.h>

#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
    typedef std::unordered_set<std::string> FieldSet;

    struct PathResult
    {
        FieldSet fallthrough;
        bool falls_through = true;
        std::vector<FieldSet> completed;
        // seats at a `die`. completing paths are returns and fallthrough; a die
        // is not one, so a failure branch that dies does not erase the continuing
        // path. consulted only when every path died, so an always-die constructor
        // still owes the fields it did not seat
        std::vector<FieldSet> died_with;
        FieldSet assigned_any;
    };

    struct Read
    {
        std::string name;
        TokenReference at;

        // `$this` whole, `returned` the constructor handing it back
        bool whole = false;
        bool returned = false;
    };

    struct MethodSummary
    {
        FieldSet assigned_all;
        FieldSet assigned_any;
        bool never_completes = false;
    };

    struct WalkEnv
    {
        std::unordered_set<const AST::FunctionDeclNode *> visiting;
        std::unordered_map<const AST::FunctionDeclNode *, MethodSummary> summaries;
    };

    const MethodSummary k_empty_summary;

    // `$this` is filled with zeroes. that word is `null` for a `ptr`, a `weak` and a `T?`,
    // and it is N zeroed elements for a `T[N]` and for the bound `fixed_array` wrapping one.
    // an `int32` and any other struct still owe an assignment - forgetting `$count` is the
    // diagnostic this check exists to give
    bool construction_admits_zero(const AST::ValueType &type, AST::Collector &collector)
    {
        if (AST::destination_admits_null(type)) {
            return true;
        }

        if (type.is_inline_array() || type.is_simd()) {
            return true;
        }

        if (!type.has_complex_type()) {
            return false;
        }

        AST::ComplexType *fixed = collector.core_types.declared_template(AST::CoreTypeKind::t_fixed_array);

        if (fixed == nullptr) {
            return false;
        }

        return type.get_complex_type()->template_or_self() == fixed;
    }

    AST::ExprNode *peel_address(AST::ExprNode *expr)
    {
        while (expr != nullptr) {
            expr = AST::strip_implicit_casts(expr);
            if (expr == nullptr) {
                break;
            }

            const AST::NodeType kind = expr->get_node_type();
            if (kind == AST::NodeType::n_expr_peel) {
                expr = static_cast<AST::PointerValueNode *>(expr)->operand;
            }
            else if (kind == AST::NodeType::n_expr_deref) {
                expr = static_cast<AST::DerefExprNode *>(expr)->operand;
            }
            else if (kind == AST::NodeType::n_expr_addrof) {
                expr = static_cast<AST::AddrOfExprNode *>(expr)->operand;
            }
            else {
                break;
            }
        }

        return expr;
    }

    bool receiver_is_self(const AST::FunctionCallExprNode &node, const AST::VarDeclNode *self);
    const AST::VarDeclNode *method_this(const AST::FunctionDeclNode &decl);

    // `$this->field`, not `$this->field->next`. the outer access of a nested path is a different
    // object's member; RecursiveVisitor still visits the inner `$this->field` as a read
    const std::string *direct_property_of_self(AST::ExprNode *expr, const AST::VarDeclNode *self)
    {
        expr = peel_address(expr);

        if (expr == nullptr || expr->get_node_type() != AST::NodeType::n_member_access) {
            return nullptr;
        }

        if (AST::place_root_of(expr) != self) {
            return nullptr;
        }

        auto *access = static_cast<AST::MemberAccessNode *>(expr);
        AST::ExprNode *base = access->base_expr() != nullptr ? peel_address(access->base_expr()) : nullptr;

        if (base != nullptr && base->get_node_type() == AST::NodeType::n_member_access) {
            return nullptr;
        }

        return &access->get_member_name().value();
    }

    FieldSet intersect(const FieldSet &a, const FieldSet &b)
    {
        FieldSet out;

        for (const std::string &name : a) {
            if (b.count(name) != 0) {
                out.insert(name);
            }
        }

        return out;
    }

    // the ways out of a loop's body other than its end. none where nothing gets there
    struct LoopWays
    {
        std::optional<FieldSet> breaks;
        std::optional<FieldSet> continues;
    };

    void join_way(std::optional<FieldSet> &into, const FieldSet &way)
    {
        into = into.has_value() ? intersect(*into, way) : way;
    }

    void join_completed(PathResult &into, const PathResult &from)
    {
        into.completed.insert(into.completed.end(), from.completed.begin(), from.completed.end());
    }

    void join_from(PathResult &into, const PathResult &from)
    {
        join_completed(into, from);
        into.died_with.insert(into.died_with.end(), from.died_with.begin(), from.died_with.end());
        into.assigned_any.insert(from.assigned_any.begin(), from.assigned_any.end());
    }

    FieldSet all_paths_of(const PathResult &walked)
    {
        std::vector<FieldSet> completing = walked.completed;

        if (walked.falls_through) {
            completing.push_back(walked.fallthrough);
        }

        // completing paths are returns and fallthrough. a `die` is not one: a
        // failure branch that dies must not erase the seats of the path that
        // continues. when every path died, those seats are still the
        // constructor's - the object is never handed back, but
        // ConstructionLeavesFieldUnassigned still names what it owed and did
        // not seat
        if (completing.empty()) {
            completing = walked.died_with;
        }

        if (completing.empty()) {
            return {};
        }

        FieldSet all = completing.front();
        for (size_t i = 1; i < completing.size(); i++) {
            all = intersect(all, completing[i]);
        }

        return all;
    }

    PathResult join_branches(
        const PathResult &then_r,
        const PathResult *else_r,
        const FieldSet &incoming
    )
    {
        PathResult result;
        result.fallthrough = incoming;
        join_from(result, then_r);

        if (else_r == nullptr) {
            if (then_r.falls_through) {
                result.fallthrough = intersect(then_r.fallthrough, incoming);
            }
            return result;
        }

        join_from(result, *else_r);

        if (then_r.falls_through && else_r->falls_through) {
            result.fallthrough = intersect(then_r.fallthrough, else_r->fallthrough);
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

    // path-sensitive definite assignment. control-flow nodes are the overrides; everything else
    // is RecursiveVisitor descent that records `$this->field` reads. a new leaf kind therefore
    // collects reads for free, which is the reason this is not a switch over NodeType
    class ConstructionWalk : public AST::RecursiveVisitor
    {
    public:
        PathResult result;
        const AST::VarDeclNode *self = nullptr;
        std::vector<Read> *reads = nullptr;
        bool as_statement = false;
        bool returning = false;
        WalkEnv &env;

        // the innermost loop around what is walked
        LoopWays *loop = nullptr;

        // the fields whose zeroes are no value. engaged, only those are read, and `$this` whole is a
        // read of each
        const FieldSet *no_zero = nullptr;

        ConstructionWalk(
            FieldSet incoming,
            const AST::VarDeclNode *self,
            std::vector<Read> *reads,
            WalkEnv &env,
            const FieldSet *no_zero = nullptr
        ) :
            result { std::move(incoming), true, {}, {}, {} },
            self(self),
            reads(reads),
            env(env),
            no_zero(no_zero)
        {}

        void statement_edge(AST::Node *node) override
        {
            const bool previous = as_statement;
            as_statement = true;
            AST::RecursiveVisitor::statement_edge(node);
            as_statement = previous;
        }

        void visitFunctionDecl(AST::FunctionDeclNode &) override {}

        void visitMemberAccess(AST::MemberAccessNode &node) override
        {
            if (reads != nullptr) {
                if (const std::string *name = direct_property_of_self(&node, self)) {
                    if (result.fallthrough.count(*name) == 0 && (no_zero == nullptr || no_zero->count(*name) != 0)) {
                        const TokenReference *token = AST::source_token_of(node);
                        if (token != nullptr) {
                            reads->push_back(Read { *name, *token });
                        }
                    }

                    if (no_zero != nullptr) {
                        return;
                    }
                }
            }

            AST::RecursiveVisitor::visitMemberAccess(node);
        }

        void visitVarRef(AST::VarRefNode &node) override
        {
            if (no_zero != nullptr && node.is_var() && &node.get_var().decl() == self) {
                for (const std::string &name : *no_zero) {
                    if (result.fallthrough.count(name) == 0) {
                        reads->push_back(Read { name, node.get_var().use_token(), true, returning });
                    }
                }
            }

            AST::RecursiveVisitor::visitVarRef(node);
        }

        void visitScope(AST::ScopeNode &node) override
        {
            FieldSet current = result.fallthrough;

            for (const AST::NodeReference &child : node.children) {
                PathResult step = walk_statement(child.node(), current);
                join_from(result, step);

                if (!step.falls_through) {
                    result.falls_through = false;
                    return;
                }

                current = std::move(step.fallthrough);
            }

            result.fallthrough = std::move(current);
        }

        void visitReturn(AST::ReturnNode &node) override
        {
            returning = node.expr != nullptr && node.expr->get_node_type() == AST::NodeType::n_varref;
            collect_value(node.expr);
            returning = false;
            result.completed.push_back(result.fallthrough);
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
            if (no_zero != nullptr && enters_method_of_self(node)) {
                for (size_t i = 1; i < node.arguments.size(); i++) {
                    collect_value(node.arguments[i]);
                }
            }
            else {
                AST::RecursiveVisitor::visitFunctionCallExpr(node);
            }

            absorb_this_method(node);

            // `die` ends this path and does not hand the object back. the seats so
            // far are remembered on `died_with`, and `all_paths_of` consults them
            // only when every path died — a `die` on the failure branch of an `if`
            // must not erase the fields the continuing branch seats afterwards.
            // it is not a return, so a helper whose whole body is `die` still does
            // not come back
            if (as_statement && AST::expression_never_returns(node)) {
                result.died_with.push_back(result.fallthrough);
                result.falls_through = false;
            }
        }

        void visit_assign(AST::AssignNode &node) override
        {
            collect_value(node.value_expr);

            // a value written through a borrow field reads which storage it names
            if (no_zero != nullptr && node.target != nullptr && node.target->get_node_type() == AST::NodeType::n_expr_deref) {
                collect_value(node.target);
            }

            if (const std::string *name = direct_property_of_self(node.target, self)) {
                result.fallthrough.insert(*name);
                result.assigned_any.insert(*name);
            }
            else if (no_zero != nullptr) {
                collect_value(node.target);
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
            collect_node(node.decl);
            collect_value(node.subject);
            collect_value(node.presence_test);

            PathResult else_r = walk_statement(node.else_scope, result.fallthrough);
            join_from(result, else_r);
        }

        void visit_match(AST::MatchExprNode &node) override
        {
            const FieldSet incoming = result.fallthrough;
            collect_node(node.subject);

            bool any_falls = false;
            bool first = true;
            FieldSet joined;

            for (const AST::MatchExprNode::Arm &arm : node.arms) {
                PathResult arm_r = walk_statement(arm.scope, incoming);
                collect_value_with(arm.value, arm_r.fallthrough);
                join_from(result, arm_r);

                const bool arm_dies = arm.value != nullptr && AST::expression_never_returns(*arm.value);
                if (arm_dies || !arm_r.falls_through) {
                    continue;
                }

                any_falls = true;
                if (first) {
                    joined = arm_r.fallthrough;
                    first = false;
                }
                else {
                    joined = intersect(joined, arm_r.fallthrough);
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
        // the same walk AST::check_unassigned_locals makes of one, over the fields that are assigned
        void walk_loop(AST::ExprNode *head, AST::ScopeNode *body, AST::ScopeNode *step)
        {
            LoopWays ways;
            LoopWays *outer = std::exchange(loop, &ways);

            collect_value(head);
            const PathResult round = walk_statement(body, result.fallthrough);
            join_from(result, round);

            if (round.falls_through) {
                join_way(ways.continues, round.fallthrough);
            }

            // the step runs behind the body, never ahead of it
            if (step != nullptr && ways.continues.has_value()) {
                join_from(result, walk_statement(step, *ways.continues));
            }

            loop = outer;

            if (!AST::condition_is_always_true(head)) {
                return;
            }

            if (ways.breaks.has_value()) {
                result.fallthrough = *ways.breaks;
                return;
            }

            // never left, so it hands nothing back, as a `die` does not
            result.died_with.push_back(result.fallthrough);
            result.falls_through = false;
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

        void collect_value_with(AST::ExprNode *expr, const FieldSet &assigned)
        {
            if (expr == nullptr) {
                return;
            }

            const FieldSet saved = result.fallthrough;
            result.fallthrough = assigned;
            collect_value(expr);
            result.fallthrough = saved;
        }

        void join_if(AST::ExprNode *condition, AST::ScopeNode *then_scope, AST::ScopeNode *else_scope)
        {
            const FieldSet incoming = result.fallthrough;
            collect_value(condition);
            PathResult then_r = walk_statement(then_scope, incoming);
            if (else_scope == nullptr) {
                result = join_branches(then_r, nullptr, incoming);
                return;
            }

            PathResult else_r = walk_statement(else_scope, incoming);
            result = join_branches(then_r, &else_r, incoming);
        }

        PathResult walk_statement(AST::Node *node, FieldSet incoming)
        {
            ConstructionWalk inner(std::move(incoming), self, reads, env, no_zero);
            inner.loop = loop;
            inner.statement_edge(node);
            return inner.result;
        }

        bool enters_method_of_self(const AST::FunctionCallExprNode &node) const;

        void absorb_this_method(AST::FunctionCallExprNode &node);
    };

    // `$this->method()`, not `$this->child->method()`. place_root_of walks member and index paths,
    // so a nested call would credit the outer constructor with the inner type's field names
    bool receiver_is_self(const AST::FunctionCallExprNode &node, const AST::VarDeclNode *self)
    {
        if (self == nullptr || node.arguments.empty()) {
            return false;
        }

        AST::ExprNode *expr = peel_address(node.arguments[0]);
        if (expr == nullptr || expr->get_node_type() != AST::NodeType::n_varref) {
            return false;
        }

        auto *ref = static_cast<AST::VarRefNode *>(expr);
        return ref->is_var() && &ref->get_var().decl() == self;
    }

    const AST::VarDeclNode *method_this(const AST::FunctionDeclNode &decl)
    {
        if (!decl.has_receiver() || decl.args.empty()) {
            return nullptr;
        }

        return decl.args[0];
    }

    PathResult walk_scope(
        const AST::ScopeNode *scope,
        FieldSet incoming,
        const AST::VarDeclNode *self,
        std::vector<Read> *reads,
        WalkEnv &env
    )
    {
        if (scope == nullptr) {
            PathResult result;
            result.fallthrough = std::move(incoming);
            return result;
        }

        ConstructionWalk walk(std::move(incoming), self, reads, env);
        walk.statement_edge(const_cast<AST::ScopeNode *>(scope));
        return walk.result;
    }

    const MethodSummary &summary_of(
        AST::FunctionDeclNode &decl,
        const AST::VarDeclNode *inner_self,
        WalkEnv &env
    )
    {
        auto cached = env.summaries.find(&decl);
        if (cached != env.summaries.end()) {
            return cached->second;
        }

        if (env.visiting.count(&decl) != 0) {
            return k_empty_summary;
        }

        env.visiting.insert(&decl);
        const PathResult walked = walk_scope(decl.body, {}, inner_self, nullptr, env);
        env.visiting.erase(&decl);

        MethodSummary summary;
        summary.assigned_all = all_paths_of(walked);
        summary.assigned_any = walked.assigned_any;
        summary.never_completes = !walked.falls_through && walked.completed.empty();
        return env.summaries.emplace(&decl, std::move(summary)).first->second;
    }

    // a framework's interface has `{}` where the image's constructor is, which says nothing of its fields
    bool is_cut(const AST::FunctionDeclNode &ctor)
    {
        const AST::Module *module = ctor.declared_in.module;
        return module != nullptr && module->is_interface && AST::body_is_the_images(ctor);
    }

    bool ConstructionWalk::enters_method_of_self(const AST::FunctionCallExprNode &node) const
    {
        const AST::FunctionDeclNode *decl = node.decl;

        if (decl == nullptr || decl->body == nullptr) {
            return false;
        }

        const bool enters = decl->member_kind == AST::MemberKind::t_method
            || (no_zero != nullptr && decl->member_kind == AST::MemberKind::t_init);

        return enters && receiver_is_self(node, self);
    }

    void ConstructionWalk::absorb_this_method(AST::FunctionCallExprNode &node)
    {
        if (!enters_method_of_self(node)) {
            return;
        }

        AST::FunctionDeclNode *decl = node.decl;

        const AST::VarDeclNode *inner_self = method_this(*decl);
        if (inner_self == nullptr) {
            return;
        }

        // init-reads depend on the caller's already-assigned set, so they still enter the
        // callee. assignment credit does not: union the method's own all-paths summary
        if (reads != nullptr) {
            if (env.visiting.count(decl) != 0) {
                return;
            }

            env.visiting.insert(decl);
            ConstructionWalk inner(result.fallthrough, inner_self, reads, env, no_zero);
            inner.statement_edge(decl->body);
            env.visiting.erase(decl);

            const FieldSet all = all_paths_of(inner.result);
            result.fallthrough.insert(all.begin(), all.end());
            result.assigned_any.insert(
                inner.result.assigned_any.begin(),
                inner.result.assigned_any.end()
            );

            if (as_statement && !inner.result.falls_through && inner.result.completed.empty()) {
                result.falls_through = false;
            }

            return;
        }

        const MethodSummary &summary = summary_of(*decl, inner_self, env);
        result.fallthrough.insert(summary.assigned_all.begin(), summary.assigned_all.end());
        result.assigned_any.insert(summary.assigned_any.begin(), summary.assigned_any.end());

        // a helper that never completes (every path `die`s, no `return`) does not come back.
        // `expression_never_returns` only answers for builtins (`die`), so a user method that
        // always dies has to come from this walk or the constructor is treated as continuing
        if (as_statement && summary.never_completes) {
            // the call does not come back, so the statements after it are dead.
            // what was seated before it is how far this path got; visitScope stops
            result.died_with.push_back(result.fallthrough);
            result.falls_through = false;
        }
    }

    FieldSet fields_assigned_through(
        const AST::ScopeNode *body,
        const AST::VarDeclNode *self,
        WalkEnv &env
    )
    {
        if (body == nullptr || self == nullptr) {
            return {};
        }

        return all_paths_of(walk_scope(body, {}, self, nullptr, env));
    }

    const AST::VarDeclNode *init_this(const AST::FunctionDeclNode &init)
    {
        return init.args.empty() ? nullptr : init.args[0];
    }

    AST::CodeRef code_ref(AST::Module &module, const TokenReference &token)
    {
        return AST::CodeRef { &module, token.make_slice() };
    }
}

std::unordered_set<std::string> AST::fields_assigned_on_all_paths(
    const AST::ScopeNode *body,
    const AST::VarDeclNode *self
)
{
    WalkEnv env;
    return fields_assigned_through(body, self, env);
}

std::unordered_set<std::string> AST::derived_fields_of(const AST::TypeDeclNode &type)
{
    AST::FunctionDeclNode *init = type.complex_type().type_init();
    if (init == nullptr) {
        return {};
    }

    return fields_assigned_on_all_paths(init->body, init_this(*init));
}

void AST::check_construction(AST::TypeDeclNode &type, AST::Collector &collector, AST::Module &module)
{
    AST::FunctionDeclNode *init = type.complex_type().type_init();
    WalkEnv env;

    auto *init_self = init == nullptr ? nullptr : init_this(*init);
    FieldSet derived;
    PathResult init_walk;

    if (init != nullptr && init->body != nullptr && init_self != nullptr) {
        init_walk = walk_scope(init->body, {}, init_self, nullptr, env);
        derived = all_paths_of(init_walk);

        for (const std::string &name : init_walk.assigned_any) {
            if (derived.count(name) != 0) {
                continue;
            }

            AST::VarDeclNode *prop = nullptr;
            for (AST::VarDeclNode *candidate : type.properties()) {
                if (candidate != nullptr && candidate->name() == name) {
                    prop = candidate;
                    break;
                }
            }

            if (prop == nullptr) {
                continue;
            }

            collector.collect_issue<AST::Issue::InitAssignsOnSomePaths>(
                code_ref(module, prop->token_varname),
                fmt::format(
                    "'{}' is not assigned on all paths of 'init'. Give every path an assignment, "
                    "or leave it to the constructor.",
                    prop->name_full()
                )
            );
        }

        FieldSet ctor_entry;

        // an interface has the constructor and not its body, which its own build walked
        bool sees_every = true;

        auto note_ctor_assigns = [&](AST::FunctionDeclNode *ctor) {
            if (ctor == nullptr || ctor->body == nullptr) {
                return;
            }

            if (is_cut(*ctor)) {
                sees_every = false;
                return;
            }

            const AST::VarDeclNode *self = AST::constructor_this(*ctor);
            FieldSet assigned = fields_assigned_through(ctor->body, self, env);

            if (ctor_entry.empty() && type.constructors().size() + (type.synthesized_constructor() != nullptr ? 1 : 0) == 1) {
                ctor_entry = assigned;
                return;
            }

            if (ctor_entry.empty()) {
                ctor_entry = assigned;
            }
            else {
                ctor_entry = intersect(ctor_entry, assigned);
            }
        };

        for (AST::FunctionDeclNode *ctor : type.constructors()) {
            note_ctor_assigns(ctor);
        }

        note_ctor_assigns(type.synthesized_constructor());

        std::vector<Read> reads;

        if (sees_every) {
            walk_scope(init->body, ctor_entry, init_self, &reads, env);
        }

        for (const Read &read : reads) {
            collector.collect_issue<AST::Issue::InitReadsUnassignedField>(
                code_ref(module, read.at),
                fmt::format(
                    "'init' reads '{}' before every constructor has assigned it.",
                    read.name
                )
            );
        }

    }

    auto check_ctor = [&](AST::FunctionDeclNode *ctor) {
        if (ctor == nullptr || ctor->body == nullptr || is_cut(*ctor)) {
            return;
        }

        const AST::VarDeclNode *self = AST::constructor_this(*ctor);
        const FieldSet assigned = fields_assigned_through(ctor->body, self, env);

        for (AST::VarDeclNode *prop : type.properties()) {
            if (prop == nullptr || prop->is_static()) {
                continue;
            }

            if (derived.count(prop->name()) != 0) {
                continue;
            }

            // zero is a legal value when the type admits null, or when zero *is* the documented
            // value: a `T[N]` local is already zero-filled storage, and `fixed_array<T, N>()` is
            // that local moved in. AST::destination_admits_null stays the null question; this
            // is the other. an `int32` field still owes an assignment
            if (prop->has_type() && construction_admits_zero(prop->type(), collector)) {
                continue;
            }

            if (assigned.count(prop->name()) != 0) {
                continue;
            }

            collector.collect_issue<AST::Issue::ConstructionLeavesFieldUnassigned>(
                code_ref(module, ctor->declaration_site_token()),
                fmt::format(
                    "'{}' is not assigned on all paths of this constructor.",
                    prop->name_full()
                )
            );
        }
    };

    for (AST::FunctionDeclNode *ctor : type.constructors()) {
        check_ctor(ctor);
    }

    check_ctor(type.synthesized_constructor());
}

void AST::check_construction_reads(FunctionDeclNode &ctor, Collector &collector, Module &module)
{
    const VarDeclNode *self = constructor_this(ctor);

    if (self == nullptr || !self->has_type() || !self->type().has_complex_type() || is_cut(ctor)) {
        return;
    }

    const ComplexType &type = *self->type().get_complex_type();
    FieldSet no_zero;

    for (size_t i = 0; i < type.property_count(); i++) {
        if (zero_value_refusal(type.get_property_type(i)).has_value()) {
            no_zero.insert(type.get_property(i).name);
        }
    }

    if (no_zero.empty()) {
        return;
    }

    WalkEnv env;
    std::vector<Read> reads;
    ConstructionWalk walk({}, self, &reads, env, &no_zero);
    walk.statement_edge(ctor.body);

    FieldSet reported;

    for (const Read &read : reads) {
        const ValueType &field = type.get_property_type(read.name);

        // a field no path may leave alone is check_construction's to report
        if ((read.returned && !construction_admits_zero(field, collector)) || !reported.insert(read.name).second) {
            continue;
        }

        const std::string why = fmt::format(
            "a '{}' has no value to start with, as {}.",
            field.get_type_desciption(), *zero_value_refusal(field)
        );

        if (read.returned) {
            collector.collect_issue<Issue::NoValueToStartWith>(
                code_ref(module, ctor.declaration_site_token()),
                fmt::format("'${}' is not assigned on all paths of this constructor: {}", read.name, why)
            );
            continue;
        }

        collector.collect_issue<Issue::NoValueToStartWith>(
            code_ref(module, read.at),
            read.whole
                ? fmt::format("'$this' is handed on before '${}' is assigned: {}", read.name, why)
                : fmt::format("'${}' is read before it is assigned: {}", read.name, why)
        );
    }
}
