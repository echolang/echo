#include "AST/ASTBorrowQuestions.h"

#include "AST/ASTAccess.h"
#include "AST/ASTHeldAddress.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"

#include <algorithm>
#include <functional>
#include <utility>

namespace
{
    // what a body writes through each of its parameters: an assignment's or a move's place, and an
    // argument a callee writes through, as far as the callee says
    class FieldScan : public AST::RecursiveVisitor
    {
    public:
        typedef AST::ParamWrites ParamWrites;

        std::vector<ParamWrites> found;

        FieldScan(
            const AST::FunctionDeclNode &decl,
            std::function<ParamWrites(const AST::FunctionDeclNode &, size_t)> through
        ) :
            found(decl.args.size()), _decl(decl), _through(std::move(through))
        {};

        void visit_assign(AST::AssignNode &node) override
        {
            mark(node.target, whole());
            AST::RecursiveVisitor::visit_assign(node);
        }

        void visit_move_expr(AST::MoveExprNode &node) override
        {
            mark(node.operand, whole());
            AST::RecursiveVisitor::visit_move_expr(node);
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            if (AST::RunningCode::is_planted_teardown(node.decl)) {
                return;
            }

            if (node.decl != nullptr) {
                for (size_t i = 0; i < node.arguments.size(); i++) {
                    const ParamWrites through = _through(*node.decl, i);

                    if (through.any()) {
                        mark(node.arguments[i], through, i < node.decl->args.size() ? node.decl->args[i] : nullptr);
                    }
                }
            }

            AST::RecursiveVisitor::visitFunctionCallExpr(node);
        }

        // a nested function writes through parameters of its own
        void visitFunctionDecl(AST::FunctionDeclNode &) override {}

    private:
        const AST::FunctionDeclNode &_decl;
        std::function<ParamWrites(const AST::FunctionDeclNode &, size_t)> _through;

        static ParamWrites whole()
        {
            ParamWrites all;
            all.whole = true;
            return all;
        }

        // the field of `root` a place is inside, the one nearest it, or none for the whole value or a
        // shape not read here
        static std::optional<size_t> field_of(AST::ExprNode *place, const AST::VarDeclNode *root)
        {
            std::optional<size_t> field;

            while (place != nullptr) {
                place = AST::strip_implicit_casts(place);

                switch (place->get_node_type()) {
                    case AST::NodeType::n_varref: {
                        auto &read = static_cast<AST::VarRefNode &>(*place);
                        return read.is_var() && &read.get_var().decl() == root ? field : std::nullopt;
                    }

                    case AST::NodeType::n_expr_deref:
                        place = static_cast<AST::DerefExprNode &>(*place).operand;
                        break;

                    case AST::NodeType::n_expr_addrof:
                        place = static_cast<AST::AddrOfExprNode &>(*place).operand;
                        break;

                    case AST::NodeType::n_expr_index:
                        place = static_cast<AST::IndexExprNode &>(*place).base;
                        break;

                    case AST::NodeType::n_member_access: {
                        auto &access = static_cast<AST::MemberAccessNode &>(*place);
                        const AST::NodeReference &base = access.get_base_node();

                        if (!base.is_expression_node()) {
                            return std::nullopt;
                        }

                        auto *base_expr = static_cast<AST::ExprNode *>(base.node());
                        const AST::ValueType base_type = AST::value_type_of(base_expr->result_type());

                        if (!base_type.is_struct() || base_type.get_complex_type() == nullptr) {
                            return std::nullopt;
                        }

                        const auto *property = base_type.get_complex_type()->find_property(access.get_member_name().value());

                        if (property == nullptr) {
                            return std::nullopt;
                        }

                        field = property->index;
                        place = base_expr;
                        break;
                    }

                    default:
                        return std::nullopt;
                }
            }

            return std::nullopt;
        }

        void mark(AST::ExprNode *place, const ParamWrites &through, const AST::VarDeclNode *lent = nullptr)
        {
            if (place == nullptr) {
                return;
            }

            const AST::VarDeclNode *root = AST::place_root_of(place);
            const auto position = std::find(_decl.args.begin(), _decl.args.end(), root);

            if (root == nullptr || position == _decl.args.end()) {
                return;
            }

            ParamWrites &writes = found[static_cast<size_t>(position - _decl.args.begin())];

            if (const std::optional<size_t> field = field_of(place, root)) {
                writes.fields.insert(*field);
                return;
            }

            // the whole value lent on: the fields the callee writes are this value's own only when it takes
            // this value's type
            const bool same_type = lent != nullptr && !through.whole
                && AST::value_type_of(lent->type()).get_complex_type() == AST::value_type_of(root->type()).get_complex_type();

            if (same_type) {
                writes.fields.insert(through.fields.begin(), through.fields.end());
            }
            else {
                writes.whole = true;
            }
        }
    };
};

bool AST::BorrowQuestions::writes_through(const AST::ValueType &type)
{
    return type.is_pointer() && !type.is_nullable() && !type.pointee().is_const();
}

bool AST::ParamWrites::covers(const AST::ParamWrites &other) const
{
    return whole || (!other.whole && std::includes(fields.begin(), fields.end(), other.fields.begin(), other.fields.end()));
}

void AST::ParamWrites::add(const AST::ParamWrites &other)
{
    whole = whole || other.whole;
    fields.insert(other.fields.begin(), other.fields.end());
}

AST::ParamWrites AST::BorrowQuestions::writes_of_callee(const AST::FunctionDeclNode &callee, size_t index)
{
    ParamWrites through;
    const VarDeclNode *param = index < callee.args.size() ? callee.args[index] : nullptr;

    if (param == nullptr || !writes_through(param->type())) {
        return through;
    }

    if (const ModelOperation operation = _models->operation_of(&callee); operation != ModelOperation::t_none) {
        through.whole = index == 0 && model_operation_writes(operation);
        return through;
    }

    // what has no body to read may do anything with what it is lent
    if (callee.body == nullptr) {
        through.whole = true;
        return through;
    }

    return param_writes(callee)[index];
}

bool AST::BorrowQuestions::callee_writes(const AST::FunctionDeclNode &callee, size_t index)
{
    return writes_of_callee(callee, index).any();
}

const std::vector<AST::ParamWrites> &AST::BorrowQuestions::param_writes(const AST::FunctionDeclNode &decl)
{
    WriteSummary &summary = _write_summaries[&decl];

    if (summary.params.size() != decl.args.size()) {
        summary.params.resize(decl.args.size());
    }

    // settled, or read inside a cycle at what it writes so far, or already scanned in this pass
    if (summary.settled || summary.scanning || (_write_depth > 0 && summary.pass == _write_pass)) {
        return summary.params;
    }

    if (_write_depth > 0) {
        scan_param_writes(decl);
        return _write_summaries[&decl].params;
    }

    // the outermost ask: every function it reaches scanned again until a pass grows nothing, which is
    // the least fixpoint, so a cycle's member asked first reads its partner's writes as well
    do {
        _write_pass++;
        _write_grew = false;
        scan_param_writes(decl);
    } while (_write_grew);

    for (const FunctionDeclNode *scanned : _write_round) {
        _write_summaries[scanned].settled = true;
    }

    _write_round.clear();

    return _write_summaries[&decl].params;
}

void AST::BorrowQuestions::scan_param_writes(const AST::FunctionDeclNode &decl)
{
    WriteSummary *summary = &_write_summaries[&decl];
    summary->scanning = true;
    summary->pass = _write_pass;

    if (std::find(_write_round.begin(), _write_round.end(), &decl) == _write_round.end()) {
        _write_round.push_back(&decl);
    }

    std::vector<ParamWrites> found(decl.args.size());

    // a carrier's answer may do anything with what it is lent, as anything without a body may
    if (decl.answers_for_carrier || decl.body_unseen) {
        for (size_t i = 0; i < decl.args.size(); i++) {
            found[i].whole = decl.args[i] != nullptr && writes_through(decl.args[i]->type());
        }
    }

    if (decl.body != nullptr) {
        _write_depth++;

        FieldScan scan(decl, [this](const FunctionDeclNode &callee, size_t i) { return writes_of_callee(callee, i); });

        decl.body->accept(scan);
        found = std::move(scan.found);
        _write_depth--;
    }

    // only a parameter the function may write through: a value parameter is its own copy
    for (size_t i = 0; i < decl.args.size(); i++) {
        if (decl.args[i] == nullptr || !writes_through(decl.args[i]->type())) {
            found[i] = ParamWrites {};
        }
    }

    summary = &_write_summaries[&decl];
    summary->scanning = false;

    for (size_t i = 0; i < found.size(); i++) {
        if (!summary->params[i].covers(found[i])) {
            summary->params[i].add(found[i]);
            _write_grew = true;
        }
    }
}

const std::vector<const AST::VarDeclNode *> &AST::BorrowQuestions::written_params(const AST::FunctionDeclNode &decl)
{
    if (const auto known = _written.find(&decl); known != _written.end()) {
        return known->second;
    }

    std::vector<const VarDeclNode *> params;

    // a carrier's answer may write whatever it is lent
    if (decl.answers_for_carrier) {
        for (const VarDeclNode *arg : decl.args) {
            if (arg != nullptr && writes_through(arg->type())) {
                params.push_back(arg);
            }
        }
    }

    if (decl.body != nullptr) {
        const std::vector<ParamWrites> &writes = param_writes(decl);

        for (size_t i = 0; i < decl.args.size(); i++) {
            if (writes[i].any()) {
                params.push_back(decl.args[i]);
            }
        }
    }

    return _written[&decl] = std::move(params);
}

bool AST::BorrowQuestions::borrows_storage(const AST::ValueType &type, AST::BorrowReader reader)
{
    const HeldAddressReading &reading = reader == BorrowReader::t_program ? k_reads_program_borrow : k_reads_law_borrow;
    const ComplexType *complex = type.has_complex_type() ? type.get_complex_type() : nullptr;

    if (complex == nullptr) {
        return holds_any_address(type, reading, _models);
    }

    std::unordered_map<const ComplexType *, bool> &known = read_by(reader).borrowing_types;
    const auto found = known.find(complex);
    return found != known.end() ? found->second : known.emplace(complex, holds_any_address(type, reading, _models)).first->second;
}

AST::LentWrite AST::BorrowQuestions::lent_write(const AST::FunctionDeclNode &callee, size_t index)
{
    LentWrite lent;

    // a teardown ends its storage, which nothing naming it may be read after
    if (RunningCode::is_planted_teardown(&callee)) {
        lent.any = index == 0;
        lent.whole = lent.any;
        lent.ends = lent.any;
        return lent;
    }

    if (!callee_writes(callee, index)) {
        return lent;
    }

    lent.any = true;

    // a body read for what it writes names the fields; anything else may write all of it
    if (const ModelOperation operation = _models->operation_of(&callee); operation != ModelOperation::t_none) {
        lent.whole = true;
        lent.reallocates = operation == ModelOperation::t_push || operation == ModelOperation::t_append
            || operation == ModelOperation::t_reserve || operation == ModelOperation::t_clear
            || operation == ModelOperation::t_pop || operation == ModelOperation::t_take;
        return lent;
    }

    if (callee.body == nullptr || callee.answers_for_carrier) {
        lent.whole = true;
        lent.reallocates = true;
        return lent;
    }

    const ParamWrites writes = param_writes(callee)[index];
    const ValueType lent_type = AST::value_type_of(callee.args[index]->type());
    const ComplexType *owner = lent_type.is_struct() ? lent_type.get_complex_type() : nullptr;

    if (writes.whole || owner == nullptr) {
        lent.whole = true;
        return lent;
    }

    for (const size_t field : writes.fields) {
        if (field >= owner->property_count()) {
            lent.whole = true;
            lent.fields.clear();
            return lent;
        }

        lent.fields.push_back(owner->get_property(field).name);
    }

    return lent;
}

AST::LiveBorrows::Questions AST::BorrowQuestions::questions_of(AST::BorrowReader reader)
{
    LiveBorrows::Questions questions;
    questions.models = _models;
    questions.writes = [this](const FunctionDeclNode &callee, size_t index) { return lent_write(callee, index); };
    questions.borrows = [this, reader](const ValueType &type) { return borrows_storage(type, reader); };
    questions.stores_values = [this](const FunctionDeclNode &callee) { return model_operation_writes(_models->operation_of(&callee)); };

    questions.is_operation = [this](const FunctionDeclNode &callee) { return _models->operation_of(&callee) != ModelOperation::t_none; };

    questions.container = [this](const ValueType &type) {
        if (!type.has_complex_type() || type.get_complex_type() == nullptr) {
            return ContainerKind::t_none;
        }

        switch (_models->model_of(type.get_complex_type())) {
            case ContainerModel::t_none:
                return ContainerKind::t_none;

            case ContainerModel::t_sequence:
            case ContainerModel::t_fixed_sequence:
                return ContainerKind::t_owns;

            case ContainerModel::t_window:
            case ContainerModel::t_cursor:
                return ContainerKind::t_views;

            case ContainerModel::t_text:
                return _models->is_text_view(type.get_complex_type()) ? ContainerKind::t_views : ContainerKind::t_owns;
        }

        return ContainerKind::t_none;
    };

    questions.written_through = [this](const ValueType &type) { return AST::written_through(type, *_models); };
    questions.params_may_alias = [](const FunctionDeclNode &callee) { return is_invariant_producer(callee); };

    // a body the translator reads, which keeps what it answers inside what it can follow
    questions.summarizes = [this](const FunctionDeclNode &callee) {
        return callee.body != nullptr && !callee.answers_for_carrier && !RunningCode::is_planted_teardown(&callee)
            && _models->operation_of(&callee) == ModelOperation::t_none
            && (callee.declared_in.module == nullptr || !callee.declared_in.module->compiler_supplied);
    };

    return questions;
}

AST::LiveBorrows &AST::BorrowQuestions::live_borrows(AST::BorrowReader reader)
{
    std::optional<LiveBorrows> &made = read_by(reader).borrows;

    if (!made.has_value()) {
        made.emplace(questions_of(reader));
    }

    return *made;
}
