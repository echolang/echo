#include "AST/ASTLiveLocals.h"

#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/ForStatementNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LoopControlNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"

#include <algorithm>
#include <utility>

namespace
{
    typedef AST::LiveLocals::Live Live;

    // rounds of a loop's fixpoint before it is refused rather than settled
    constexpr size_t k_rounds = 64;

    bool same_live(const Live &a, const Live &b)
    {
        return a.size() == b.size() && std::all_of(a.begin(), a.end(), [&](const AST::VarDeclNode *decl) { return AST::LiveLocals::contains(b, decl); });
    }

    struct LocalsRead : AST::RecursiveVisitor
    {
        Live found;

        void visitVarRef(AST::VarRefNode &node) override
        {
            if (node.is_var() && !AST::LiveLocals::contains(found, &node.get_var().decl())) {
                found.push_back(&node.get_var().decl());
            }

            AST::RecursiveVisitor::visitVarRef(node);
        }

        // a function declared beside the statements has locals of its own
        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}
    };

    struct LocalsDeclared : AST::RecursiveVisitor
    {
        Live found;

        void visitVarDecl(AST::VarDeclNode &node) override
        {
            found.push_back(&node);
            AST::RecursiveVisitor::visitVarDecl(node);
        }
    };

    // the locals an expression statement declares inside itself: a match's bindings, a temporary
    Live declared_within(AST::Node *node)
    {
        LocalsDeclared walk;

        if (node != nullptr) {
            node->accept(walk);
        }

        return std::move(walk.found);
    }

    // the pointer local `$p:$ = ...` points elsewhere, whatever it named before
    const AST::VarDeclNode *reseated_local(AST::ExprNode *target)
    {
        target = AST::strip_implicit_casts(target);

        if (target == nullptr || target->get_node_type() != AST::NodeType::n_expr_peel) {
            return nullptr;
        }

        AST::ExprNode *peeled = AST::strip_implicit_casts(static_cast<AST::PointerValueNode &>(*target).operand);

        if (peeled == nullptr || peeled->get_node_type() != AST::NodeType::n_varref) {
            return nullptr;
        }

        auto &read = static_cast<AST::VarRefNode &>(*peeled);
        return read.is_var() ? &read.get_var().decl() : nullptr;
    }
};

bool AST::LiveLocals::contains(const Live &live, const AST::VarDeclNode *decl)
{
    return std::find(live.begin(), live.end(), decl) != live.end();
}

void AST::LiveLocals::unite(Live &into, const Live &from)
{
    for (const AST::VarDeclNode *decl : from) {
        if (!contains(into, decl)) {
            into.push_back(decl);
        }
    }
}

AST::LiveLocals::Live AST::LiveLocals::without(Live live, const AST::VarDeclNode *decl)
{
    if (decl != nullptr) {
        live.erase(std::remove(live.begin(), live.end(), decl), live.end());
    }

    return live;
}

AST::LiveLocals::Live AST::LiveLocals::reads(AST::Node *node)
{
    LocalsRead walk;

    if (node != nullptr) {
        node->accept(walk);
    }

    // what it declares itself does not exist before it
    for (const VarDeclNode *local : declared_within(node)) {
        walk.found = without(std::move(walk.found), local);
    }

    return std::move(walk.found);
}

AST::LiveLocals::Live AST::LiveLocals::reads_of(const std::vector<AST::ExprNode *> &exprs, size_t from)
{
    Live found;

    for (size_t i = from; i < exprs.size(); i++) {
        unite(found, reads(exprs[i]));
    }

    return found;
}

// the local a plain assignment replaces whole, or none where it writes into something
const AST::VarDeclNode *AST::LiveLocals::replaced_local(AST::ExprNode *target)
{
    target = AST::strip_implicit_casts(target);

    if (target == nullptr || target->get_node_type() != AST::NodeType::n_varref) {
        return nullptr;
    }

    auto &read = static_cast<AST::VarRefNode &>(*target);

    if (!read.is_var() || (read.get_var().decl().has_type() && read.get_var().decl().type().is_pointer())) {
        return nullptr;
    }

    return &read.get_var().decl();
}

void AST::LiveLocals::read(const AST::NodeReferenceList &body, const Live &exit)
{
    clear();
    _exit = exit;
    block(body, exit, nullptr);
}

void AST::LiveLocals::clear()
{
    _after.clear();
    _exit.clear();
    _unsettled = nullptr;
}

const AST::LiveLocals::Live &AST::LiveLocals::after(const AST::Node *node) const
{
    static const Live nothing;
    const auto known = _after.find(node);
    return known != _after.end() ? known->second : nothing;
}

AST::LiveLocals::Live AST::LiveLocals::block(const AST::NodeReferenceList &list, Live out, const Exits *loop)
{
    for (size_t i = list.size(); i-- > 0;) {
        if (!list[i].has()) {
            continue;
        }

        Node *node = list[i].node();
        _after[node] = out;
        out = statement(*node, out, loop);
    }

    return out;
}

AST::LiveLocals::Live AST::LiveLocals::statement(AST::Node &node, const Live &out, const Exits *loop)
{
    switch (node.get_node_type()) {
        case NodeType::n_func_return: {
            auto &returned = static_cast<ReturnNode &>(node);
            _after[&node] = _exit;

            // the unwind runs once the value is made, with only what the caller reads again live
            for (const NodeReference &drop : returned.unwind) {
                if (drop.has()) {
                    _after[drop.node()] = _exit;
                }
            }

            Live live = reads(returned.expr);
            unite(live, _exit);
            return live;
        }

        case NodeType::n_loop_control: {
            auto &leaving = static_cast<LoopControlNode &>(node);
            const Live to = loop == nullptr ? out : leaving.kind == LoopControlKind::t_break ? loop->broke : loop->continued;
            _after[&node] = to;

            for (const NodeReference &drop : leaving.unwind) {
                if (drop.has()) {
                    _after[drop.node()] = to;
                }
            }

            return to;
        }

        case NodeType::n_vardecl: {
            auto &local = static_cast<VarDeclNode &>(node);
            Live live = without(out, &local);
            unite(live, reads(local.init_expr));
            return live;
        }

        case NodeType::n_assign: {
            auto &assignment = static_cast<AssignNode &>(node);
            const VarDeclNode *whole = replaced_local(assignment.target);
            const VarDeclNode *replaced = whole != nullptr ? whole : reseated_local(assignment.target);
            Live live = without(out, replaced);

            if (replaced == nullptr) {
                unite(live, reads(assignment.target));
            }

            unite(live, reads(assignment.value_expr));

            // a place worked out ahead of the write is in a local of its own
            for (const VarDeclNode *local : declared_within(assignment.target_bind)) {
                live = without(std::move(live), local);
            }

            unite(live, reads(assignment.target_bind));
            return live;
        }

        case NodeType::n_if_statement: {
            auto &branch = static_cast<IfStatementNode &>(node);
            Live live = branch.if_scope != nullptr ? block(branch.if_scope->children, out, loop) : out;
            unite(live, branch.else_scope != nullptr ? block(branch.else_scope->children, out, loop) : out);
            _after[branch.condition] = live;
            unite(live, reads(branch.condition));
            return live;
        }

        case NodeType::n_scope:
            return block(static_cast<ScopeNode &>(node).children, out, loop);

        case NodeType::n_while_statement:
        case NodeType::n_for_statement: {
            const bool is_for = node.get_node_type() == NodeType::n_for_statement;
            ExprNode *condition = is_for ? static_cast<ForStatementNode &>(node).condition : static_cast<WhileStatementNode &>(node).condition;
            ScopeNode *body = is_for ? static_cast<ForStatementNode &>(node).loop_scope : static_cast<WhileStatementNode &>(node).loop_scope;
            ScopeNode *step = is_for ? static_cast<ForStatementNode &>(node).step : nullptr;

            // live where the condition is tested: what it reads, then the body or what follows the loop
            Live head = reads(condition);
            unite(head, out);

            for (size_t round = 0; round < k_rounds; round++) {
                const Live stepped = step != nullptr ? block(step->children, head, loop) : head;
                Exits exits { out, stepped };
                Live after_condition = body != nullptr ? block(body->children, stepped, &exits) : stepped;
                unite(after_condition, out);

                if (condition != nullptr) {
                    _after[condition] = after_condition;
                }

                Live next = reads(condition);
                unite(next, after_condition);

                if (same_live(next, head)) {
                    return head;
                }

                head = std::move(next);
            }

            _unsettled = &node;
            return head;
        }

        case NodeType::n_guard: {
            auto &guard = static_cast<GuardNode &>(node);
            const bool protocol = guard.presence_test != nullptr;
            Live live = guard.else_scope != nullptr ? block(guard.else_scope->children, out, loop) : out;
            Live bound = without(out, guard.decl);

            if (protocol && guard.decl != nullptr) {
                unite(bound, reads(guard.decl->init_expr));
            }

            unite(live, bound);

            ExprNode *tested = protocol ? guard.presence_test : guard.tested();

            if (tested != nullptr) {
                _after[tested] = live;
            }

            unite(live, reads(tested));
            return live;
        }

        case NodeType::n_release:
            return out;

        default: {
            Live live = out;

            for (const VarDeclNode *local : declared_within(&node)) {
                live = without(std::move(live), local);
            }

            unite(live, reads(&node));
            return live;
        }
    }
}
