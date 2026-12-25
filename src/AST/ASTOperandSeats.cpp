#include "AST/ASTOperandSeats.h"

#include "AST/ASTArgumentFit.h"
#include "AST/ASTBorrowFlow.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTClone.h"
#include "AST/ASTConstness.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTCopy.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTModule.h"
#include "AST/ASTNullability.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTQuietOperand.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTZeroValue.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/ForStatementNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/LoopControlNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/OperatorNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"
#include "Compiler/CompilerException.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <utility>

namespace AST
{

namespace
{
    // what goes out of the middle of an expression. a loop inside an arm ends its own
    struct LeavingFinder : public RecursiveVisitor
    {
        bool found = false;
        size_t loops = 0;

        void visitFunctionDecl(FunctionDeclNode &) override {}
        void visit_type_decl(TypeDeclNode &) override {}
        void visitReturn(ReturnNode &) override { found = true; }
        void visit_loop_control(LoopControlNode &) override { found |= loops == 0; }

        void visitWhileStatement(WhileStatementNode &node) override
        {
            loops++;
            RecursiveVisitor::visitWhileStatement(node);
            loops--;
        }

        void visit_for_statement(ForStatementNode &node) override
        {
            loops++;
            RecursiveVisitor::visit_for_statement(node);
            loops--;
        }
    };

    bool leaves(ExprNode &expr)
    {
        LeavingFinder finder;
        expr.accept(finder);
        return finder.found;
    }

    bool calls(ExprNode &expr)
    {
        struct Finder : public RecursiveVisitor
        {
            bool found = false;

            void visitFunctionCallExpr(FunctionCallExprNode &) override { found = true; }
            void visit_indirect_call_expr(IndirectCallExprNode &) override { found = true; }
        };

        Finder finder;
        expr.accept(finder);
        return finder.found;
    }

    ExprNode **under_casts(ExprNode **slot, bool only_implicit)
    {
        while ((*slot)->get_node_type() == NodeType::n_type_cast) {
            auto &cast = static_cast<TypeCastNode &>(**slot);

            if (cast.expr == nullptr || (only_implicit && !cast.is_implcit)) {
                break;
            }

            slot = &cast.expr;
        }

        return slot;
    }

    // is it a place, a number, and arithmetic over them, which only looks at the bytes of what it names
    struct ReadFinder : public RecursiveVisitor
    {
        bool only_reads = true;

        void look(ExprNode *expr)
        {
            if (expr == nullptr) {
                return;
            }

            switch (expr->get_node_type()) {
                case NodeType::n_literal:
                case NodeType::n_literal_float:
                case NodeType::n_literal_int:
                case NodeType::n_literal_bool:
                case NodeType::n_expr_static_property:
                case NodeType::n_varref:
                case NodeType::n_type_cast:
                case NodeType::n_expr_binary:
                case NodeType::n_expr_unary:
                case NodeType::n_expr_addrof:
                case NodeType::n_expr_deref:
                case NodeType::n_expr_peel:
                case NodeType::n_member_access:
                case NodeType::n_expr_generic_value:
                    expr->accept(*this);
                    return;

                case NodeType::n_expr_index:
                    if (static_cast<const IndexExprNode &>(*expr).element_call != nullptr) {
                        only_reads = false;
                        return;
                    }

                    expr->accept(*this);
                    return;

                default:
                    only_reads = false;
            }
        }

        ExprNode *rewrite_value_edge(ExprNode *expr) override
        {
            look(expr);
            return expr;
        }

        ExprNode *rewrite_place_edge(ExprNode *expr) override
        {
            look(expr);
            return expr;
        }
    };

    // a field is still there where a value is on its way, what a call or a match does with it is not known
    bool runs_something(ExprNode &expr)
    {
        ReadFinder finder;
        finder.look(&expr);
        return !finder.only_reads;
    }

    // the `match` a place starts at
    MatchExprNode *branch_of(ExprNode &expr)
    {
        for (ExprNode *place = &expr; place != nullptr; place = operand_node(*place).inner) {
            if (place->get_node_type() == NodeType::n_expr_match) {
                return static_cast<MatchExprNode *>(place);
            }
        }

        return nullptr;
    }

    PendingEdge edge_at(ExprNode **slot)
    {
        return PendingEdge{slot, nullptr, *slot};
    }
}

bool has_leaving_arm(ScopeNode &body)
{
    struct ArmFinder : public RecursiveVisitor
    {
        bool found = false;

        ArmFinder() : RecursiveVisitor(WrittenTypes::t_passed_over) {};

        void visitFunctionDecl(FunctionDeclNode &) override {}
        void visit_type_decl(TypeDeclNode &) override {}

        void visit_match(MatchExprNode &node) override
        {
            found = found || leaves(node);

            if (!found) {
                RecursiveVisitor::visit_match(node);
            }
        }
    };

    ArmFinder finder;
    body.accept(finder);
    return finder.found;
}

bool OperandSeats::names(ExprNode &expr, const VarDeclNode &root)
{
    struct Finder : public RecursiveVisitor
    {
        const VarDeclNode *root = nullptr;
        bool found = false;

        void visitVarRef(VarRefNode &node) override { found |= place_root_of(&node) == root; }
    };

    Finder finder;
    finder.root = &root;
    expr.accept(finder);
    return finder.found;
}

ExprNode *OperandSeats::place_of(VarDeclNode &decl)
{
    auto &var = _context.nodes.emplace_back<VarNode>(&decl, decl.token_varname);
    return &_context.nodes.emplace_back<VarRefNode>(&var);
}

bool OperandSeats::place_reads_what_goes(ExprNode &call, const std::vector<SeatedOperand> &operands) const
{
    const std::vector<Handover> taken = handovers_in(operands.back().edge.get(), &_context.stored);

    if (taken.empty()) {
        return false;
    }

    const BesideMove beside(_context.flow(), call);

    return std::any_of(operands.begin(), operands.end() - 1, [&](const SeatedOperand &operand) {
        return operand.edge.get() != nullptr && std::any_of(taken.begin(), taken.end(), [&](const Handover &one) {
            // a plain field of it still says the same, and is no place to read once the variable is gone
            return beside.reads(*operand.edge.get(), one)
                || (!operand.is_container && one.place.root != nullptr && names(*operand.edge.get(), *one.place.root));
        });
    });
}

std::vector<OperandSeats::SeatedOperand> OperandSeats::arguments_of(ExprNode &call)
{
    std::vector<SeatedOperand> operands;

    if (call.get_node_type() == NodeType::n_expr_indirect_call) {
        SeatedOperand callee;
        callee.edge = edge_at(&static_cast<IndirectCallExprNode &>(call).callee);
        callee.use = OperandUse::t_looked_at;
        callee.is_callee = true;
        operands.push_back(callee);
    }

    const FunctionDeclNode *callee = called_declaration(call);
    const bool is_print = call.get_node_type() == NodeType::n_expr_call
        && is_print_call(static_cast<const FunctionCallExprNode &>(call));
    std::vector<ExprNode *> &arguments = *call_arguments_of(call);
    operands.reserve(operands.size() + arguments.size());

    for (size_t i = 0; i < arguments.size(); i++) {
        SeatedOperand operand;
        operand.edge = PendingEdge{&arguments[i], nullptr, arguments[i]};

        if (arguments[i] != nullptr) {
            operand.wanted = is_print ? echo_printed_type_of(arguments[i]->result_type()) : called_parameter_type(call, i);

            const bool is_address = operand.wanted.is_pointer()
                || (is_undetermined_type(operand.wanted) && arguments[i]->result_type().is_pointer());

            operand.use = is_address ? OperandUse::t_lent : OperandUse::t_value;
            operand.is_edge = !argument_forwards(operand.wanted) && !is_address;
            operand.is_only_read = is_const_borrow(operand.wanted) || is_const_borrow(arguments[i]->result_type());
        }

        if (callee != nullptr && callee->is_member() && callee->has_receiver() && i == 0) {
            operand.is_consumed_receiver = !callee->receiver_consumed_paths.empty()
                || (callee->args[0] != nullptr && callee->args[0]->takes_ownership);
        }
        else if (callee != nullptr && i < callee->args.size() && callee->args[i] != nullptr) {
            operand.wants_move = callee->args[i]->takes_ownership;
        }

        operands.push_back(std::move(operand));
    }

    if (callee == nullptr || operands.empty() || callee->member_kind != MemberKind::t_operator) {
        return operands;
    }

    operands[0].is_container = is_index_operator(*callee);

    // `$c[$k] = $v` runs as `$a[$i] = $v` does. an entry of a literal is written key first
    if (callee->func_name() == index_write_operator_name() && !static_cast<const FunctionCallExprNode &>(call).fills_literal
        && !place_reads_what_goes(call, operands)) {
        operands.back().is_written = true;
        std::rotate(operands.begin(), operands.end() - 1, operands.end());
    }

    return operands;
}

std::vector<OperandSeats::SeatedOperand> OperandSeats::operands_of(ExprNode &node)
{
    std::vector<SeatedOperand> operands = written_operands_of(node);

    for (SeatedOperand &operand : operands) {
        if (ExprNode *expr = operand.edge.get()) {
            operand.kind = operand_kind(*expr, operand.use);
        }
    }

    return operands;
}

std::vector<OperandSeats::SeatedOperand> OperandSeats::written_operands_of(ExprNode &node)
{
    std::vector<SeatedOperand> operands;

    const auto look_at = [&](PendingEdge edge) {
        SeatedOperand operand;
        operand.edge = edge;
        operand.use = OperandUse::t_looked_at;
        operands.push_back(operand);
    };

    const auto read = [&](ExprNode **slot) {
        SeatedOperand operand;
        operand.edge = PendingEdge{slot, nullptr, *slot};
        operand.is_edge = true;
        operands.push_back(operand);
    };

    switch (node.get_node_type()) {
        case NodeType::n_expr_call:
            // what may not run at all is nothing to put ahead
            if (!arguments_may_not_run(static_cast<const FunctionCallExprNode &>(node))) {
                return arguments_of(node);
            }
            break;

        case NodeType::n_expr_indirect_call:
            return arguments_of(node);

        case NodeType::n_expr_index:
        {
            auto &index = static_cast<IndexExprNode &>(node);

            if (index.element_call != nullptr) {
                return arguments_of(*index.element_call);
            }

            look_at(edge_at(&index.base));

            for (ExprNode *&at : index.indices) {
                read(&at);
            }
            break;
        }

        case NodeType::n_expr_binary:
        {
            auto &binary = static_cast<BinaryExprNode &>(node);

            // an owner is compared where it is, anything else was read by then
            for (ExprNode **side : {&binary.lhs, &binary.rhs}) {
                if (*side == nullptr) {
                    continue;
                }

                if (moves_an_owner(value_result_type(**side))) {
                    look_at(edge_at(side));
                    operands.back().is_edge = side == &binary.rhs;
                    operands.back().is_only_read = true;
                }
                else {
                    read(side);
                }

                if (runs_in_part(node)) {
                    break;
                }
            }
            break;
        }

        case NodeType::n_expr_unary:
        {
            auto &unary = static_cast<UnaryExprNode &>(node);

            if (moves_an_owner(value_result_type(*unary.expr))) {
                look_at(edge_at(&unary.expr));
            }
            break;
        }

        case NodeType::n_expr_addrof:
            look_at(edge_at(&static_cast<AddrOfExprNode &>(node).operand));
            break;

        case NodeType::n_expr_deref:
            look_at(edge_at(&static_cast<DerefExprNode &>(node).operand));
            break;

        case NodeType::n_expr_peel:
            look_at(edge_at(&static_cast<PointerValueNode &>(node).operand));
            break;

        case NodeType::n_expr_instanceof:
            look_at(edge_at(&static_cast<InstanceOfExprNode &>(node).operand));
            break;

        case NodeType::n_expr_strong:
            look_at(edge_at(&static_cast<StrongExprNode &>(node).operand));
            break;

        case NodeType::n_member_access:
        {
            NodeReference &base = static_cast<MemberAccessNode &>(node).get_base_node();

            if (base.has() && base.is_expression_node()) {
                look_at(PendingEdge{nullptr, &base, base.unsafe_ptr<ExprNode>()});
            }
            break;
        }

        case NodeType::n_expr_optional_chain:
            look_at(edge_at(&static_cast<OptionalChainExprNode &>(node).base));
            break;

        case NodeType::n_expr_null_coalesce:
        {
            SeatedOperand operand;
            operand.edge = edge_at(&static_cast<NullCoalesceExprNode &>(node).lhs);
            operand.is_coalesced = true;
            operands.push_back(operand);
            break;
        }

        // a cast is looked through by whoever asks, and the way of a place by `seat_way`
        case NodeType::n_type_cast:

        // walked by the pass at an edge of their own: what is moved, captured, or runs in an arm
        case NodeType::n_expr_move:
        case NodeType::n_expr_closure:
        case NodeType::n_expr_match:
        case NodeType::n_expr_temp_bind:

        // written by the pass, over what it walked
        case NodeType::n_expr_retain:
        case NodeType::n_expr_class_alloc:

        // statements of their own by now
        case NodeType::n_string_interpolation:
        case NodeType::n_expr_array_literal:
        case NodeType::n_expr_map_literal:
        case NodeType::n_expr_const_ref:
        case NodeType::n_expr_const:

        // nothing in them
        case NodeType::n_null:
        case NodeType::n_literal:
        case NodeType::n_literal_float:
        case NodeType::n_literal_int:
        case NodeType::n_literal_bool:
        case NodeType::n_literal_string:
        case NodeType::n_varref:
        case NodeType::n_expr_static_property:
        case NodeType::n_expr_void:
        case NodeType::n_expr_chain_base:
        case NodeType::n_expr_function_ref:
        case NodeType::n_expr_generic_value:
        case NodeType::n_expr_constant_data:
            break;

        case NodeType::n_void:
        case NodeType::n_scope:
        case NodeType::n_operator:
        case NodeType::n_vardecl:
        case NodeType::n_const_decl:
        case NodeType::n_var:
        case NodeType::n_assign:
        case NodeType::n_type:
        case NodeType::n_release:
        case NodeType::n_func_decl:
        case NodeType::n_func_return:
        case NodeType::n_if_statement:
        case NodeType::n_const_if:
        case NodeType::n_guard:
        case NodeType::n_while_statement:
        case NodeType::n_for_statement:
        case NodeType::n_loop_control:
        case NodeType::n_foreach:
        case NodeType::n_namespace_decl:
        case NodeType::n_use_decl:
        case NodeType::n_type_alias:
        case NodeType::n_namespace:
        case NodeType::n_attribute:
        case NodeType::n_type_decl:
            throw Compiler::InternalCompilerException("the operands of a statement are asked for");
    }

    return operands;
}

void OperandSeats::settle(ExprNode &node, std::vector<SeatedOperand> &operands)
{
    ExprNode *call = &node;

    if (node.get_node_type() == NodeType::n_expr_index) {
        call = static_cast<IndexExprNode &>(node).element_call;
    }

    if (call != nullptr && call_arguments_of(*call) != nullptr) {
        settle_call(*call, operands);
    }
    else if (node.get_node_type() == NodeType::n_expr_binary && !operands.empty()) {
        settle_compared(static_cast<BinaryExprNode &>(node), operands[0]);
    }
}

void OperandSeats::settle_call(ExprNode &call, std::vector<SeatedOperand> &operands)
{
    const bool is_indirect = call.get_node_type() == NodeType::n_expr_indirect_call;

    // each with the operand it is in
    std::vector<std::pair<Handover, size_t>> taken;

    for (size_t i = 0; i < operands.size(); i++) {
        for (Handover &one : handovers_in(operands[i].edge.get(), &_context.stored)) {
            taken.emplace_back(std::move(one), i);
        }
    }

    for (Handover &one : handovers_by(call)) {
        taken.emplace_back(std::move(one), 0);
    }

    if (taken.empty()) {
        return;
    }

    const FunctionDeclNode *callee = called_declaration(call);
    const bool only_stores = (callee != nullptr && callee->declared_in.module != nullptr && callee->declared_in.module->compiler_supplied)
        || (!is_indirect && only_stores_arguments(static_cast<const FunctionCallExprNode &>(call)));

    const BesideMove beside(_context.flow(), call);

    for (size_t i = 0; i < operands.size(); i++) {
        SeatedOperand &seated = operands[i];
        ExprNode *expr = seated.edge.get();

        if (expr == nullptr) {
            continue;
        }

        // the place of a write is found once its value was worked out, as that of any assignment
        if (seated.is_container && operands[0].is_written) {
            ExprNode &place = expr->get_node_type() == NodeType::n_expr_addrof
                ? *static_cast<AddrOfExprNode *>(expr)->operand
                : *expr;

            for (const auto &[one, at] : taken) {
                if (at != i && !beside.outlives(place, one, true)) {
                    seated.keeping.refused = &one;
                    break;
                }
            }

            refuse(seated.keeping);
            continue;
        }

        Operand operand;
        operand.expr = expr;
        operand.wanted = seated.is_callee ? expr->result_type() : seated.wanted;
        operand.use = seated.use;
        operand.only_read = seated.is_callee || is_const_borrow(expr->result_type()) || is_const_borrow(operand.wanted);
        operand.is_receiver = !is_indirect && i == 0 && callee != nullptr && callee->has_receiver();
        operand.may_run_late = true;
        operand.slots_last = !seated.is_edge;
        operand.reader_only_stores = only_stores;

        for (const auto &[one, at] : taken) {
            if (at != i) {
                beside.settle(operand, one, at > i, seated.keeping);
            }
        }

        refuse(seated.keeping);
    }
}

void OperandSeats::refuse(Keeping &keeping)
{
    if (keeping.refused != nullptr) {
        _context.refuse(*keeping.refused);
        keeping = {};
    }
}

void OperandSeats::settle_compared(BinaryExprNode &node, SeatedOperand &lhs)
{
    const std::vector<Handover> taken = handovers_in(node.rhs, &_context.stored);

    if (taken.empty() || node.lhs == nullptr) {
        return;
    }

    Operand operand;
    operand.expr = node.lhs;
    operand.wanted = value_result_type(*node.lhs);
    operand.only_read = true;
    operand.use = lhs.use;
    operand.slots_last = !lhs.is_edge;

    for (const Handover &one : taken) {
        BesideMove(_context.flow(), node).settle(operand, one, true, lhs.keeping);
    }

    refuse(lhs.keeping);
}

bool OperandSeats::stays(const SeatedOperand &operand) const
{
    ExprNode *expr = strip_implicit_casts(operand.edge.get());

    if (expr == nullptr || operand.kind == OperandKind::t_quiet) {
        return true;
    }

    if (operand.use == OperandUse::t_value) {
        // refused where it is walked
        return is_place_expression(*expr)
            && (operand.wants_move || (operand.is_consumed_receiver && expr->get_node_type() != NodeType::n_varref));
    }

    if (expr->get_node_type() == NodeType::n_varref && expr->result_type().is_pointer()) {
        return !expr->result_type().is_nullable();
    }

    if (operand.use == OperandUse::t_looked_at) {
        return operand.kind == OperandKind::t_frame;
    }

    // storage behind a pointer is spelled out where it is taken or filled
    if (operand.is_consumed_receiver || (is_unaccounted_address(*expr) && branch_of(*expr) == nullptr && !calls(*expr))) {
        return true;
    }

    return operand.kind == OperandKind::t_frame;
}

bool OperandSeats::goes_as_well_later(const std::vector<SeatedOperand> &operands, size_t at)
{
    ExprNode *expr = operands[at].edge.get();

    if (expr->get_node_type() != NodeType::n_expr_move) {
        return false;
    }

    ExprNode *place = static_cast<MoveExprNode *>(expr)->operand;

    if (!is_in_the_frame(*place)) {
        return false;
    }

    const VarDeclNode *root = place_root_of(place);

    // one that names it is judged for what it reads of what is gone
    return root == nullptr || std::none_of(operands.begin() + at + 1, operands.end(), [&](const SeatedOperand &later) {
        return later.edge.get() != nullptr && names(*later.edge.get(), *root);
    });
}

bool OperandSeats::is_done_with(const SeatedOperand &operand) const
{
    return operand.is_edge && operand.use == OperandUse::t_value
        && !needs_destruction(value_result_type(*operand.edge.get()));
}

bool OperandSeats::has_slot_made(const SeatedOperand &operand) const
{
    ExprNode *expr = strip_implicit_casts(operand.edge.get());

    if (expr != nullptr && expr->get_node_type() == NodeType::n_expr_addrof) {
        expr = strip_implicit_casts(static_cast<AddrOfExprNode *>(expr)->operand);
    }

    return expr != nullptr && operand.use != OperandUse::t_value && operand_node(*expr).shape == OperandShape::t_constant
        && needs_destruction(value_result_type(*expr));
}

std::vector<Seat> OperandSeats::seats_in(ExprNode &node, bool is_alone)
{
    std::vector<Seat> ahead;

    if (node.get_node_type() == NodeType::n_expr_optional_chain) {
        settle_base(static_cast<OptionalChainExprNode &>(node), ahead);
    }

    std::vector<SeatedOperand> operands = operands_of(node);

    if (operands.empty()) {
        return {};
    }

    settle(node, operands);

    ExprNode *rest = nullptr;

    if (node.get_node_type() == NodeType::n_expr_null_coalesce) {
        rest = static_cast<NullCoalesceExprNode &>(node).rhs;
    }
    else if (node.get_node_type() == NodeType::n_expr_optional_chain) {
        rest = static_cast<OptionalChainExprNode &>(node).continuation;
    }

    const bool stands_ahead = _context.may_leave && rest != nullptr && leaves(*rest)
        && !stays(operands[0]) && !is_in_the_frame(*operands[0].edge.get());
    std::vector<Seat> seats = seats_in(operands, is_alone);
    seats.insert(seats.begin(), ahead.begin(), ahead.end());

    // the way out is in the part behind it
    if (stands_ahead) {
        seat(operands[0], seats);
    }

    return seats;
}

namespace
{
    // the edge one step further into a place
    PendingEdge edge_into(ExprNode &place)
    {
        switch (place.get_node_type()) {
            case NodeType::n_member_access:
                return {nullptr, &static_cast<MemberAccessNode &>(place).get_base_node(), &place};

            case NodeType::n_expr_addrof:
                return edge_at(&static_cast<AddrOfExprNode &>(place).operand);

            case NodeType::n_expr_deref:
                return edge_at(&static_cast<DerefExprNode &>(place).operand);

            case NodeType::n_expr_peel:
                return edge_at(&static_cast<PointerValueNode &>(place).operand);

            case NodeType::n_type_cast:
                return edge_at(&static_cast<TypeCastNode &>(place).expr);

            case NodeType::n_expr_index:
            {
                auto &index = static_cast<IndexExprNode &>(place);
                return edge_at(index.element_call != nullptr ? &index.element_call->arguments[0] : &index.base);
            }

            default:
            {
                std::vector<ExprNode *> *arguments = call_arguments_of(place);
                return arguments != nullptr && !arguments->empty() ? edge_at(&arguments->front()) : PendingEdge{};
            }
        }
    }
}

void OperandSeats::seat_way(ExprNode &place, std::vector<Seat> &into)
{
    const OperandNode node = operand_node(place);

    if (node.shape == OperandShape::t_branch) {
        seat_subject(static_cast<MatchExprNode &>(place), into);
        return;
    }

    const bool is_call = place.get_node_type() == NodeType::n_expr_call;
    std::vector<SeatedOperand> operands;

    if (is_call || place.get_node_type() == NodeType::n_expr_index) {
        operands = operands_of(place);
    }

    if (ExprNode *inner = node.inner != nullptr || operands.empty() ? node.inner : operands[0].edge.get()) {
        const OperandShape start = operand_node(*inner).shape;

        // what the place starts at was made for it, so it is put away like any value and looked into later
        if (start == OperandShape::t_made || start == OperandShape::t_bound) {
            SeatedOperand made;
            made.edge = edge_into(place);
            made.wanted = value_result_type(*inner);
            made.use = OperandUse::t_looked_at;

            if (made.edge.slot != nullptr || made.edge.base != nullptr) {
                seat_made(made, into);
            }
        }
        else {
            seat_way(*inner, into);
        }
    }

    if (!operands.empty()) {
        operands.erase(operands.begin());
        seat_operands(operands, into);
    }
}

void OperandSeats::seat_made(SeatedOperand &operand, std::vector<Seat> &into)
{
    ExprNode *whole = operand.edge.get();
    const std::vector<Seat> inside = seats_in(**under_casts(&whole, false), false);

    into.insert(into.end(), inside.begin(), inside.end());
    seat(operand, into);
}

void OperandSeats::seat_subject(MatchExprNode &match, std::vector<Seat> &into)
{
    if (match.subject == nullptr || match.subject->init_expr == nullptr) {
        return;
    }

    SeatedOperand subject;
    subject.edge = edge_at(&match.subject->init_expr);
    subject.wanted = match.subject->type();
    subject.use = subject.wanted.is_pointer() ? OperandUse::t_lent : OperandUse::t_value;
    subject.kind = operand_kind(*match.subject->init_expr, subject.use);

    if (subject.use == OperandUse::t_value) {
        if (!stays(subject)) {
            seat(subject, into);
        }

        return;
    }

    // what an arm took out of it is a part of it, so the case is asked where the part is
    const bool is_bound = std::any_of(match.arms.begin(), match.arms.end(), [](const MatchExprNode::Arm &arm) {
        return !arm.bindings.empty();
    });

    if (!is_bound && classify_copy(value_type_of(subject.wanted)) != CopyKind::t_none) {
        subject.keeping.copied = true;
        keep(subject, into);
        return;
    }

    seat_way(*subject.edge.get(), into);
}

bool OperandSeats::is_found_last(const SeatedOperand &operand)
{
    return AST::is_found_last(operand.kind) || (operand.is_container && operand.kind == OperandKind::t_handed_out);
}

bool OperandSeats::is_place_to_look_up(const SeatedOperand &operand)
{
    if (is_found_last(operand)) {
        return true;
    }

    // whatever its kind says, the audit would stop at it. a kept one is held, and a borrow stays where it was written
    return operand.use != OperandUse::t_value && operand.kind != OperandKind::t_kept && operand.kind != OperandKind::t_handed_out
        && may_move_under(*operand.edge.get(), [](const ChainBaseNode &) { return true; });
}

bool OperandSeats::runs(const SeatedOperand &operand) const
{
    return operand.edge.get() != nullptr
        && may_run_code(*operand.edge.get(), operand.use == OperandUse::t_value, _context.core);
}

void OperandSeats::seat_operands(std::vector<SeatedOperand> &operands, std::vector<Seat> &into)
{
    for (SeatedOperand &operand : operands) {
        operand.turn = {.stays = stays(operand)};
    }

    keep_what_is_not_found(operands);

    for (size_t i = 0; i < operands.size(); i++) {
        SeatedOperand &operand = operands[i];

        if (operand.edge.get() == nullptr || operand.turn.stays) {
            continue;
        }

        if (operand.keeping.copied) {
            keep(operand, into);
            operand.turn.stays = true;
        }
        // one that is lent stays a lookup, unless it is made or runs something
        else if (is_found_last(operand)) {
            seat_way(*operand.edge.get(), into);
        }
        // an edge is planned where it is walked, and everything else here
        else if (operand.is_edge) {
            seat(operand, into);
        }
        else if (operand.use == OperandUse::t_value || runs(operand)) {
            seat_made(operand, into);
        }
    }

    // a body of the program's runs behind the rest of them, and ahead of what is looked up once they are there
    for (size_t i = 0; i < operands.size(); i++) {
        if (!operands[i].turn.stays && operands[i].kind == OperandKind::t_written_bracket) {
            seat(operands[i], into);
        }
    }
}

namespace
{
    // is what a question finds a counted object, or an address: a value, which a local keeps
    bool finds_a_handle(const ExprNode &base)
    {
        const ValueType found = chain_base_type_of(base);
        return found.is_class() || found.is_interface() || found.is_callable() || found.is_pointer() || found.is_c_function();
    }

    // may the operand write a variable of the frame: it names it, or it brings an address that may. `flow` knows whose
    bool may_reach(ExprNode &operand, const VarDeclNode &local, const BorrowFlow *flow = nullptr)
    {
        struct Finder : public RecursiveVisitor
        {
            const VarDeclNode *local = nullptr;
            const BorrowFlow *flow = nullptr;
            bool found = false;

            void visitVarRef(VarRefNode &node) override
            {
                const VarDeclNode *root = place_root_of(&node);

                found = found || root == nullptr || root == local
                    || (holds_an_address(node.result_type()) && root->name_full() != "$this"
                        && (flow == nullptr || flow->reaches(root, local, {})));
            }
        };

        Finder finder;
        finder.local = &local;
        finder.flow = flow;
        operand.accept(finder);
        return finder.found;
    }

    // a number that is still the same one behind `others`: a constant, or a variable none of them can write
    bool stays_the_same(ExprNode &expr, const std::vector<ExprNode *> &others)
    {
        struct Finder : public RecursiveVisitor
        {
            const std::vector<ExprNode *> *others = nullptr;
            bool is_same = true;

            void look(ExprNode *expr)
            {
                if (expr == nullptr || !is_same) {
                    return;
                }

                switch (operand_node(*expr).shape) {
                    case OperandShape::t_constant:
                        return;

                    case OperandShape::t_variable: {
                        const VarDeclNode *root = expr->result_type().is_pointer() ? nullptr : place_root_of(expr);

                        is_same = root != nullptr && std::none_of(others->begin(), others->end(), [&](ExprNode *other) {
                            return may_reach(*other, *root);
                        });
                        return;
                    }

                    case OperandShape::t_step:
                    case OperandShape::t_made:
                        // a field of a variable is its variable, and arithmetic its operands
                        if (is_in_the_frame(*expr) || expr->get_node_type() == NodeType::n_type_cast
                            || expr->get_node_type() == NodeType::n_expr_addrof
                            || expr->get_node_type() == NodeType::n_expr_binary || expr->get_node_type() == NodeType::n_expr_unary) {
                            expr->accept(*this);
                            return;
                        }

                        is_same = false;
                        return;

                    case OperandShape::t_static:
                    case OperandShape::t_marker:
                    case OperandShape::t_element:
                    case OperandShape::t_written_bracket:
                    case OperandShape::t_view:
                    case OperandShape::t_branch:
                    case OperandShape::t_handed_out:
                    case OperandShape::t_bound:
                        is_same = false;
                        return;
                }
            }

            ExprNode *rewrite_value_edge(ExprNode *expr) override { look(expr); return expr; }
            ExprNode *rewrite_place_edge(ExprNode *expr) override { look(expr); return expr; }
        };

        Finder finder;
        finder.others = &others;
        finder.look(&expr);
        return finder.is_same;
    }

    // does the match behind this place find the same arm's place once `others` ran, or answer a borrow
    BranchPlaces branch_kept_by(ExprNode &expr, const std::vector<ExprNode *> &others)
    {
        MatchExprNode *match = branch_of(expr);

        if (match == nullptr) {
            return BranchPlaces::t_other;
        }

        std::vector<ExprNode *> indices;
        const BranchPlaces places = branch_places(*match, indices);
        const bool is_same = std::all_of(indices.begin(), indices.end(), [&](ExprNode *index) {
            return index != nullptr && stays_the_same(*index, others);
        });

        return places == BranchPlaces::t_named && !is_same ? BranchPlaces::t_other : places;
    }

    // what a literal is filled with, or anything else around a value
    bool runs_something(const TemporaryBindExprNode &bind, const CoreTypes &core)
    {
        const auto may_run = [&](ExprNode *expr) { return expr != nullptr && may_run_code(*expr, true, core); };

        for (const VarDeclNode *made : bind.temporaries) {
            if (may_run(made->init_expr)) {
                return true;
            }
        }

        for (const NodeReference &statement : bind.statements) {
            const Node &node = *statement.node();

            if (literal_built_by(node) == nullptr) {
                return true;
            }

            if (node.get_node_type() == NodeType::n_assign) {
                if (may_run(static_cast<const AssignNode &>(node).value_expr)) {
                    return true;
                }
            }
            else if (node.get_node_type() == NodeType::n_expr_call) {
                const auto &call = static_cast<const FunctionCallExprNode &>(node);
                const auto &arguments = call.arguments;

                // a program may write how one of its types is filled
                if (call.decl == nullptr || !RunningCode::is_supplied(*call.decl) || arguments.empty() || std::any_of(arguments.begin() + 1, arguments.end(), may_run)) {
                    return true;
                }
            }
        }

        return false;
    }
}

bool OperandSeats::collect_way(ExprNode &place, const ChainBaseNode &root, ChainLink &link)
{
    if (place.get_node_type() == NodeType::n_expr_chain_base) {
        return &place == &root;
    }

    std::vector<ExprNode *> *arguments = call_arguments_of(place);
    const bool is_indirect = place.get_node_type() == NodeType::n_expr_indirect_call;
    ExprNode *inner = is_indirect ? static_cast<IndirectCallExprNode &>(place).callee
        : arguments != nullptr ? (arguments->empty() ? nullptr : arguments->front())
        : step_into_place(&place);

    if (inner == nullptr || !collect_way(*inner, root, link)) {
        return false;
    }

    // what stands behind a call reaches what the call answered
    if (link.is_called) {
        return true;
    }

    if (arguments != nullptr || place.get_node_type() == NodeType::n_expr_index) {
        std::vector<SeatedOperand> operands = operands_of(place);

        if (!operands.empty()) {
            link.operands.insert(link.operands.end(), operands.begin() + 1, operands.end());
        }
    }

    link.is_called = arguments != nullptr
        && (is_indirect || called_declaration(place) == nullptr || !answers_a_part(*called_declaration(place)));
    return true;
}

std::vector<OperandSeats::ChainLink> OperandSeats::links_of(OptionalChainExprNode &chain)
{
    std::vector<ChainLink> links;

    for (OptionalChainExprNode *at = &chain; at != nullptr;) {
        ChainLink link;
        link.chain = at;

        ExprNode *behind = at->continuation;

        while (behind != nullptr && behind->get_node_type() == NodeType::n_expr_temp_bind) {
            link.binds.push_back(static_cast<TemporaryBindExprNode *>(behind));
            behind = link.binds.back()->body;
        }

        OptionalChainExprNode *next = behind != nullptr && behind->get_node_type() == NodeType::n_expr_optional_chain
            ? static_cast<OptionalChainExprNode *>(behind)
            : nullptr;
        ExprNode *way = next != nullptr ? next->base : behind;

        // a handle further in is kept by its own question, and nothing on the way to it is used again
        const bool goes_on = way != nullptr && collect_way(*way, *at->chain_base, link) && next != nullptr && !link.is_called
            && !finds_a_handle(*next->base);

        link.is_filled = std::any_of(link.binds.begin(), link.binds.end(), [&](const auto *bind) { return runs_something(*bind, _context.core); });
        link.is_run = link.is_filled || std::any_of(link.operands.begin(), link.operands.end(), [&](const SeatedOperand &one) {
            return !stays(one) && runs(one);
        });

        links.push_back(std::move(link));
        at = goes_on ? next : nullptr;
    }

    return links;
}

bool OperandSeats::is_lost(ExprNode &base, const std::vector<ExprNode *> &others)
{
    const OperandKind kind = operand_kind(base, OperandUse::t_looked_at);
    return kind == OperandKind::t_kept || (kind == OperandKind::t_branch && branch_kept_by(base, others) == BranchPlaces::t_other);
}

bool OperandSeats::is_out_of_reach(ExprNode &base, const std::vector<ChainLink> &links) const
{
    const VarDeclNode *root = is_in_the_frame(base) ? place_root_of(&base) : nullptr;

    if (root == nullptr) {
        return false;
    }

    // who names a variable of this body is known, and what a borrow names is not
    const BorrowFlow *flow = !root->type().is_pointer() ? &_context.flow() : nullptr;

    return (flow == nullptr || !flow->escaped(root, {})) && std::all_of(links.begin(), links.end(), [&](const ChainLink &link) {
        // what fills a literal has a hand in it as well, whatever it names
        return link.binds.empty() && std::none_of(link.operands.begin(), link.operands.end(), [&](const SeatedOperand &operand) {
            return operand.edge.get() != nullptr && may_reach(*operand.edge.get(), *root, flow);
        });
    });
}

void OperandSeats::settle_base(OptionalChainExprNode &chain, std::vector<Seat> &into)
{
    // the rounds of one that is asked again were made with the first of them
    if (chain.is_found_again) {
        if (const auto waiting = _context.waiting.find(&chain); waiting != _context.waiting.end()) {
            into = std::move(waiting->second);
            _context.waiting.erase(waiting);
        }

        return;
    }

    std::vector<ChainLink> links = links_of(chain);

    if (std::none_of(links.begin(), links.end(), [](const ChainLink &link) { return link.is_run; })
        || !read_reaches_storage(*chain.base) || is_out_of_reach(*chain.base, links)) {
        return;
    }

    if (finds_a_handle(*chain.base)) {
        hold(chain.base, into);
    }
    // a borrow a written function answered stays where it was written
    else if (operand_kind(*chain.base, OperandUse::t_looked_at) != OperandKind::t_handed_out) {
        ask_again(chain, links, into);
    }
}

void OperandSeats::hold(ExprNode *&handle, std::vector<Seat> &into)
{
    ExprNode *read = read_peels_pointer(*handle) ? &_context.nodes.emplace_back<DerefExprNode>(handle) : handle;

    // what may not be written through it may not be written through the local
    Seat seat;
    seat.decl = &_context.make(*read, value_result_type(*handle));
    seat.destination = ValueDestination::t_cast;
    into.push_back(seat);

    handle = place_of(*seat.decl);
}

void OperandSeats::ask_again(OptionalChainExprNode &chain, std::vector<ChainLink> &links, std::vector<Seat> &into)
{
    std::vector<ExprNode *> behind;

    for (const ChainLink &link : links) {
        for (const SeatedOperand &operand : link.operands) {
            behind.push_back(operand.edge.get());
        }
    }

    std::erase(behind, nullptr);

    if (is_lost(*chain.base, behind)) {
        _context.refuse_lost(*chain.base);
        return;
    }

    seat_way(*chain.base, into);

    // the last round is the chain as it was written, and `chain` itself starts the first
    const auto start = [&](ExprNode *base, ExprNode *continuation, ChainBaseNode *marker) -> OptionalChainExprNode & {
        auto &asked = _context.nodes.emplace_back<OptionalChainExprNode>(base, continuation, marker, chain.token, chain.result);
        asked.is_found_again = true;
        return asked;
    };

    OptionalChainExprNode &written = start(chain.base, chain.continuation, chain.chain_base);
    links[0].chain = &written;

    // the links with something to put away, where it or what stands behind it runs something
    std::vector<size_t> rounds;
    bool is_run = false;

    for (size_t i = links.size(); i-- > 0;) {
        is_run = is_run || links[i].is_run;
        links[i].chain->is_found_again = is_run;

        if (is_run && (links[i].is_filled || !std::all_of(links[i].operands.begin(), links[i].operands.end(), [&](const auto &one) { return stays(one); }))) {
            rounds.insert(rounds.begin(), i);
        }
    }

    const TypeSubstitution nothing;
    OptionalChainExprNode *asked = &chain;

    for (const size_t at : rounds) {
        std::vector<Seat> seats;
        seat_operands(links[at].operands, seats);

        // the questions up to this link over copies of their bases, whose keys are in locals by now
        CloneContext copies(_context.nodes, nothing, _context.registry);

        // the marker of a question further out is there for as long as this one is
        for (ExprNode *place = written.base; place != nullptr; place = operand_node(*place).inner) {
            if (place->get_node_type() == NodeType::n_expr_chain_base) {
                copies.map[place] = place;
            }
        }

        for (size_t i = 0; i <= at; i++) {
            const OptionalChainExprNode &from = *links[i].chain;

            if (i > 0) {
                auto &further = start(from.base, nullptr, from.chain_base);
                asked->continuation = &further;
                asked = &further;
            }

            asked->base = copies.child(from.base);
            asked->chain_base = copies.child(from.chain_base);
        }

        OptionalChainExprNode &next = at == rounds.back() ? written : start(written.base, nullptr, written.chain_base);
        _context.waiting[&next] = std::move(seats);
        asked->continuation = &next;

        // what fills a literal runs behind this question, and ahead of the next
        if (const std::vector<TemporaryBindExprNode *> &binds = links[at].binds; !binds.empty()) {
            links[at].chain->continuation = binds.back()->body;
            binds.back()->body = &next;
            asked->continuation = binds.front();
        }

        asked = &next;
    }
}

void OperandSeats::keep_what_is_not_found(std::vector<SeatedOperand> &operands)
{
    for (size_t i = 0; i < operands.size(); i++) {
        SeatedOperand &operand = operands[i];
        ExprNode *expr = operand.edge.get();
        const bool is_asked = operand.is_callee || operand.kind == OperandKind::t_kept || operand.kind == OperandKind::t_branch;

        // a bracket in one of its arms runs code itself, so it is looked up by nobody a second time
        if (expr != nullptr && operand.kind == OperandKind::t_branch && !operand.turn.stays && runs(operand)
            && branch_kept_by(*expr, {expr}) == BranchPlaces::t_other) {
            operand.kind = OperandKind::t_kept;
        }

        if (expr == nullptr || !is_asked || operand.keeping.copied || operand.keeping.slotted || !operand.keeping.held.empty()) {
            continue;
        }

        std::vector<ExprNode *> others;
        bool is_run = false;

        for (size_t k = i + 1; k < operands.size(); k++) {
            if (operands[k].edge.get() != nullptr) {
                others.push_back(operands[k].edge.get());
                is_run = is_run || (!operands[k].turn.stays && runs(operands[k]));
            }
        }

        if (!is_run) {
            continue;
        }

        if (operand.is_callee) {
            const VarDeclNode *root = is_in_the_frame(*expr) ? place_root_of(expr) : nullptr;

            if (operand.kind == OperandKind::t_value || (root != nullptr && std::none_of(others.begin(), others.end(), [&](ExprNode *other) {
                return may_reach(*other, *root);
            }))) {
                continue;
            }

            operand.turn.stays = false;
            operand.keeping.slotted = true;
            continue;
        }

        if (operand.kind == OperandKind::t_branch) {
            const BranchPlaces places = branch_kept_by(*expr, others);

            if (places == BranchPlaces::t_handed_out) {
                operand.kind = OperandKind::t_handed_out;
            }

            if (places != BranchPlaces::t_other) {
                continue;
            }
        }

        operand.kind = OperandKind::t_kept;

        if (operand.is_only_read && classify_copy(value_type_of(value_result_type(*expr))) != CopyKind::t_none) {
            operand.keeping.copied = true;
            continue;
        }

        _context.refuse_lost(*expr);
    }
}

void OperandSeats::order_by_running(std::vector<SeatedOperand> &operands)
{
    const size_t count = operands.size();
    bool has_place = false;

    for (size_t i = 0; i < count; i++) {
        SeatedOperand &operand = operands[i];
        const Keeping &keeping = operand.keeping;

        operand.turn.is_place = operand.edge.get() != nullptr && !operand.turn.stays && !operand.is_callee
            && !keeping.copied && !keeping.slotted && keeping.held.empty() && is_place_to_look_up(operand);
        has_place = has_place || operand.turn.is_place || operand.is_written;

        // a view of a variable's own text is as good where it was written, unless the text is another by then
        if (operand.turn.is_place && operand.use == OperandUse::t_value) {
            ExprNode *named = operand_node(*strip_implicit_casts(operand.edge.get())).inner;

            if (named != nullptr && named->get_node_type() == NodeType::n_expr_addrof) {
                named = static_cast<AddrOfExprNode *>(named)->operand;
            }

            operand.turn.viewed = named != nullptr && is_in_the_frame(*named) ? place_root_of(named) : nullptr;
        }
    }

    if (!has_place) {
        return;
    }

    for (size_t i = 0; i < count; i++) {
        operands[i].turn.is_run = !operands[i].turn.stays && runs(operands[i]);
    }

    for (size_t i = 0; i < count; i++) {
        // the value runs ahead of the place, wherever a program could tell
        if (operands[i].is_written) {
            for (size_t k = i + 1; k < count && !operands[i].turn.stays; k++) {
                operands[i].turn.runs_ahead = operands[i].turn.runs_ahead
                    || (!operands[k].turn.stays && operands[i].turn.is_run)
                    || operands[k].turn.is_run;
            }
        }

        if (!operands[i].turn.is_place) {
            continue;
        }

        const bool is_run_itself = operands[i].turn.is_run
            && operands[i].is_container
            && operands[i].kind != OperandKind::t_found_again;

        const bool is_as_before = operands[i].turn.viewed != nullptr && [&] {
            for (size_t k = i + 1; k < count; k++) {
                if (operands[k].turn.is_run && may_reach(*operands[k].edge.get(), *operands[i].turn.viewed)) {
                    return false;
                }
            }

            return true;
        }();

        for (size_t k = i + 1; k < count && !is_as_before; k++) {
            if (operands[k].turn.is_run || (is_run_itself && !operands[k].turn.stays)) {
                operands[i].turn.found_last = true;
                (operands[k].turn.is_place ? operands[k].turn.found_last : operands[k].turn.runs_ahead) = true;
            }
        }
    }

    copy_what_goes_ahead(operands);
}

void OperandSeats::copy_what_goes_ahead(std::vector<SeatedOperand> &operands)
{
    for (size_t k = 1; k < operands.size(); k++) {
        if (!operands[k].turn.runs_ahead || operands[k].turn.goes_later) {
            continue;
        }

        const std::vector<Handover> taken = handovers_in(operands[k].edge.get(), &_context.stored);

        for (size_t i = 0; i < k && !taken.empty(); i++) {
            SeatedOperand &operand = operands[i];
            ExprNode *expr = operand.edge.get();

            if (expr == nullptr || operand.is_container || !operand.is_only_read || operand.use != OperandUse::t_lent
                || operand.keeping.copied || operand.keeping.slotted || !operand.keeping.held.empty()
                || classify_copy(value_type_of(value_result_type(*expr))) == CopyKind::t_none) {
                continue;
            }

            if (std::any_of(taken.begin(), taken.end(), [&](const Handover &one) {
                return one.place.root != nullptr && names(*expr, *one.place.root);
            })) {
                operand.keeping.copied = true;
                operand.turn.stays = true;
                operand.turn.found_last = false;
            }
        }
    }
}

std::vector<Seat> OperandSeats::seats_in(std::vector<SeatedOperand> &operands, bool is_alone)
{
    const size_t count = operands.size();

    // read before any of them is rewritten
    for (size_t i = 0; i < count; i++) {
        SeatedOperand &operand = operands[i];
        ExprNode *expr = operand.edge.get();
        Turn &turn = operand.turn = {};

        turn.stays = stays(operand);
        turn.has_slot = has_slot_made(operand);
        turn.is_done = !turn.has_slot && (turn.stays || is_done_with(operand));
        turn.may_go = _context.may_leave && expr != nullptr && leaves(*expr);
        turn.goes_later = expr != nullptr && goes_as_well_later(operands, i);
    }

    keep_what_is_not_found(operands);
    order_by_running(operands);

    size_t last = 0;

    for (size_t i = 0; i < count; i++) {
        SeatedOperand &operand = operands[i];
        Turn &turn = operand.turn;

        if (operand.edge.get() == nullptr) {
            continue;
        }

        bool stands_alone = is_alone;

        for (size_t k = 0; k < count && stands_alone; k++) {
            // what is made to be lent is made ahead of the whole expression
            stands_alone = k == i
                || (operands[k].turn.stays && !operands[k].turn.is_fetched && !operands[k].turn.has_slot)
                || (k < i ? operand.is_edge && operands[k].turn.is_done : operands[k].is_edge);
        }

        keep(operand, turn.ahead);

        bool is_seated = false;

        if (turn.found_last) {
            seat_way(*operand.edge.get(), turn.ahead);
        }

        if (!operand.is_edge) {
            ExprNode *whole = operand.edge.get();
            ExprNode *core = *under_casts(&whole, false);
            const std::vector<Seat> inside = seats_in(*core, stands_alone);

            turn.ahead.insert(turn.ahead.end(), inside.begin(), inside.end());
            is_seated = turn.may_go && !stands_alone && runs_in_part(*core);
        }
        else {
            is_seated = turn.may_go && !stands_alone;
        }

        if (is_seated || operand.keeping.slotted || (turn.runs_ahead && !turn.goes_later)) {
            turn.is_fetched = operand.use == OperandUse::t_value && !turn.is_done;
            seat(operand, turn.ahead);
            turn.stays = true;
        }

        if (!turn.ahead.empty()) {
            last = i;
        }
    }

    std::vector<Seat> seats;

    // a bracket of the program's behind a place that is looked up, whose block its body may move
    bool is_beside = false;
    bool is_behind = false;

    for (size_t i = 0; i < count; i++) {
        operands[i].turn.is_bracket = operands[i].turn.found_last
            && !operands[i].turn.stays
            && !operands[i].is_container
            && operands[i].kind == OperandKind::t_written_bracket;
        is_behind = is_behind || (operands[i].turn.is_bracket && is_beside);
        is_beside = is_beside || (operands[i].turn.found_last && !operands[i].turn.is_bracket);
    }

    for (size_t i = 0; i < count; i++) {
        seats.insert(seats.end(), operands[i].turn.ahead.begin(), operands[i].turn.ahead.end());

        if (i < last && !operands[i].turn.stays && !operands[i].turn.goes_later && !operands[i].turn.found_last) {
            seat(operands[i], seats);
        }
    }

    for (size_t i = 0; i < count && is_behind; i++) {
        if (operands[i].turn.is_bracket) {
            seat(operands[i], seats);
        }
    }

    return seats;
}

ExprNode *OperandSeats::seat_copy(ExprNode *read, std::vector<Seat> &into)
{
    // a borrow a call answered is lent on, so the copy of what it names is lent in its stead
    const bool is_borrow = call_arguments_of(*read) != nullptr && read->result_type().is_pointer();
    ExprNode *named = is_borrow ? &_context.nodes.emplace_back<DerefExprNode>(read) : read;

    Seat seat;
    seat.decl = &_context.make(*named, ValueType::make_mutable(value_result_type(*named)));
    seat.destination = ValueDestination::t_cast;
    into.push_back(seat);

    ExprNode *place = place_of(*seat.decl);
    return is_borrow ? &_context.nodes.emplace_back<AddrOfExprNode>(place) : place;
}

void OperandSeats::keep(SeatedOperand &operand, std::vector<Seat> &into)
{
    Keeping &keeping = operand.keeping;

    if (keeping.copied) {
        ExprNode *expr = operand.edge.get();
        ExprNode **lent = under_casts(&expr, true);

        if ((*lent)->get_node_type() == NodeType::n_expr_addrof) {
            ExprNode **named = under_casts(&static_cast<AddrOfExprNode *>(*lent)->operand, true);
            *named = seat_copy(*named, into);
        }
        else if (!(*lent)->result_type().is_pointer()) {
            *lent = seat_copy(*lent, into);
        }
        else {
            // an address with no `&` around it, a call's or a borrow's: what it names is what is copied
            ExprNode *copy = seat_copy(&_context.nodes.emplace_back<DerefExprNode>(*lent), into);
            *lent = &_context.nodes.emplace_back<AddrOfExprNode>(copy);
        }

        operand.edge.set(expr);
        return;
    }

    if (keeping.held.empty()) {
        return;
    }

    // the innermost first, as they are read
    struct Holder : public RecursiveVisitor
    {
        OperandSeats *seats = nullptr;
        std::vector<Seat> *into = nullptr;
        std::unordered_set<const ExprNode *> held;

        void visitFunctionDecl(FunctionDeclNode &) override {}
        void visit_type_decl(TypeDeclNode &) override {}

        ExprNode *rewrite_value_edge(ExprNode *expr) override
        {
            if (expr == nullptr) {
                return expr;
            }

            expr->accept(*this);
            return held.erase(expr) > 0 ? seats->seat_copy(expr, *into) : expr;
        }

        ExprNode *rewrite_place_edge(ExprNode *expr) override { return rewrite_value_edge(expr); }
    };

    Holder holder;
    holder.seats = this;
    holder.into = &into;
    holder.held.insert(keeping.held.begin(), keeping.held.end());
    operand.edge.set(holder.rewrite_value_edge(operand.edge.get()));

    if (!holder.held.empty()) {
        throw Compiler::InternalCompilerException("a handle that is kept beside a move is no part of its operand");
    }
}

void OperandSeats::seat(SeatedOperand &operand, std::vector<Seat> &into)
{
    ExprNode *expr = operand.edge.get();

    // what never answers has nothing to put away
    if (expression_never_returns(*expr) || expression_produces_no_value(*expr)) {
        return;
    }

    if (operand.use == OperandUse::t_value) {
        seat_value(operand.edge, operand, into);
        return;
    }

    if (operand.use == OperandUse::t_lent) {
        ExprNode **lent = under_casts(&expr, true);

        // a value made to be lent has a slot of its own already
        if ((*lent)->get_node_type() == NodeType::n_expr_addrof) {
            PendingEdge made = edge_at(&static_cast<AddrOfExprNode *>(*lent)->operand);

            if (borrow_operand_needs_storage(*made.get())) {
                seat_value(made, operand, into);
                return;
            }
        }

        if (expr->result_type().is_pointer()) {
            seat_address(operand.edge, false, into);
        }

        return;
    }

    if (operand.is_callee && read_reaches_storage(*expr) && classify_copy(value_result_type(*expr)) != CopyKind::t_none) {
        operand.edge.set(seat_copy(expr, into));
        return;
    }

    if (read_reaches_storage(*expr)) {
        seat_address(operand.edge, true, into);
        return;
    }

    seat_value(operand.edge, operand, into);
}

void OperandSeats::seat_address(const PendingEdge &edge, bool is_read_through, std::vector<Seat> &into)
{
    ExprNode *address = edge.get();

    if (is_read_through && !address->result_type().is_pointer()) {
        address = &_context.nodes.emplace_back<AddrOfExprNode>(address);
    }

    Seat seat;
    seat.decl = &_context.make(*address, ValueType::make_mutable(address->result_type()));
    seat.destination = ValueDestination::t_argument;
    into.push_back(seat);

    ExprNode *place = place_of(*seat.decl);
    edge.set(is_read_through ? &_context.nodes.emplace_back<DerefExprNode>(place) : place);
}

void OperandSeats::seat_value(const PendingEdge &edge, const SeatedOperand &operand, std::vector<Seat> &into)
{
    ExprNode *value = edge.get();
    const bool is_taken = operand.use == OperandUse::t_value;

    // a value behind an address is read here, not where the slot is
    if (is_taken && read_peels_pointer(*value)) {
        value = &_context.nodes.emplace_back<DerefExprNode>(value);
    }

    // a method that takes its receiver has no place for a `mv`
    if (operand.is_consumed_receiver && value->get_node_type() == NodeType::n_varref) {
        value = &_context.nodes.emplace_back<MoveExprNode>(value, location_of_expression(value));
    }

    const bool is_last_read = _context.handover_reads.count(strip_implicit_casts(value)) > 0;
    const ValueType type = ValueType::make_mutable(value_result_type(*value));

    Seat seat;
    seat.decl = &_context.make(*value, type);
    seat.is_edge = operand.is_edge;
    seat.is_walked = !is_taken || (operand.is_coalesced && !moves_an_owner(type));
    seat.destination = operand.is_coalesced ? ValueDestination::t_coalesced
        : is_last_read ? ValueDestination::t_initialization
        : operand.is_edge ? ValueDestination::t_declaration
        : ValueDestination::t_argument;
    into.push_back(seat);

    ExprNode *place = place_of(*seat.decl);
    edge.set(is_taken && moves_an_owner(type)
        ? &_context.nodes.emplace_back<MoveExprNode>(place, seat.decl->token_varname)
        : place);
}

std::vector<Seat> OperandSeats::plan(ExprNode *expr)
{
    if (expr == nullptr) {
        return {};
    }

    return seats_in(**under_casts(&expr, false), true);
}

void OperandSeats::seat_indices(AssignNode &assign, const std::vector<Handover> &taken, std::vector<Seat> &into)
{
    if (taken.empty()) {
        return;
    }

    const BesideMove beside(_context.flow(), assign);

    const bool is_place_run = runs_something(*assign.target);

    const auto is_late = [&](ExprNode &expr) {
        return std::any_of(taken.begin(), taken.end(), [&](const Handover &one) {
            // a plain field of what goes says the same, but the value may be put ahead of the place
            return ((!one.whole || runs_something(expr)) && beside.reads(expr, one))
                || ((!one.whole || is_place_run) && one.place.root != nullptr && names(expr, *one.place.root));
        });
    };

    const auto keep = [&](ExprNode *read) -> ExprNode * {
        ExprNode *value = read_peels_pointer(*read) ? &_context.nodes.emplace_back<DerefExprNode>(read) : read;

        Seat seat;
        seat.decl = &_context.make(*value, ValueType::make_mutable(value_result_type(*value)));
        seat.is_edge = true;
        into.push_back(seat);
        return place_of(*seat.decl);
    };

    // the innermost value that reads what goes, so that what is done with it stays where it was written
    struct Keeper : public RecursiveVisitor
    {
        std::function<bool(ExprNode &)> is_late;
        std::function<ExprNode *(ExprNode *)> keep;

        ExprNode *rewrite_value_edge(ExprNode *expr) override
        {
            if (expr == nullptr) {
                return expr;
            }

            // what is made for a value goes with the whole of it
            const bool is_bound = strip_implicit_casts(expr)->get_node_type() == NodeType::n_expr_temp_bind;

            if (!is_bound) {
                expr->accept(*this);
            }

            if (!(is_bound ? !expr->result_type().is_pointer() : is_finished(value_result_type(*expr))) || !is_late(*expr)) {
                return expr;
            }

            return keep(expr);
        }

        // a key that is lent, which a copy is as good for
        ExprNode *rewrite_key(ExprNode *key, const ValueType &wanted)
        {
            key = rewrite_value_edge(key);
            ExprNode *lent = strip_implicit_casts(key);

            if (is_const_borrow(wanted) && lent->get_node_type() == NodeType::n_expr_addrof) {
                auto &address = static_cast<AddrOfExprNode &>(*lent);

                if (read_reaches_storage(*address.operand) && classify_copy(value_result_type(*address.operand)) != CopyKind::t_none
                    && is_late(*address.operand)) {
                    address.operand = keep(address.operand);
                }
            }

            return key;
        }
    };

    Keeper keeper;
    keeper.is_late = is_late;
    keeper.keep = keep;

    for (ExprNode *place = assign.target; place != nullptr; place = step_into_place(place)) {
        if (place->get_node_type() != NodeType::n_expr_index) {
            continue;
        }

        auto &index = static_cast<IndexExprNode &>(*place);

        if (index.element_call == nullptr) {
            for (ExprNode *&at : index.indices) {
                at = keeper.rewrite_value_edge(at);
            }

            continue;
        }

        for (size_t i = 1; i < index.element_call->arguments.size(); i++) {
            ExprNode *&at = index.element_call->arguments[i];
            at = keeper.rewrite_key(at, called_parameter_type(*index.element_call, i));
        }
    }
}

std::vector<Seat> OperandSeats::plan(AssignNode &assign, const std::vector<Handover> &taken)
{
    if (assign.target == nullptr || assign.value_expr == nullptr) {
        return {};
    }

    std::vector<Seat> seats;
    seat_indices(assign, taken, seats);

    for (const Handover &one : taken) {
        if (!BesideMove(_context.flow(), assign).outlives(*assign.target, one, true)) {
            _context.refuse(one);
            break;
        }
    }

    std::vector<SeatedOperand> operands(2);
    operands[0].edge = edge_at(&assign.value_expr);
    operands[0].use = value_result_type(*assign.target).is_pointer() ? OperandUse::t_lent : OperandUse::t_value;
    operands[0].is_edge = operands[0].use == OperandUse::t_value;
    operands[1].edge = edge_at(&assign.target);
    operands[1].use = OperandUse::t_looked_at;

    for (SeatedOperand &operand : operands) {
        operand.kind = operand_kind(*operand.edge.get(), operand.use);
    }

    const std::vector<Seat> behind = seats_in(operands, true);
    seats.insert(seats.end(), behind.begin(), behind.end());

    std::vector<SeatedOperand> keys = keys_made_for(*assign.target);

    // the value runs ahead of a key that says something else after it
    const bool may_differ = std::any_of(keys.begin(), keys.end(), [&](const SeatedOperand &key) { return !stays(key); });

    if (may_differ && behind.empty() && !stays(operands[0])) {
        seat(operands[0], seats);
    }

    seat_keys(keys, seats);
    return seats;
}

std::vector<Seat> OperandSeats::plan_way(ExprNode &place, bool only_brackets)
{
    std::vector<SeatedOperand> keys = keys_made_for(place, only_brackets);
    std::vector<Seat> seats;
    seat_keys(keys, seats);
    return seats;
}

namespace
{
    bool answers_an_object(const ExprNode &expr)
    {
        if (expr.get_node_type() == NodeType::n_expr_indirect_call) {
            return expr.result_type().is_class();
        }

        const FunctionDeclNode *decl = expr.get_node_type() == NodeType::n_expr_call
            ? static_cast<const FunctionCallExprNode &>(expr).decl
            : nullptr;

        return decl != nullptr && !decl->is_constructor() && expr.result_type().is_class();
    }
}

std::vector<OperandSeats::SeatedOperand> OperandSeats::keys_made_for(ExprNode &place, bool only_brackets)
{
    std::vector<SeatedOperand> keys;
    ExprNode *further_out = nullptr;

    for (ExprNode *step = &place; step != nullptr; further_out = step, step = step_into_place(step)) {
        if (only_brackets && is_call_expression(*step)) {
            return {};
        }

        // an object somebody else holds too, and so what is written to it is not lost
        if (further_out != nullptr && answers_an_object(*step)) {
            SeatedOperand object;
            object.edge = edge_into(*further_out);
            object.wanted = value_result_type(*step);
            object.use = OperandUse::t_looked_at;
            object.kind = OperandKind::t_value;
            keys.insert(keys.begin(), object);
            break;
        }

        if (step->get_node_type() != NodeType::n_expr_call && step->get_node_type() != NodeType::n_expr_index) {
            continue;
        }

        std::vector<SeatedOperand> operands = operands_of(*step);
        std::vector<SeatedOperand> made;

        for (size_t i = 1; i < operands.size(); i++) {
            ExprNode *lent = operands[i].use == OperandUse::t_lent ? strip_implicit_casts(operands[i].edge.get()) : nullptr;

            if (lent != nullptr && lent->get_node_type() == NodeType::n_expr_addrof
                && borrow_operand_needs_storage(*static_cast<AddrOfExprNode *>(lent)->operand)) {
                made.push_back(operands[i]);
            }
        }

        // the ones further in run first
        keys.insert(keys.begin(), made.begin(), made.end());
    }

    return keys;
}

void OperandSeats::seat_keys(std::vector<SeatedOperand> &keys, std::vector<Seat> &into)
{
    for (SeatedOperand &key : keys) {
        seat_made(key, into);
    }
}

};
