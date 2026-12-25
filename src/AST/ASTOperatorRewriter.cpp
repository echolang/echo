#include "AST/ASTOperatorRewriter.h"

#include "AST/ASTFile.h"
#include "AST/ASTRegion.h"
#include "AST/ASTArrayLiteral.h"
#include "AST/ASTCollectionLiteral.h"
#include "AST/ASTMapLiteral.h"
#include "AST/ASTCollectionLiteralExpansion.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTDetach.h"
#include "AST/ASTIssue.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTNullability.h"
#include "AST/GuardNode.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTVariadic.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTSourceToken.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/ForeachNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/OperatorNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/TypeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/WhileStatementNode.h"
#include "AST/ForStatementNode.h"
#include "AST/LoopControlNode.h"
#include "AST/MatchExprNode.h"
#include "AST/TemporaryBindExprNode.h"

#include <cassert>
#include <stdexcept>
#include <fmt/core.h>
#include <utility>

namespace AST
{

OperatorRewriter::OperatorRewriter(Bundle &bundle)
    : RecursiveVisitor(WrittenTypes::t_passed_over), _bundle(bundle), _collector(bundle.collector)
{
}

CodeRef OperatorRewriter::code_ref_for(const TokenReference &token)
{
    return CodeRef{_current_module, token.make_slice()};
}

bool OperatorRewriter::run_round()
{
    _changed = false;

    for (auto &module_ptr : _bundle.modules) {
        _current_module = module_ptr.get();

        for_each_semantic_root(*module_ptr, [&](File &file, ScopeNode &root) {
            // the file root's own numbering. a function numbers its own, the locality
            // OwnershipPass::_temporary_count has - see visitFunctionDecl. a round that hoists nothing
            // new leaves the numbering exactly where the round that did put it, because a decided
            // literal is never hoisted twice
            _hoist_count = 0;
            _current_file = &file;
            _current_function = nullptr;
            root.accept(*this);
        });
    }

    // **once for the round, not once per discard** - see _detached. nothing between a rewrite and here
    // reads NodeCollection::of_type: this walk goes through scope children, and the sweep that still cares -
    // TypeLowering::build_function_maps - is codegen. Monomorphizer::snapshot_calls walks the live tree.
    // finalize() calls this, so the flush covers that pass too
    _detached.flush(_bundle);

    return _changed;
}

void OperatorRewriter::finalize()
{
    // one more round, rather than a sweep over `nodes.of_type<ArrayLiteralExprNode>()`: a round
    // inherits visitFunctionDecl's generic-body skip, so a literal inside a template nothing
    // instantiated is not blamed for a destination that was never going to be substituted - and it
    // sees only literals a scope still holds, where a sweep would see detached ones forever
    _finalizing = true;
    run_round();
    _finalizing = false;
}

FunctionCallExprNode &OperatorRewriter::build_operator_call(
    const std::string &spelling,
    OpFixity fixity,
    const TokenReference &at,
    std::vector<ExprNode *> operands
)
{
    auto &call = build_operator_call_node(
        *_current_module,
        _collector,
        spelling,
        fixity,
        at,
        std::move(operands)
    );

    _changed = true;

    return call;
}

void OperatorRewriter::widen_binary_operands(BinaryExprNode &bin)
{
    // **the post-parse moment of the parser's binary reconciliation** - the rule itself is
    // AST::reconcile_binary_operands', shared with Parser::parse_binary_expr.
    //
    // the parser can only reconcile operands whose type it knows *then*. a declaration typed by a later
    // pass misses it entirely - `foreach ($a as $i => $x) { if ($i == 0) ... }` is the shape that made
    // this reachable, since `$i` has no type until AST::ForeachLowering reads the key contract off the
    // cursor, by which point the literal has long since defaulted to int32.
    //
    // the failure mode was codegen asserting on `Both operands to ICmp instruction are not of the same
    // type`, which names neither the loop nor the comparison. this pass is the right owner of the second
    // moment: its header states it exists for "operand syntax whose meaning depends on a type this
    // fixpoint is still deciding", and a binary expression whose operands only now have types is that
    if (bin.lhs == nullptr || bin.rhs == nullptr) {
        return;
    }

    // **a shift has nothing to reconcile**, and this is the site where getting that wrong was invisible:
    // BinaryExprNode::result_type() answers the left operand for one now, so the void gate below no
    // longer invites this - but the gate is the *symptom*, and the rule belongs where the rule is asked.
    // A count widened to meet the value, or the value widened to meet the count, is a shift performed at
    // a type nobody wrote
    if (bin.op_node != nullptr && !binary_reconciles_operands(bin.op_node->op)) {
        return;
    }

    // **an address is never a width to reconcile.** pointer arithmetic and pointer comparison each have
    // their own arm in BinaryExprNode::result_type(), and a cast inserted here would convert the address
    // itself to an integer - which is what `string::view($this->bytes:$ + $from, $len)` turns into if this
    // exits any later. asked of the *nullable* half, because this pass runs ahead of AST::PointerAdjuster
    // and a borrow still reads as a pointer here - and a `const usize&` foreach element compared to a
    // literal is that borrow, not an address. `ptr<T>` is the skip; `T&` is a number once it is read
    const ValueType raw_left = bin.lhs->result_type();
    const ValueType raw_right = bin.rhs->result_type();

    if ((raw_left.is_pointer() && raw_left.is_nullable())
        || (raw_right.is_pointer() && raw_right.is_nullable())) {
        return;
    }

    // asked before the operand types, because it is the cheap half and it is false for all but a
    // handful of nodes: already reconciled - by the parser, or by an earlier round of this.
    //
    // an unknown answer is what "not reconciled" looks like from the outside; anything else is either
    // not ready yet or not this function's business, since a class and a nullable both have their own
    // arms in BinaryExprNode::result_type() and never reach an unknown answer through width alone
    //
    // **a comparison is the one shape that answer cannot speak for**, and it has to be asked separately:
    // it is a `bool` whatever it compared, so a `usize` against an `int32` literal looks perfectly
    // reconciled from the outside while codegen still gets two widths. That is the very case the header
    // above describes - `$i == 0` over a `foreach` key - and it reached codegen's
    // "Both operands to ICmp instruction are not of the same type" for as long as the gate was the
    // result type alone
    const bool is_comparison = bin.op_node != nullptr && bin.op_node->op != nullptr
        && bin.op_node->op->is_comparison();

    if (!is_comparison && !is_undetermined_type(bin.result_type())) {
        return;
    }

    // **the rule is AST::reconcile_binary_operands', in one place with the parser's.** a second
    // copy here would not know which side *knows* what it is - so a literal's default would cast
    // the typed operand beside it down to meet it
    const BinaryReconciliation reconciled = reconcile_binary_operands(
        bin.op_node != nullptr ? bin.op_node->op : nullptr,
        bin.lhs,
        bin.rhs,
        _current_module->nodes
    );

    report_binary_reconciliation(_collector, _current_module, reconciled);

    if (reconciled.result == BinaryReconciliation::Result::t_refused) {
        // no `_changed`: nothing moved, and the identical sentence at the identical token is what
        // Collector::collect_issue de-duplicates on, so a later round reporting again is a no-op
        return;
    }

    if (reconciled.result == BinaryReconciliation::Result::t_unchanged) {
        return;
    }

    bin.lhs = reconciled.lhs;
    bin.rhs = reconciled.rhs;

    _changed = true;
}

bool OperatorRewriter::require_integer_index(IndexExprNode &index_expr, const ValueType &base_type)
{
    ExprNode *index = index_expr.indices[0];
    if (index == nullptr) {
        return false;
    }

    // one auto-deref, the same peel a value-position read does. a borrow of an integer is an
    // integer index; a nullable pointer is not, because reading through an absent address is
    // something the program has to say
    const ValueType index_type = value_type_of(index->result_type());
    if (is_undetermined_type(index_type)) {
        index_expr.resolution_decided = false;
        return false;
    }

    if (index_type.is_integer_type()) {
        return true;
    }

    _collector.collect_issue<Issue::GenericError>(
        code_ref_for(location_of_expression(index)),
        fmt::format(
            "'{}' is indexed by an integer, not a '{}'",
            base_type.get_type_desciption(),
            index_type.get_type_desciption()
        )
    );
    return false;
}

void OperatorRewriter::resolve_index(IndexExprNode &index_expr)
{
    if (index_expr.resolution_decided || index_expr.base == nullptr) {
        return;
    }

    // the node owns this question - see AST::IndexExprNode::indexed_base_type, whose other
    // asker is result_type(). one answer, so "is this a pointer index" cannot be decided twice
    const ValueType base_type = index_expr.indexed_base_type();

    // nothing to decide yet. a type parameter is substituted by a later round, and an unsettled call
    // answers unknown - both are "ask again", not "wrong"
    if (is_undetermined_type(base_type)) {
        return;
    }

    index_expr.resolution_decided = true;

    // **`$a[]` cannot be read.** it names the slot after the last one, and nothing has put a value
    // there - so a read would hand back whatever the buffer happened to hold. the two positions that
    // *bind* the slot instead of reading it are legal, and the parser recorded which this is
    if (index_expr.is_append() && !index_expr.slot_is_bound) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(index_expr.token_bracket),
            "'$a[]' names the slot after the last one, so there is nothing there to read. Write to "
            "it ('$a[] = ...'), borrow it ('&$a[]'), or index an existing element."
        );
        return;
    }

    // **a raw pointer, and the one spelling of it is `$p:$[n]`.** every operation on an address goes
    // through `:$` - comparison, arithmetic, casting - and indexing was the one hole in that rule
    //. closing it is what lets a bare `[` mean exactly one thing: ask the container.
    // ConstantData is already the table's address (`ptr<const E>`), so `T[$i]` on an interned
    // constant GEPs without a written `:$`
    if (base_type.is_pointer()) {
        const bool interned_table = index_expr.base != nullptr
            && index_expr.base->get_node_type() == NodeType::n_expr_constant_data;

        if (!index_expr.base_was_peeled && !interned_table) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(index_expr.token_bracket),
                fmt::format(
                    "'{}' is a pointer, and a pointer is indexed through ':$' - write '$p:$[...]'. "
                    "An unqualified '[' asks a collection for one of its elements.",
                    base_type.get_type_desciption()
                )
            );
            return;
        }

        if (index_expr.indices.size() != 1) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(index_expr.token_bracket),
                fmt::format(
                    "a pointer takes exactly one index, but {} were written. Several indices are an "
                    "element contract a collection declares, not address arithmetic.",
                    index_expr.indices.size()
                )
            );
            return;
        }

        if (!require_integer_index(index_expr, base_type)) {
            return;
        }

        // decided, and the existing GEP arm in the codegen is the answer. nothing to rewrite
        return;
    }

    // `T[N]` is indexed by the language, the way a pointer is: a typed GEP, no operator.
    // bounds belong on `fixed_array`'s operators; this is the storage primitive
    if (base_type.is_inline_array()) {
        if (index_expr.is_append()) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(index_expr.token_bracket),
                fmt::format(
                    "'{}' has a fixed length, so '$a[] =' cannot grow it. Index an existing element.",
                    base_type.get_type_desciption()
                )
            );
            return;
        }

        if (index_expr.indices.size() != 1) {
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(index_expr.token_bracket),
                fmt::format(
                    "an inline array takes exactly one index, but {} were written.",
                    index_expr.indices.size()
                )
            );
            return;
        }

        if (!require_integer_index(index_expr, base_type)) {
            return;
        }

        return;
    }

    if (!base_type.has_complex_type()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(index_expr.token_bracket),
            fmt::format("'{}' cannot be indexed.", base_type.get_type_desciption())
        );
        return;
    }

    // **the guard rail behind resolve_index_write.** that rewrite can only run from a scope's child list,
    // because AST::RecursiveVisitor::statement_edge descends into a statement and never replaces one - so
    // it depends on every AssignNode being a scope child, which every producer does satisfy today.
    //
    // where that stops being true this arm is what says so. reaching here with an `=` behind the bracket
    // and a declared write contract means the rewrite never got its turn, and building the read call would
    // compile the program into an insert that *asserts* instead - the exact shape of silent failure
    // CLAUDE.md's "a transient node owes two arms" trap describes. reported as a compiler bug, the way
    // TypeChecker::visit_addr_of_expr reports a temporary nothing gave a slot
    if (index_expr.is_assignment_target
        && declares_index_write(_collector, base_type, index_expr.indices.size(), current_reach())) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(index_expr.token_bracket),
            fmt::format(
                "compiler bug: '{}' declares an element-write contract and this bracket has an '=' behind "
                "it, but the write was never rewritten - the assignment is not a scope's statement. See "
                "AST::OperatorRewriter::resolve_index_write.",
                base_type.get_type_desciption()
            )
        );
        return;
    }

    // asked of the one owner, the mirror of index_write_operator_name() above - so "which name does a
    // bracket register under" has one answer per contract rather than one per asker
    const std::string &decorated_name = index_operator_name();

    // **is there an element contract at all?** asked ahead of building the call, because "this type
    // has none" and "none of the ones it has fits" are different things to say and only the first is
    // answerable without an overload set. the second is the ordinary NoMatchingOverload the
    // finalizing sweep reports, in the operator's own words
    const auto candidates = _collector.functions.overloads(
        decorated_name,
        _collector.namespaces.root(),
        current_reach()
    );

    if (candidates.empty()) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(index_expr.token_bracket),
            fmt::format(
                "'{}' has no element contract, so it cannot be indexed. Declare one, e.g. "
                "'operator ({}& $c)[usize $i] : ...'.",
                base_type.get_type_desciption(), base_type.get_type_desciption()
            )
        );
        return;
    }

    // the container is the first operand and the indices follow, which is the order the declaration
    // writes them in: `operator (array<T>& $a)[usize $i]`. the receiver is *not* addressed here - the
    // parameter is a borrow, and AST::CallResolver inserts the address-of a borrow parameter wants,
    // exactly as it does for every other call
    std::vector<ExprNode *> operands;
    operands.reserve(index_expr.indices.size() + 1);
    operands.push_back(index_expr.base);
    for (auto *index : index_expr.indices) {
        operands.push_back(index);
    }

    index_expr.element_call = &build_operator_call(
        OperatorRegistry::bracket_spelling(),
        OpFixity::t_index,
        index_expr.token_bracket,
        std::move(operands)
    );

    // **the operands now belong to the call.** left here as well they would have two parents, and
    // AST::PointerAdjuster rewrites edges in place - so each one would collect a second deref
    index_expr.base = nullptr;
    index_expr.indices.clear();
}

void OperatorRewriter::resolve_index_write(ScopeNode &scope, size_t index)
{
    Node *statement = scope.children[index].node();

    if (statement == nullptr || statement->get_node_type() != NodeType::n_assign) {
        return;
    }

    auto *assign = static_cast<AssignNode *>(statement);

    if (assign->target == nullptr
        || assign->target->get_node_type() != NodeType::n_expr_index
        || assign->value_expr == nullptr) {
        return;
    }

    auto *bracket = static_cast<IndexExprNode *>(assign->target);

    // already decided - as a read by resolve_index, or as a write by an earlier round
    if (bracket->resolution_decided || bracket->base == nullptr) {
        return;
    }

    // the node owns this question, and asking it here is the *same* ask resolve_index makes one step
    // later - see the header for why the two must not be split across a round
    const ValueType base_type = bracket->indexed_base_type();

    // nothing to decide yet: a type parameter a later round substitutes, an unsettled call. deliberately
    // left unmarked, so resolve_index does not decide either and body_is_concrete keeps saying no
    if (is_undetermined_type(base_type)) {
        return;
    }

    // a pointer index and an unindexable type are resolve_index's arms, and its wordings. a second
    // answer here would be a second message for one refusal
    if (base_type.is_pointer() || !base_type.has_complex_type()) {
        return;
    }

    if (!declares_index_write(_collector, base_type, bracket->indices.size(), current_reach())) {
        return;
    }

    // **a `const` container has no write contract to reach**, and this is where that is said. left to the
    // call, it would come back as "no overload of 'operator []=' accepts these arguments" with a candidate
    // list - true, and useless beside the message every other const write gets. the wording is
    // TypeChecker::check_const_target's, because it is the same refusal one pass earlier
    if (base_type.is_const()) {
        _collector.collect_issue<Issue::ConstViolation>(
            code_ref_for(assign->token_assign),
            fmt::format(
                "cannot write to an element of '{}' - it is const, and the element contract that writes "
                "takes the container as a mutable borrow",
                base_type.get_type_desciption()
            )
        );

        bracket->resolution_decided = true;
        return;
    }

    // **the container has to have storage the write can reach.** as an assignment target this was
    // AST::OwnershipPass's MaterializationScope refusal; as a call operand a temporary would merely be
    // bound for the statement, and the write would land in a container destroyed at the end of it.
    //
    // asked through the predicate OwnershipPass and TypeChecker already share, so there is no second
    // reading of "does this operand need storage minted for it". deliberately *not*
    // `!is_place_expression`: a call returning `map<K, V>&` is materializable too, and
    // `$maps->at(0)[$k] = $v` writes through a borrow into storage somebody else owns
    if (borrow_operand_needs_storage(*bracket->base)) {
        _collector.collect_issue<Issue::GenericError>(
            code_ref_for(bracket->token_bracket),
            fmt::format(
                "'{}' has no storage of its own, so writing to one of its elements would be lost - the "
                "value is destroyed at the end of this statement. Bind it to a variable first.",
                base_type.get_type_desciption()
            )
        );

        bracket->resolution_decided = true;
        return;
    }

    // the container, then the indices, then the value - the order the declaration writes its three
    // operand lists in. the receiver is *not* addressed here: the parameter is a borrow, and
    // AST::CallResolver inserts the address-of a borrow parameter wants, exactly as it does for the
    // borrowing bracket and for every other call
    std::vector<ExprNode *> operands;
    operands.reserve(bracket->indices.size() + 2);
    operands.push_back(bracket->base);
    for (auto *bracket_index : bracket->indices) {
        operands.push_back(bracket_index);
    }
    operands.push_back(assign->value_expr);

    auto &call = build_operator_call(
        OperatorRegistry::bracket_spelling(),
        OpFixity::t_index_write,
        bracket->token_bracket,
        std::move(operands)
    );
    call.fills_literal = assign->fills_literal;

    // **release what is kept, before collecting what is going.** every operand belongs to the call now,
    // and AST::forget_subtree's collector is total by construction - so an operand still hanging off the
    // assignment or the bracket would be forgotten with them, and forgetting a node the tree still holds
    // is a symbol nothing declares. AST::ConstFolding::splice nulls the arm it keeps for the same reason
    bracket->base = nullptr;
    bracket->indices.clear();
    assign->value_expr = nullptr;

    // and decided, so nothing asks again about a node that is leaving
    bracket->resolution_decided = true;

    // **the old value's teardown cannot have been decided yet**, and the reason is the round order rather
    // than luck: body_is_concrete answers false while this bracket is undecided, so AST::OwnershipPass
    // has not walked this body. asserted rather than commented, because forgetting a `teardown_old` scope
    // would silently un-emit the destructor calls inside it
    assert(assign->teardown_old == nullptr && !assign->releases_old
        && "an index write is rewritten before ownership has walked the body");

    // `target` deliberately still points at the bracket: the bracket is what is going away, and the
    // collecting walk has to reach it
    _detached.collect(*assign);

    scope.children[index] = make_ref(call);
}

ExprNode *OperatorRewriter::rewrite_value_edge(ExprNode *expr)
{
    if (expr == nullptr) {
        return nullptr;
    }

    // a collection literal reaching here is one no *statement* claimed - visitVarDecl and
    // visit_assign hand theirs to CollectionLiteralExpansion::expand_statement and do not
    // descend into them. so this is a literal in an expression position: an argument, which a
    // destination can type, or a position nothing will ever type
    //
    // **a variadic pack is the one bracket that is not a collection**, so it is left alone by the
    // question rather than by the state: `expansion_decided` says "the rewriter is finished with this
    // one", which a pack also happens to be, and resting the C variadic path on that coincidence puts
    // it one re-reading of a three-state flag away from being expanded into an `array<E>` and appends
    if (variadic_pack_of(expr) != nullptr) {
        return expr;
    }

    if (collection_literal_of(expr) != nullptr) {
        CollectionLiteralExpansion expansion(
            *_current_module,
            _collector,
            _current_file,
            _finalizing,
            _hoist_count,
            _detached
        );

        if (ExprNode *place = expansion.expand_expression(expr, _hoisted)) {
            _changed = true;
            return place;
        }

        return expr;
    }

    expr->accept(*this);

    return resolve_builtin_operator(expr);
}

ExprNode *OperatorRewriter::resolve_builtin_operator(ExprNode *expr)
{
    // **the parser's own decision, re-asked.** `parse_binary_expr` chooses between a declared
    // operator and the built-in arms by asking AST::binary_has_builtin_meaning, and in a template
    // body the operands are a bare `T` - which that predicate is deliberately non-committal about,
    // so the built-in path wins and a BinaryExprNode is what the body keeps. cloning does not
    // re-parse, so the substituted body still holds it.
    //
    // the same predicate and the same operand normalizer, so this is a second *moment*, not a second
    // rule. a node that legitimately has a built-in meaning answers true here exactly as it did at
    // parse time and is left alone, which is what makes this self-guarding: the only nodes it
    // rewrites are the ones the parser could not have
    if (expr->get_node_type() == NodeType::n_expr_binary) {
        auto *bin = static_cast<BinaryExprNode *>(expr);

        if (bin->op_node == nullptr || bin->op_node->op == nullptr
            || !bin->op_node->op->has_fixity(OpFixity::t_infix)
            || (bin->lhs != nullptr && expression_produces_no_value(*bin->lhs))
            || (bin->rhs != nullptr && expression_produces_no_value(*bin->rhs))
            || binary_has_builtin_meaning(
                bin->op_node->op,
                parse_time_operand(bin->lhs),
                parse_time_operand(bin->rhs)
            )) {
            return expr;
        }

        return &build_operator_call(
            bin->op_node->op->spelling,
            OpFixity::t_infix,
            bin->op_node->token_literal,
            {bin->lhs, bin->rhs}
        );
    }

    if (expr->get_node_type() == NodeType::n_expr_unary) {
        auto *un = static_cast<UnaryExprNode *>(expr);

        // a unary node keeps its token rather than an OperatorNode, so the symbol is looked up the
        // way Parser::parse_prefix_unary looks it up - one registry, one answer
        const Operator *op = _collector.operators.get_operator(un->token_operator);

        if (op == nullptr || !op->has_fixity(OpFixity::t_prefix)
            || unary_has_builtin_meaning(op, parse_time_operand(un->expr))) {
            return expr;
        }

        return &build_operator_call(
            op->spelling,
            OpFixity::t_prefix,
            un->token_operator,
            {un->expr}
        );
    }

    return expr;
}

// ---- the arms that are not the base's default -------------------------------------------------

void OperatorRewriter::visitScope(ScopeNode &node)
{
    // **the list is the statement this walk is inside, and a nested visitScope must not see it.**
    // visit_guard fills `_hoisted` from the subject then walks the else arm; without this swap
    // `$__litN` lands in the else while gen_guard evaluates the subject first
    std::vector<NodeReference> incoming;
    incoming.swap(_hoisted);

    // the base already walks children by index, but the literal expansion has to run *before* the
    // child is rewritten - so the constructor and the appends it produces are walked by this same
    // pass rather than waiting a round. that ordering is this pass's, so the loop is too
    CollectionLiteralExpansion expansion(
        *_current_module,
        _collector,
        _current_file,
        _finalizing,
        _hoist_count,
        _detached
    );

    for (size_t i = 0; i < node.children.size(); i++) {
        // **ahead of both the literal expansion and the descent**, and see resolve_index_write for why
        // each of those orderings is the content rather than a preference: after the descent the bracket
        // has already been decided a read, and after the expansion a literal right-hand side is reported
        // against a destination this rewrite was about to remove
        resolve_index_write(node, i);

        // statement-level hoists are placed *before* the descent, so `_hoisted` is empty going in and
        // a nested block cannot steal them. sibling insertion shifts this statement down; the loop
        // then walks the hoists and the original in later iterations, so there is no index patch
        if (expansion.expand_statement(node, i, _hoisted)) {
            _changed = true;
        }

        if (!_hoisted.empty()) {
            assert_region_accepts_mutation(_current_function, _current_file);
            place_collection_literal_hoists(node, i, *_current_module, _hoisted);
        }

        // saved around the descent, because a nested block runs this very loop: a literal hoisted
        // inside it belongs to *its* statement
        std::vector<NodeReference> outer;
        outer.swap(_hoisted);

        const bool was_in_statement = _in_scope_statement;
        _in_scope_statement = true;
        statement_edge(node.children[i].node());
        _in_scope_statement = was_in_statement;

        if (!_hoisted.empty()) {
            assert_region_accepts_mutation(_current_function, _current_file);
            place_collection_literal_hoists(node, i, *_current_module, _hoisted);
        }

        _hoisted.swap(outer);
    }

    // a leftover is a hoist this scope produced and then never placed: the per-child plant empties the list
    assert(_hoisted.empty() && "a collection-literal hoist outlived the statement that produced it");
    _hoisted.swap(incoming);
}

void OperatorRewriter::visitFunctionDecl(FunctionDeclNode &node)
{
    if (!function_needs_typing(node)) {
        return;
    }

    walk_unless_quiet(node, node.operators_quiet, [&]() {
        const bool changed_before = std::exchange(_changed, false);

        FunctionDeclNode *enclosing = _current_function;
        _current_function = &node;

        // per body, so a sibling that grows a literal, or is not walked at all, cannot renumber this one
        const size_t enclosing_count = std::exchange(_hoist_count, 0);

        // param defaults are not a visitScope child: a hoist left in `_hoisted` would plant on the
        // file root, and the function would read a `$__lit` it never allocated
        const bool was_in_statement = _in_scope_statement;
        _in_scope_statement = false;
        RecursiveVisitor::visitFunctionDecl(node);
        _in_scope_statement = was_in_statement;
        _hoist_count = enclosing_count;
        _current_function = enclosing;

        const bool changed_here = _changed;
        _changed = _changed || changed_before;
        return changed_here;
    });
}

void OperatorRewriter::visit_type_decl(TypeDeclNode &node)
{
    // property defaults are the same hole as param defaults: walked from the type declaration,
    // not from a scope child
    const bool was_in_statement = _in_scope_statement;
    _in_scope_statement = false;
    RecursiveVisitor::visit_type_decl(node);
    _in_scope_statement = was_in_statement;
}

void OperatorRewriter::visitVarDecl(VarDeclNode &node)
{
    // a collection literal initializer belongs to the enclosing scope, which has already had its
    // turn at it above - descending here would report it as an expression in a position that cannot
    // hold one
    if (CollectionLiteralExprNode *literal = collection_literal_of(node.init_expr)) {
        if (!node.has_type() || is_undetermined_type(node.type())) {
            settle_first_entry(*literal);
        }

        return;
    }

    RecursiveVisitor::visitVarDecl(node);
}

void OperatorRewriter::settle_first_entry(CollectionLiteralExprNode &literal)
{
    const auto settle = [&](ExprNode *&entry) {
        if (CollectionLiteralExprNode *inner = collection_literal_of(entry)) {
            settle_first_entry(*inner);
        }
        else if (entry != nullptr && is_undetermined_type(value_result_type(*entry))) {
            bind_value_if_hoisted(entry, literal.token_bracket);
        }
    };

    if (ArrayLiteralExprNode *array = array_literal_of(&literal)) {
        if (!array->elements.empty()) {
            settle(array->elements.front());
        }
    }
    else if (MapLiteralExprNode *map = map_literal_of(&literal)) {
        if (!map->entries.empty()) {
            settle(map->entries.front().key);
            settle(map->entries.front().value);
        }
    }
}

void OperatorRewriter::visit_assign(AssignNode &node)
{
    statement_edge(node.target_bind);
    value_edge(node.target);

    // as for a declaration above: the scope owns a collection literal on the right-hand side
    if (!collection_literal_of(node.value_expr)) {
        value_edge(node.value_expr);
    }

    statement_edge(node.teardown_old);
}

void OperatorRewriter::bind_value_if_hoisted(ExprNode *&expr, const TokenReference &at)
{
    bind_value_if_hoisted(expr, &at);
}

void OperatorRewriter::bind_value_if_hoisted(ExprNode *&expr, const TokenReference *at)
{
    std::vector<NodeReference> enclosing;
    enclosing.swap(_hoisted);
    value_edge(expr);

    if (!_hoisted.empty()) {
        if (at == nullptr) {
            if (!_hoisted.front().has()) {
                throw std::runtime_error("hoist entry has no node");
            }

            at = source_token_of(*_hoisted.front().node());
        }

        if (at == nullptr) {
            throw std::runtime_error("hoist with no token to bind at");
        }

        expr = bind_expression_hoists(expr, *at);
    }

    _hoisted.swap(enclosing);
}

void OperatorRewriter::visitBinaryExpr(BinaryExprNode &node)
{
    value_edge(node.lhs);

    const bool skips = node.op_node != nullptr && node.op_node->op != nullptr
        && binary_skips_rhs(node.op_node->op->type);

    if (skips) {
        // `&&` / `||` skip the right operand. wrapping the RHS's hoists in a TemporaryBind keeps
        // construction on the path that runs; hoisting to the statement would build it on the skipped one
        bind_value_if_hoisted(node.rhs, node.op_node->token_literal);
    }
    else {
        value_edge(node.rhs);
    }

    widen_binary_operands(node);
}

void OperatorRewriter::visitWhileStatement(WhileStatementNode &node)
{
    // the condition runs every iteration. planting `$__lit` above the `while` would build it once
    const TokenReference *at = node.token_while ? &*node.token_while
        : (node.condition != nullptr ? source_token_of(*node.condition) : nullptr);

    bind_value_if_hoisted(node.condition, at);
    statement_edge(node.loop_scope);
}

void OperatorRewriter::visit_for_statement(ForStatementNode &node)
{
    bind_value_if_hoisted(node.condition, node.token_for);
    statement_edge(node.loop_scope);
    // the step is a ScopeNode: visitScope plants inside it, so the array is rebuilt each iteration
    statement_edge(node.step);
}

ExprNode *OperatorRewriter::upgrade_optional_operand(ExprNode *operand, const TokenReference &at)
{
    ExprNode *upgraded = optional_operand_of(operand, *_current_module, at);

    if (upgraded != operand) {
        _changed = true;
    }

    return upgraded;
}

void OperatorRewriter::visit_guard(GuardNode &node)
{
    RecursiveVisitor::visit_guard(node);

    // `tested()` / `set_tested()`: the initializer stores the subject on the binding, the
    // statement form on `subject`. rewriting only `init_expr` left a substituted `weak<T>`
    // un-upgraded on the new spelling. behind a protocol's test it is the payload, which stays what it is
    if (node.presence_test == nullptr) {
        node.set_tested(upgrade_optional_operand(node.tested(), node.token));
    }
}

ExprNode *OperatorRewriter::bind_expression_hoists(ExprNode *expr, const TokenReference &at)
{
    if (_hoisted.empty() || expr == nullptr) {
        return expr;
    }

    assert_region_accepts_mutation(_current_function, _current_file);

    // resolve_index_write lives on visitScope, and the appends are AssignNodes until it runs
    auto &holder = _current_module->nodes.emplace_back<ScopeNode>();
    holder.children = std::move(_hoisted);
    _hoisted.clear();
    visitScope(holder);

    auto &bind = _current_module->nodes.emplace_back<TemporaryBindExprNode>(expr, at);

    for (auto &ref : holder.children) {
        if (ref.has_type<VarDeclNode>()) {
            bind.temporaries.push_back(ref.get_ptr<VarDeclNode>());
        } else {
            bind.statements.push_back(ref);
        }
    }

    holder.children.clear();
    _changed = true;
    return &bind;
}

bool OperatorRewriter::waiting_on_dest(ExprNode *expr) const
{
    CollectionLiteralExprNode *literal = collection_literal_of(expr);
    return literal != nullptr && !literal->bound_type.has_value() && !_finalizing;
}

void OperatorRewriter::visit_foreach(ForeachNode &node)
{
    // what a loop goes over is typed by itself alone
    const ExprNode *outside = std::exchange(_foreach_source, node.source);

    if (CollectionLiteralExprNode *literal = collection_literal_of(node.source); literal != nullptr && !literal->bound_type.has_value()) {
        settle_first_entry(*literal);
    }

    RecursiveVisitor::visit_foreach(node);
    _foreach_source = outside;
}

void OperatorRewriter::visitReturn(ReturnNode &node)
{
    if (waiting_on_dest(node.expr)) {
        statement_edges(node.unwind);
        return;
    }

    RecursiveVisitor::visitReturn(node);
}

void OperatorRewriter::visit_match(MatchExprNode &node)
{
    statement_edge(node.subject);

    for (MatchExprNode::Arm &arm : node.arms) {
        statement_edge(arm.scope);

        if (arm.value == nullptr || (&node != _foreach_source && waiting_on_dest(arm.value))) {
            continue;
        }

        // the subject's hoists belong to the enclosing statement; the arm's must not join them
        std::vector<NodeReference> enclosing;
        enclosing.swap(_hoisted);

        // IndexExpr is a place even before MatchResolution sets yields_a_place. wrapping the
        // whole arm would drop leftover hoists or phi a dangling address; wrap indices only
        if (is_place_expression(*arm.value) || node.arm_yields_address(arm)) {
            place_edge(arm.value);

            if (!_hoisted.empty()) {
                const TokenReference *at = _hoisted.front().has()
                    ? source_token_of(*_hoisted.front().node())
                    : nullptr;

                if (at == nullptr) {
                    at = &arm.token;
                }

                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(*at),
                    "an array literal fills storage, so it has to name it - write it as a "
                    "declaration's initializer or as an assignment to a variable."
                );
                arm.value = bind_expression_hoists(arm.value, arm.token);
            }
        } else {
            value_edge(arm.value);

            if (!_hoisted.empty()) {
                arm.value = bind_expression_hoists(arm.value, arm.token);
            }
        }

        _hoisted.swap(enclosing);
    }
}

void OperatorRewriter::visit_null_coalesce(NullCoalesceExprNode &node)
{
    // `$a ?? [1, 2]` evaluates its right side only when the left was null. wrap the RHS like `&&` / `||`
    value_edge(node.lhs);
    bind_value_if_hoisted(node.rhs, node.token);

    node.lhs = upgrade_optional_operand(node.lhs, node.token);
}

void OperatorRewriter::visit_optional_chain(OptionalChainExprNode &node)
{
    // base, then upgrade, then the marker, then the continuation. a late-typed base (`$a[0]`, a
    // pending call, a `foreach` binding) is settled by the base walk; the marker has to carry that
    // type before `->v` under it resolves. RecursiveVisitor walks both edges in one go, which is
    // the order that left `chainbase<[unknown]>` in the continuation
    value_edge(node.base);

    ExprNode *base = upgrade_optional_operand(node.base, node.token);

    if (base != node.base) {
        node.base = base;
        _changed = true;
    }

    // **the marker's stored type, every round.** a ChainBaseNode holds the base's non-null *value*
    // rather than an edge to the base, and clone only *substitutes* it - so a marker minted for a
    // bare `T` or `[unknown]` stays that until this write. chain_base_type_of is the one derivation
    if (node.chain_base != nullptr && node.base != nullptr) {
        const ValueType marker = chain_base_type_of(*node.base);

        if (!(marker == node.chain_base->type)) {
            node.chain_base->type = marker;
            _changed = true;
        }
    }

    bind_value_if_hoisted(node.continuation, node.token);

    // **the stored result type, refreshed every round.** it cannot be derived at the ask - wrapping a
    // payload with no null value of its own interns a layout and `result_type()` has no registry - so this
    // is where a continuation that has since become concrete reaches the node that answers for it. a
    // generic's `$box?->get()` is a bare `T` until the instance exists, and the round after that it is not
    const ValueType refreshed = optional_chain_result_type(node.continuation, _collector.type_registry);

    if (!(refreshed == node.result)) {
        node.result = refreshed;
        _changed = true;
    }
}

void OperatorRewriter::value_edges_except_untyped_collections(std::vector<ExprNode *> &arguments)
{
    for (ExprNode *&arg : arguments) {
        if (waiting_on_dest(arg)) {
            continue;
        }

        value_edge(arg);
    }
}

void OperatorRewriter::bind_call_arguments(
    std::vector<ExprNode *> &arguments,
    const TokenReference &at,
    bool hoist_into_call
)
{
    // a statement child leaves `$__lit` in `_hoisted` for visitScope
    if (_in_scope_statement && !hoist_into_call) {
        value_edges_except_untyped_collections(arguments);
        return;
    }

    for (ExprNode *&arg : arguments) {
        if (waiting_on_dest(arg)) {
            continue;
        }

        // a constructor init, a cloned default, and a TemporaryBind body have no sibling slot
        bind_value_if_hoisted(arg, at);
    }
}

void OperatorRewriter::visitFunctionCallExpr(FunctionCallExprNode &node)
{
    type_edges(node.explicit_type_args);
    bind_call_arguments(node.arguments, node.token_function_name, arguments_may_not_run(node));
}

void OperatorRewriter::visit_indirect_call_expr(IndirectCallExprNode &node)
{
    value_edge(node.callee);
    bind_call_arguments(node.arguments, node.token);
}

void OperatorRewriter::visit_index_expr(IndexExprNode &node)
{
    // **the operands before the bracket itself**: `$a[$b[0]]` has to decide the inner one before the
    // outer can read a type off it, which is what descending first gets. the base's own order is not
    // a second rule to keep in step with - `element_call` and the operands are never both present
    statement_edge(node.element_call);
    place_edge(node.base);

    // wrap each index so `$v[first([0])]` stays a place: the TemporaryBind is the index, not the arm
    for (ExprNode *&index : node.indices) {
        bind_value_if_hoisted(index, node.token_bracket);
    }

    resolve_index(node);
}

};
