#include "AST/ASTInvariantEscape.h"

#include "AST/ASTBundle.h"
#include "AST/ASTConformance.h"
#include "AST/ASTConstness.h"
#include "AST/ASTConstructor.h"
#include "AST/ASTCopy.h"
#include "AST/ASTLaw.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/ASTValueType.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/ForStatementNode.h"
#include "AST/MatchExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <set>

namespace
{
    typedef std::set<std::pair<const AST::FunctionDeclNode *, const AST::VarDeclNode *>> Walked;

    // one body, with the local naming the value being made. only ever from whole to broken, so a walk in
    // the order the body is written reads every branch as if it followed the one before it
    class EscapeWalk : public AST::RecursiveVisitor
    {
    public:
        EscapeWalk(
            const AST::VarDeclNode *made,
            bool broken,
            bool outermost,
            const std::unordered_set<const AST::FunctionDeclNode *> &stated,
            Walked &walked
        ) :
            _made(made), _broken(broken), _outermost(outermost), _stated(stated), _walked(walked)
        {};

        std::optional<AST::InvariantEscape> escape;

        void visitVarRef(AST::VarRefNode &node) override
        {
            if (_broken && is_made(&node)) {
                refuse("'{}' is read whole", &node);
            }
        }

        void visitMemberAccess(AST::MemberAccessNode &node) override
        {
            AST::NodeReference &base = node.get_base_node();

            if (base.is_expression_node() && is_made(static_cast<AST::ExprNode *>(base.node()))) {
                // a field moved out leaves the value without it
                _broken = _broken || node.hands_over;
                return;
            }

            AST::RecursiveVisitor::visitMemberAccess(node);
        }

        void visit_move_expr(AST::MoveExprNode &node) override
        {
            AST::RecursiveVisitor::visit_move_expr(node);
            _broken = _broken || is_part(node.operand);
        }

        void visit_addr_of_expr(AST::AddrOfExprNode &node) override
        {
            AST::RecursiveVisitor::visit_addr_of_expr(node);
            _broken = _broken || is_part(node.operand);
        }

        // a match whose arms are all places answers their address
        void visit_match(AST::MatchExprNode &node) override
        {
            AST::RecursiveVisitor::visit_match(node);
            _broken = _broken || (AST::value_is_an_address(node) && is_part(&node));
        }

        void visit_assign(AST::AssignNode &node) override
        {
            statement_edge(node.target_bind);
            value_edge(node.value_expr);

            // another value of the type takes its place, which keeps what `$this` was
            if (is_made(node.target)) {
                return;
            }

            value_edge(node.target);
            _broken = _broken || is_part(node.target);
        }

        void visitReturn(AST::ReturnNode &node) override
        {
            // what leaves with the producer is what its obligation is about
            if (_outermost && node.expr != nullptr && is_made(under_copies(node.expr))) {
                return;
            }

            AST::RecursiveVisitor::visitReturn(node);
        }

        void visitWhileStatement(AST::WhileStatementNode &node) override
        {
            AST::RecursiveVisitor::visitWhileStatement(node);
            AST::RecursiveVisitor::visitWhileStatement(node);
        }

        void visit_for_statement(AST::ForStatementNode &node) override
        {
            AST::RecursiveVisitor::visit_for_statement(node);
            AST::RecursiveVisitor::visit_for_statement(node);
        }

        void visit_optional_chain(AST::OptionalChainExprNode &node) override
        {
            _chains[node.chain_base] = node.base;
            AST::RecursiveVisitor::visit_optional_chain(node);
        }

        void visit_closure_expr(AST::ClosureExprNode &node) override
        {
            for (AST::ExprNode *captured : node.captured_values) {
                if (is_made(captured) || is_part(captured)) {
                    refuse("a closure captures '{}'", &node);
                }
            }

            AST::RecursiveVisitor::visit_closure_expr(node);
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            if (AST::RunningCode::is_planted_teardown(node.decl)) {
                return;
            }

            std::vector<size_t> lent;

            for (size_t i = 0; i < node.arguments.size(); i++) {
                AST::ExprNode *argument = node.arguments[i];

                if (is_made(argument)) {
                    lent.push_back(i);
                    continue;
                }

                AST::ExprNode *peeled = AST::strip_implicit_casts(argument);

                // a field lent for reading alone changes nothing
                if (peeled->get_node_type() == AST::NodeType::n_expr_addrof && is_part(peeled) && reads_only(node.decl, i)) {
                    AST::ExprNode *place = static_cast<AST::AddrOfExprNode *>(peeled)->operand;
                    place->accept(*this);
                    continue;
                }

                argument->accept(*this);
            }

            // every argument is worked out before the call runs
            for (const size_t i : lent) {
                if (_broken && !escape.has_value()) {
                    lend(node, i);
                }
            }
        }

    private:
        const AST::VarDeclNode *_made;
        bool _broken;
        bool _outermost;
        const std::unordered_set<const AST::FunctionDeclNode *> &_stated;
        Walked &_walked;
        AST::ChainBases _chains;

        void refuse(const char *what, const AST::Node *at)
        {
            if (!escape.has_value()) {
                escape = AST::InvariantEscape { fmt::format(fmt::runtime(what), _made->name_full()), at };
            }
        }

        // the value itself, or its address
        bool is_made(AST::ExprNode *expr) const
        {
            while (expr != nullptr) {
                expr = AST::strip_implicit_casts(expr);

                switch (expr->get_node_type()) {
                    case AST::NodeType::n_expr_addrof:
                        expr = static_cast<AST::AddrOfExprNode *>(expr)->operand;
                        break;

                    case AST::NodeType::n_expr_deref:
                        expr = static_cast<AST::DerefExprNode *>(expr)->operand;
                        break;

                    case AST::NodeType::n_expr_peel:
                        expr = static_cast<AST::PointerValueNode *>(expr)->operand;
                        break;

                    case AST::NodeType::n_expr_move:
                        expr = static_cast<AST::MoveExprNode *>(expr)->operand;
                        break;

                    case AST::NodeType::n_varref: {
                        auto &read = static_cast<AST::VarRefNode &>(*expr);
                        return read.is_var() && &read.get_var().decl() == _made;
                    }

                    default:
                        return false;
                }
            }

            return false;
        }

        // a place inside the value
        bool is_part(AST::ExprNode *expr) const
        {
            if (expr == nullptr || is_made(expr)) {
                return false;
            }

            std::vector<AST::ExprNode *> pending{ expr };

            while (!pending.empty()) {
                const auto outer = AST::place_opened_on(*pending.back(), _chains);
                pending.pop_back();

                // a shape nobody knows may be a part of anything
                if (!outer.has_value()) {
                    return true;
                }

                for (AST::ExprNode *next : *outer) {
                    if (is_made(next)) {
                        return true;
                    }

                    pending.push_back(next);
                }
            }

            return false;
        }

        static AST::ExprNode *under_copies(AST::ExprNode *expr)
        {
            AST::ExprNode *peeled = AST::strip_implicit_casts(expr);

            if (peeled->get_node_type() == AST::NodeType::n_expr_call) {
                auto &call = static_cast<AST::FunctionCallExprNode &>(*peeled);

                if (call.decl != nullptr && AST::is_copy_function(call.decl) && call.arguments.size() == 1) {
                    return call.arguments[0];
                }
            }

            return peeled;
        }

        static bool reads_only(const AST::FunctionDeclNode *callee, size_t argument)
        {
            if (callee == nullptr || argument >= callee->args.size() || callee->args[argument] == nullptr) {
                return false;
            }

            const AST::ValueType type = callee->args[argument]->type();
            return !type.is_pointer() || type.pointee().is_const();
        }

        // a law about an interface's requirement speaks for every type's answer to it
        static bool answers_a_requirement(const AST::FunctionDeclNode &callee)
        {
            const AST::ComplexType *owner = AST::enclosing_type_of(callee);

            return owner != nullptr && std::ranges::any_of(owner->conformances(), [&](const AST::ValueType &interface) {
                return interface.is_interface()
                    && std::ranges::any_of(interface.get_complex_type()->template_or_self()->methods(), [&](const AST::FunctionDeclNode *slot) {
                        return slot->func_name() == callee.func_name();
                    });
            });
        }

        void lend(AST::FunctionCallExprNode &node, size_t argument)
        {
            AST::FunctionDeclNode *callee = node.decl;

            if (callee == nullptr || callee->body == nullptr || argument >= callee->args.size() || callee->args[argument] == nullptr) {
                refuse("'{}' is lent to a call with no body to follow it into", &node);
                return;
            }

            const std::string name = AST::reached_name(*callee);

            if (!callee->args[argument]->type().is_pointer() || AST::is_copy_function(callee)) {
                refuse("'{}' is copied", &node);
                return;
            }

            if (_stated.contains(callee->template_or_self()) || callee->is_operator() || answers_a_requirement(*callee)) {
                escape = AST::InvariantEscape {
                    fmt::format("'{}' is lent to '{}', which a law speaks of", _made->name_full(), name), &node
                };
                return;
            }

            // its own obligation takes the invariant of every argument but `$this` for granted, `$this`
            // being what this very walk is about
            if (AST::is_invariant_producer(*callee) && (argument != 0 || !callee->has_receiver())) {
                escape = AST::InvariantEscape {
                    fmt::format("'{}' is lent to '{}', which makes or changes a value with an invariant", _made->name_full(), name), &node
                };
                return;
            }

            // an address it answers may name the value past the call
            if (callee->get_return_type().is_pointer()) {
                escape = AST::InvariantEscape {
                    fmt::format("'{}' is lent to '{}', which answers an address", _made->name_full(), name), &node
                };
                return;
            }

            if (!_walked.emplace(callee, callee->args[argument]).second) {
                return;
            }

            EscapeWalk inside(callee->args[argument], true, false, _stated, _walked);
            callee->body->accept(inside);

            if (inside.escape.has_value()) {
                escape = AST::InvariantEscape {
                    fmt::format("'{}' is lent to '{}', where {}", _made->name_full(), name, inside.escape->what), &node
                };
            }
        }
    };
};

std::unordered_set<const AST::FunctionDeclNode *> AST::stated_functions(AST::Bundle &bundle)
{
    std::unordered_set<const FunctionDeclNode *> stated;

    for (auto &module : bundle.modules) {
        for (const FunctionDeclNode *law : module->nodes.of_type<FunctionDeclNode>()) {
            if (!law->is_law() || law_is_invariant(*law)) {
                continue;
            }

            for (const FunctionDeclNode *callee : law_subjects(bundle, *law)) {
                stated.insert(callee->template_or_self());
            }
        }
    }

    return stated;
}

std::optional<AST::InvariantEscape> AST::invariant_escape(
    AST::FunctionDeclNode &producer,
    const std::unordered_set<const AST::FunctionDeclNode *> &stated
)
{
    if (producer.body == nullptr) {
        return std::nullopt;
    }

    const VarDeclNode *made = producer.is_constructor()
        ? constructor_this(producer)
        : producer.args.empty() ? nullptr : producer.args[0];

    if (made == nullptr) {
        return InvariantEscape { "nothing in it names the value it makes", &producer };
    }

    Walked walked;
    EscapeWalk walk(made, producer.is_constructor(), true, stated, walked);
    producer.body->accept(walk);

    return walk.escape;
}
