#include "AST/ASTCastResolution.h"

#include "AST/ASTBundle.h"
#include "AST/ASTCast.h"
#include "AST/ASTCollector.h"
#include "AST/ASTRegion.h"
#include "AST/ASTIssue.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTModule.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTSourceToken.h"
#include "AST/FunctionDeclNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/TypeCastNode.h"
#include "AST/TypeNode.h"

namespace AST
{
    CastResolution::CastResolution(Bundle &bundle)
        : FixpointLowering(bundle)
    {
    }

    void CastResolution::visitFunctionDecl(FunctionDeclNode &node)
    {
        if (!function_needs_typing(node)) {
            return;
        }

        walk_unless_quiet(node, node.casts_quiet, [&]() {
            _unfinished = false;
            walk_function(node);
            return _unfinished;
        });
    }

    void CastResolution::refuse(TypeCastNode &node, const TokenReference &at, std::string why)
    {
        _collector.collect_issue<Issue::InvalidTypeConversion>(code_ref_for(at), std::move(why));
        node.plan_decided = true;
    }

    ExprNode *CastResolution::resolve(TypeCastNode &node)
    {
        if (node.expr == nullptr) {
            return &node;
        }

        const CastLookup lookup = cast_plan_for(*node.expr, node.cast_to);

        if (lookup.result == CastLookup::Result::t_pending) {
            // the operand is often an unresolved call, and that call already has a diagnostic of
            // its own. two reports of one failure is worse than one; keep the call's
            if (_finalizing && _collector.has_critical_issues()) {
                node.plan_decided = true;
            }
            else if (_finalizing) {
                // a written `as Nope` is TypeChecker's Unknown type; this sentence would
                // blame the conversion for a name that never resolved
                if (node.written_to != nullptr
                    && unresolved_type_name_refusal(*node.written_to).has_value()) {
                    node.plan_decided = true;
                    return &node;
                }

                refuse(
                    node,
                    location_of_expression(&node),
                    "this 'as' never got a type, so there is nothing to convert from"
                );
            }

            return &node;
        }

        if (lookup.result == CastLookup::Result::t_refused) {
            refuse(node, location_of_expression(&node), lookup.refusal);
            return &node;
        }

        if (lookup.plan.kind == CastKind::t_declared) {
            // copied before the node leaves the tree: source_token_of falls back through the
            // operand, and forget() is about to take the TypeCastNode out of the arena
            const TokenReference at = location_of_expression(&node);
            const ValueType destination = node.cast_to;
            ExprNode *operand = node.expr;
            node.expr = nullptr;
            forget(node);

            _changed = true;
            return emit_declared_conversion(
                _current_module->nodes,
                operand,
                lookup.plan.decl,
                destination,
                at
            );
        }

        // identity of a place is the place. keeping the TypeCastNode loaded `$x as int32&`
        // as a value and stored the bits into a borrow slot
        if (lookup.plan.kind == CastKind::t_identity) {
            ExprNode *operand = node.expr;
            node.expr = nullptr;
            forget(node);
            _changed = true;

            // `300 as int32` chose the type the literal has by default, so nothing around it chooses another
            if (is_untyped_literal(operand)) {
                auto &literal = static_cast<LiteralPrimitiveExprNode &>(*operand);
                literal.expected_primitive_type = literal.default_primitive_type;
            }

            return operand;
        }

        node.plan_decided = true;
        return &node;
    }

    ExprNode *CastResolution::rewrite_value_edge(ExprNode *expr)
    {
        ExprNode *walked = RecursiveVisitor::rewrite_value_edge(expr);

        if (walked == nullptr || walked->get_node_type() != NodeType::n_type_cast) {
            return walked;
        }

        auto &cast = static_cast<TypeCastNode &>(*walked);

        if (cast.is_implcit || cast.plan_decided) {
            return walked;
        }

        ExprNode *resolved = resolve(cast);

        if (resolved != nullptr && resolved->get_node_type() == NodeType::n_type_cast
            && !static_cast<TypeCastNode *>(resolved)->plan_decided) {
            _unfinished = true;
        }

        return resolved;
    }
};
