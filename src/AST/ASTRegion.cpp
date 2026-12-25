#include "AST/ASTRegion.h"

#include "AST/ASTBundle.h"
#include "AST/ASTConstFold.h"
#include "AST/ASTFile.h"
#include "AST/ASTModule.h"
#include "AST/ASTOps.h"
#include "AST/ASTNullability.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTReturnedPlace.h"
#include "AST/ASTValueType.h"
#include "AST/ASTVisitor.h"
#include "AST/AssignNode.h"
#include "AST/ConstExprNode.h"
#include "AST/ConstIfNode.h"
#include "AST/ConstRefExprNode.h"
#include "AST/GenericValueExprNode.h"
#include "AST/ExprNode.h"
#include "AST/ForeachNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/MatchExprNode.h"
#include "AST/OperatorNode.h"
#include "AST/ScopeNode.h"
#include "AST/StringInterpolationNode.h"
#include "AST/TypeCastNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"

#include <optional>
#include <utility>
#include <vector>

namespace AST
{

void assert_region_accepts_mutation(FunctionDeclNode *fn, File *file)
{
    if (fn != nullptr) {
        assert_region_accepts_mutation(fn->region_state);
    } else if (file != nullptr) {
        assert_region_accepts_mutation(file->region_state);
    }
}

namespace
{
    // **the deny-list OwnershipPass walked as BodyAnswerable.** totality is the point: a new
    // transient node is one arm, and an early yes cannot be revisited. the walk stops at the
    // first unfinished node
    class BodyPending : public RecursiveVisitor
    {
    public:
        BodyPending() : RecursiveVisitor(WrittenTypes::t_passed_over) {};

        bool pending = false;
        std::vector<ScopeNode *> visiting;

        // a T& method that returns another that returns the first. asking each other's body
        // would never finish; the cycle cannot name `$this`, so elision answers t_none either way.
        // RAII so a throw cannot leave a body "not pending" and freeze a copy
        struct InFlight
        {
            std::vector<ScopeNode *> &stack;

            InFlight(std::vector<ScopeNode *> &s, ScopeNode *scope) : stack(s)
            {
                stack.push_back(scope);
            }

            ~InFlight()
            {
                stack.pop_back();
            }
        };

        bool already_visiting(ScopeNode *scope) const
        {
            for (ScopeNode *seen : visiting) {
                if (seen == scope) {
                    return true;
                }
            }

            return false;
        }

        // a T& function whose body is still arriving: borrow_result_of answers t_none for this
        // round, hands_out_element no, and OwnershipPass walks a body once, so `$p = Probe()->add(1)` would copy
        // forever. the call is terminal; the callee is not. t_owned and body_concrete skip
        FunctionDeclNode *borrow_callee_still_arriving(FunctionCallExprNode &node) const
        {
            FunctionDeclNode *decl = node.decl;

            if (decl == nullptr || !(borrow_result_reads_body(*decl) || element_answer_reads_body(*decl))) {
                return nullptr;
            }

            if (decl->region_state == RegionState::t_owned || decl->body_concrete) {
                return nullptr;
            }

            return decl;
        }

        // **the flag is monotone, so the walk stops the moment it is true.** this runs once per
        // un-answered body *and* per file root on every fixpoint round, and a body that waits k rounds
        // would otherwise pay k complete traversals to re-derive the same no.
        //
        // both descent seams are pruned - the statement loop here and the expression edge below - so
        // neither a later statement nor a sibling subtree is walked once the answer is settled. nothing
        // is rewritten, so unlike the base's loop this one may hold its bound
        void visitScope(ScopeNode &node) override
        {
            for (size_t i = 0; !pending && i < node.children.size(); i++) {
                statement_edge(node.children[i].node());
            }
        }

        ExprNode *rewrite_value_edge(ExprNode *expr) override
        {
            return pending ? expr : RecursiveVisitor::rewrite_value_edge(expr);
        }

        // a nested declaration is resolved as its own body, from the file root's children. whether
        // *it* is ready says nothing about whether this one is
        void visitFunctionDecl(FunctionDeclNode &) override
        {
        }

        // **and neither does a type declaration**, which is not flow at all. its properties are
        // ordinary VarDeclNodes, so descending into `struct Box<T> { T $value; }` finds one typed `T`
        // and answers pending for every body the struct is declared beside - a file root included
        void visit_type_decl(TypeDeclNode &) override
        {
        }

        // a constant reference stands for an expression nobody has substituted in yet, so nothing about
        // what a body owns can be answered while one is present.
        //
        // belt-and-braces, unlike the two arms below: AST::ConstantExpander runs *before* the fixpoint
        // rather than inside it, so a reference should never reach this walk at all. the arm is here so
        // the invariant enforces itself if that order ever moves - this walk answers a body exactly once,
        // ever, and an early yes cannot be revisited
        void visit_const_ref(ConstRefExprNode &) override
        {
            pending = true;
        }

        void visit_generic_value(GenericValueExprNode &) override
        {
            pending = true;
        }

        // an untyped declaration is one the monomorphizer has not re-derived yet, and a typed one
        // still mentioning a parameter is waiting on a substitution. either way there is no answer to
        // "does this own something" yet
        void visitVarDecl(VarDeclNode &node) override
        {
            if (!node.has_type() || contains_type_param(node.type())) {
                pending = true;
                return;
            }

            // an inferred local typed from a call that has not settled: retype copies the call's
            // result onto the declaration next round. walking now would decide "owns nothing"
            // permanently. a memberwise constructor whose type declared `init` stays pending at
            // parse (arity may still shrink), so `$a = Foo(...)` is still unknown on the first
            // monomorphizer round
            if (is_undetermined_type(node.type()) && node.init_expr != nullptr) {
                pending = true;
                return;
            }

            RecursiveVisitor::visitVarDecl(node);
        }

        // **a match whose patterns are not decided yet is never answerable.** the bindings are untyped
        // and have no initializer until AST::MatchResolution has said which case each arm names, so a
        // walk now would resolve the arrival of a value that is about to be replaced by a payload read
        // - permanently, this pass walking a body exactly once ever, and with nothing reporting it.
        //
        // the untyped-declaration arm above catches a *bound* arm today, the bindings being scope
        // children with no type node. this one is what covers an arm that binds nothing, where there is
        // no declaration to be untyped and the arm's value would otherwise be walked against a match
        // whose own result type is still unknown
        void visit_match(MatchExprNode &node) override
        {
            if (!node.patterns_decided) {
                pending = true;
                return;
            }

            RecursiveVisitor::visit_match(node);
        }

        // **an unexpanded array literal is never answerable**, which the declaration's type alone does
        // not say: one typed from its elements holds an *unknown* until AST::OperatorRewriter expands
        // it, and unknown is not contains_type_param. asked of the literal itself rather than of the
        // declaration holding one, so a literal in any other position counts too
        void visit_array_literal_expr(ArrayLiteralExprNode &node) override
        {
            if (!node.expansion_decided) {
                pending = true;
                return;
            }

            RecursiveVisitor::visit_array_literal_expr(node);
        }

        void visit_map_literal_expr(MapLiteralExprNode &node) override
        {
            if (!node.expansion_decided) {
                pending = true;
                return;
            }

            RecursiveVisitor::visit_map_literal_expr(node);
        }

        // **an assignment through an undecided bracket may not be a write to a place at all.**
        // AST::OperatorRewriter::resolve_index_write replaces the whole statement with one call when the
        // container declares an element-write contract, and this pass walks a body exactly once - so a walk
        // now would decide the ownership of an assignment about to leave the tree, and push a teardown onto
        // a node nothing will emit.
        //
        // the arm below already covers it through the target, since an undecided bracket is undecided
        // wherever it sits. this one is here so the invariant is *stated where it is relied on* rather than
        // inherited: it costs nothing, and it is what keeps the rewrite sound if a future node kind ever
        // parents an AssignNode somewhere a scope's child list does not reach
        void visit_assign(AssignNode &node) override
        {
            if (node.target != nullptr
                && node.target->get_node_type() == NodeType::n_expr_index
                && !static_cast<IndexExprNode *>(node.target)->resolution_decided) {
                pending = true;
                return;
            }

            RecursiveVisitor::visit_assign(node);
        }

        // an unresolved bracket has no element call yet, so there is nothing here for the arm below to
        // find - and resolving it is what *creates* the borrow of the container
        void visit_index_expr(IndexExprNode &node) override
        {
            if (!node.resolution_decided) {
                pending = true;
                return;
            }

            RecursiveVisitor::visit_index_expr(node);
        }

        // **a binary or unary that will become a call has not been fitted yet.** OperatorRewriter
        // runs in desugar, ahead of settle, so `$xs[0]->view() == $v` is still a BinaryExprNode in
        // the round the view() call settles - builtin meaning is false once the operands are
        // `string::view`, the rewrite is next round, and walking now would own a tree that is about
        // to grow an AddrOf. the same hole as an unsettled call, one step earlier: argument_fit
        // plants the `&` on the call, this pass walks a body exactly once
        //
        // "not decided yet" answers true from binary_has_builtin_meaning / unary_has_builtin_meaning,
        // so an unknown operand does not take this arm - an unsettled call in the operand already does.
        // identity comparison against a written `null` is builtin too, for the same seating reason:
        // an operator call with an untyped null kept this arm firing for the whole body
        void visitBinaryExpr(BinaryExprNode &node) override
        {
            if (node.op_node != nullptr && node.op_node->op != nullptr
                && node.lhs != nullptr && node.rhs != nullptr
                && node.op_node->op->has_fixity(OpFixity::t_infix)
                && !binary_has_builtin_meaning(
                    node.op_node->op,
                    parse_time_operand(node.lhs),
                    parse_time_operand(node.rhs)
                )) {
                pending = true;
                return;
            }

            RecursiveVisitor::visitBinaryExpr(node);
        }

        void visitUnaryExpr(UnaryExprNode &node) override
        {
            // a unary node keeps its token rather than an OperatorNode. unary_has_builtin_meaning
            // is the same predicate OperatorRewriter uses one pass earlier; a declared prefix
            // has no builtin meaning, so this waits for the rewrite
            if (node.expr == nullptr) {
                RecursiveVisitor::visitUnaryExpr(node);
                return;
            }

            const Operator op(
                node.token_operator.type(),
                node.token_operator.value(),
                {OpAssociativity::none, 0}
            );

            if (!unary_has_builtin_meaning(&op, parse_time_operand(node.expr))) {
                pending = true;
                return;
            }

            RecursiveVisitor::visitUnaryExpr(node);
        }

        // **an `&` of a value whose type is not yet known cannot be given a slot.** OwnershipPass
        // skips the request while the operand is undetermined, then walks the body once, so a later
        // round that types the operand leaves TypeChecker looking at a planted `&` with no temporary.
        // the uncoerced-call arm below usually catches this through the operand; this one states it
        // on the `&` so a residual cast or a settled call whose result is still unknown cannot skip it
        void visit_addr_of_expr(AddrOfExprNode &node) override
        {
            if (node.operand != nullptr) {
                const std::optional<ValueType> type = storageless_operand_type(*node.operand);

                if (type.has_value() && is_undetermined_type(*type)) {
                    pending = true;
                    return;
                }
            }

            RecursiveVisitor::visit_addr_of_expr(node);
        }

        // **a call that has not settled has not been fitted to its parameters**, and fitting is what
        // writes the `&` around a borrow argument. so a body walked while one is outstanding gives that
        // argument's temporary no slot, and AST::TypeChecker's guard rail reports it as a compiler bug -
        // which is exactly what it did. the round order already claims this invariant in the
        // monomorphizer ("last of the four, so every call in a body it walks has already been fitted");
        // this is where the claim is checked
        //
        // a *failed* call is terminal and counts as answerable: it has its own diagnostic, and waiting
        // for a program that cannot compile only costs it its drops
        void visitFunctionCallExpr(FunctionCallExprNode &node) override
        {
            if (!call_is_terminal(node.settlement)) {
                pending = true;
                return;
            }

            if (FunctionDeclNode *callee = borrow_callee_still_arriving(node)) {
                if (!already_visiting(callee->body)) {
                    InFlight hold(visiting, callee->body);
                    callee->body->accept(*this);

                    if (pending) {
                        return;
                    }

                    callee->body_concrete = true;
                }
            }

            FunctionDeclNode *consume = node.decl;

            // a dormant callee is never waited on: ObjectPrivacy left it dormant only because its
            // type moves nothing out of a receiver, so it has no receiver_consumed_paths to wait for
            if (consume != nullptr && consume->has_receiver() && consume->body != nullptr
                && function_needs_typing(*consume)
                && consume->region_state != RegionState::t_owned) {
                // **the same cycle seat as borrow_callee_still_arriving.** a method that is only
                // waiting on this body (or on a cycle through it) cannot be asked to be `t_owned`
                // first: both stay pending and the `mv` in this body is never walked. visiting
                // with InFlight answers the callee's own unfinished nodes, and a cycle is not one
                if (!already_visiting(consume->body)) {
                    InFlight hold(visiting, consume->body);
                    consume->body->accept(*this);

                    if (pending) {
                        return;
                    }

                    consume->body_concrete = true;
                }
            }

            RecursiveVisitor::visitFunctionCallExpr(node);
        }

        // **an uncoerced indirect call has no AddrOf yet**, so walking now would arrive a place
        // as a value and skip the retain the borrow wrap would have minted. CallResolver is the
        // owner: pending while the callee is undetermined, t_failed for a determined non-callable
        // (TypeChecker words it), t_settled once the arguments are fitted
        void visit_indirect_call_expr(IndirectCallExprNode &node) override
        {
            if (!call_is_terminal(node.settlement)) {
                pending = true;
                return;
            }

            RecursiveVisitor::visit_indirect_call_expr(node);
        }

        // **an unlowered `const if` is never answerable**, and this is the arm whose absence is silent.
        // which of its two arms exists at all is not decided yet, and this pass walks a body exactly
        // once - so a walk now would resolve the ownership of statements about to be thrown away, and
        // give a `T $doomed` in the untaken arm a drop, which is one more generic call site.
        //
        // silent because walk_statement's `default:` reads `child.is_expression_node() ? ... : nullptr`,
        // and a ConstIfNode is not an expression - so without this the whole subtree would simply never
        // be walked, with no diagnostic anywhere. AST::ConstFolding runs earlier in the same round; once
        // it has, this node is gone and the arm it left behind is an ordinary scope
        void visit_const_if(ConstIfNode &) override
        {
            pending = true;
        }

        // the same for its expression sibling: an unfolded `const(...)` is a value nothing knows yet, and
        // a copy or a drop decided around it would be decided against the operand's type rather than the
        // literal's - which is the same type, but only because the node is transparent *on purpose*
        void visit_const_expr(ConstExprNode &) override
        {
            pending = true;
        }

        // **an unlowered foreach is never answerable.** it declares `$el` and `$k` with no type, and
        // the iterator declaration it will mint does not exist yet. AST::ForeachLowering runs earlier
        // in the same round; once it has, this node is gone and the scope it left behind is ordinary
        void visit_foreach(ForeachNode &) override
        {
            pending = true;
        }

        // **an undecided guard is never answerable**, and this arm's absence is silent in the one way
        // that matters: the binding is *typed* and its initializer resolves, so nothing here looks
        // unfinished. what is unfinished is how the binding gets filled - a question about the subject's
        // conformance that only AST::GuardLowering can answer, in the fixpoint - so a walk now would
        // resolve the arrival of a value about to be replaced by an `unwrap()` read. permanently: this
        // pass walks a body exactly once, ever.
        //
        // a `T?` guard is decided by the parser and never reaches this, so no existing program's
        // ownership answer moves by taking this arm
        void visit_guard(GuardNode &node) override
        {
            if (!node.plan_decided) {
                pending = true;
                return;
            }

            RecursiveVisitor::visit_guard(node);
        }

        // **a marker that still disagrees with the base is never answerable.** OperatorRewriter
        // retypes it after walking the base, but ForeachLowering and MatchResolution type the
        // base later in the same round. a walk now would resolve the continuation against
        // `chainbase<[unknown]>` once, permanently
        void visit_optional_chain(OptionalChainExprNode &node) override
        {
            if (node.chain_base != nullptr && node.base != nullptr) {
                const ValueType expected = chain_base_type_of(*node.base);

                if (is_undetermined_type(node.chain_base->type)
                    || !(expected == node.chain_base->type)) {
                    pending = true;
                    return;
                }
            }

            // and what the whole answers is stored on it, a round behind the call it reaches: an owner nobody would end
            if (node.continuation != nullptr) {
                const ValueType reached = node.continuation->result_type();

                if (!is_undetermined_type(reached) && (is_undetermined_type(node.result) || reached.is_void() != node.result.is_void())) {
                    pending = true;
                    return;
                }
            }

            RecursiveVisitor::visit_optional_chain(node);
        }

        // an undecided `&name` has no type yet. a walk now would decide the ownership of a
        // value about to be typed by a destination, and this pass walks a body exactly once
        void visit_function_ref_expr(FunctionRefExprNode &node) override
        {
            if (!node.resolved) {
                pending = true;
                return;
            }

            RecursiveVisitor::visit_function_ref_expr(node);
        }

        // **an unlowered interpolation is never answerable**, and this is the second arm whose absence
        // is silent. it stands for a chain of calls none of which exist yet - each one allocating a
        // `string` that owes a drop - so a walk now would decide the ownership of a statement whose
        // owning values have not been minted. AST::InterpolationLowering runs earlier in the same
        // round; once it has, what is left is ordinary calls
        void visit_string_interpolation(StringInterpolationExprNode &) override
        {
            pending = true;
        }

        // **an undecided written cast is never answerable.** a declared conversion is rewritten to a
        // call that may return an owner, and this pass walks a body exactly once - so a walk now
        // would decide the arrival of a coerce that is about to become a call. implicit casts never
        // ask; a built-in kind that CastResolution has already classified is plan_decided
        void visitTypeCast(TypeCastNode &node) override
        {
            if (!node.is_implcit && !node.plan_decided) {
                pending = true;
                return;
            }

            RecursiveVisitor::visitTypeCast(node);
        }
    };

    // bind and settle still owe a call that is not terminal, or one whose decl is still a template.
    // a settled non-generic call is finished; collecting it every round is the walk live_calls
    // used to do for free
    bool call_needs_fixpoint(const FunctionCallExprNode &node)
    {
        return !call_is_terminal(node.settlement)
            || (node.decl != nullptr && node.decl->is_generic());
    }

    // the worklist. skip generic bodies and t_owned bodies whose pending calls are gone; collect
    // only calls bind or settle still owe; a const if is condition plus taken arm
    class CollectLiveCalls : public RecursiveVisitor
    {
    public:
        CollectLiveCalls() : RecursiveVisitor(WrittenTypes::t_passed_over) {};

        Module *module = nullptr;
        std::vector<LiveCall> calls;
        std::vector<LiveIndirectCall> indirect_calls;
        const FunctionDeclNode *body = nullptr;

        void visitFunctionDecl(FunctionDeclNode &node) override
        {
            if (!function_needs_typing(node)) {
                return;
            }

            if (function_is_settled(node)) {
                return;
            }

            const size_t before = calls.size() + indirect_calls.size();
            const FunctionDeclNode *outer = std::exchange(body, &node);
            RecursiveVisitor::visitFunctionDecl(node);
            body = outer;

            if (node.region_state == RegionState::t_owned) {
                node.live_calls_pending = (calls.size() + indirect_calls.size()) > before;
            }
        }

        void visit_type_decl(TypeDeclNode &) override
        {
        }

        void visitFunctionCallExpr(FunctionCallExprNode &node) override
        {
            if (call_needs_fixpoint(node)) {
                calls.push_back({&node, module, body});
            }

            RecursiveVisitor::visitFunctionCallExpr(node);
        }

        void visit_indirect_call_expr(IndirectCallExprNode &node) override
        {
            if (!call_is_terminal(node.settlement)) {
                indirect_calls.push_back({&node, module, body});
            }

            RecursiveVisitor::visit_indirect_call_expr(node);
        }

        void visit_const_if(ConstIfNode &node) override
        {
            value_edge(node.condition);
            statement_edge(taken_const_if_arm(node));
        }
    };

}

bool body_is_dormant(const FunctionDeclNode &fn)
{
    return fn.body_dormant;
}

bool function_is_fixpoint_open(const FunctionDeclNode &fn)
{
    return !fn.is_generic() && region_accepts_mutation(fn.region_state) && !body_is_dormant(fn);
}

bool function_needs_typing(const FunctionDeclNode &fn)
{
    return !fn.is_generic() && !body_is_dormant(fn);
}

bool function_is_settled(const FunctionDeclNode &fn)
{
    return fn.region_state == RegionState::t_owned && !fn.live_calls_pending;
}

bool body_is_pending(ScopeNode &scope)
{
    BodyPending walk;
    BodyPending::InFlight hold(walk.visiting, &scope);
    scope.accept(walk);
    return walk.pending;
}

bool body_is_pending(FunctionDeclNode &fn)
{
    if (fn.body == nullptr || fn.body_concrete || fn.region_state == RegionState::t_owned) {
        return false;
    }

    const bool pending = body_is_pending(*fn.body);

    if (!pending) {
        fn.body_concrete = true;
    }

    return pending;
}

void visit_semantic_roots(
    Module &module,
    void *ctx,
    void (*on_file)(void *ctx, File &file, ScopeNode &root)
)
{
    for (File &file : module.files()) {
        if (file.root == nullptr) {
            continue;
        }

        on_file(ctx, file, *file.root);
    }
}

void accept_semantic_roots(Module &module, Visitor &visitor, File *&current_file)
{
    for_each_semantic_root(module, [&](File &file, ScopeNode &root) {
        current_file = &file;
        root.accept(visitor);
    });
}

void accept_semantic_roots(Module &module, Visitor &visitor)
{
    File *ignored = nullptr;
    accept_semantic_roots(module, visitor, ignored);
}

LiveCalls live_calls(Bundle &bundle)
{
    CollectLiveCalls walk;

    for (auto &module_ptr : bundle.modules) {
        walk.module = module_ptr.get();
        accept_semantic_roots(*module_ptr, walk);
    }

    return LiveCalls{ std::move(walk.calls), std::move(walk.indirect_calls) };
}

};
