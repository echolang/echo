#include "AST/ASTBorrowFlow.h"

#include "AST/ASTCopy.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTHeldAddress.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRunningCode.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"

#include <algorithm>

namespace
{
    const AST::ComplexType *layout_of(const AST::ValueType &type)
    {
        return type.has_complex_type() ? type.get_complex_type() : nullptr;
    }

    // every local an expression names, at any depth
    class RootCollector : public AST::RecursiveVisitor
    {
    public:
        AST::BorrowFlow::DeclSet roots;

        void visitVarRef(AST::VarRefNode &node) override
        {
            if (const AST::VarDeclNode *decl = AST::place_root_of(&node)) {
                roots.insert(decl);
            }

            AST::RecursiveVisitor::visitVarRef(node);
        }
    };

    AST::BorrowFlow::DeclSet roots_in(AST::ExprNode *expr)
    {
        RootCollector collector;

        if (expr != nullptr) {
            expr->accept(collector);
        }

        return std::move(collector.roots);
    }

    // a copy constructor somebody wrote may keep the address of what it copies
    bool is_copied_by_hand(const AST::ValueType &type)
    {
        std::vector<AST::ValueType> pending{type};
        std::unordered_set<const AST::ComplexType *> seen;

        while (!pending.empty()) {
            const AST::ValueType next = std::move(pending.back());
            pending.pop_back();

            if (next.is_inline_array()) {
                pending.push_back(next.array_element());
                continue;
            }

            const AST::ComplexType *complex = layout_of(next);

            if (complex == nullptr || next.is_class() || next.is_interface() || next.is_weak() || !seen.insert(complex).second) {
                continue;
            }

            const AST::FunctionDeclNode *copy = AST::find_copy_constructor(complex);

            if (copy != nullptr && !copy->is_implicitly_generated && !AST::RunningCode::is_supplied_type(*complex)) {
                return true;
            }

            for (const AST::ValueType &argument : complex->instantiation_args) {
                if (!argument.is_const_value()) {
                    pending.push_back(argument);
                }
            }

            for (size_t i = 0; i < complex->property_count(); i++) {
                pending.push_back(complex->get_property_type(i));
            }
        }

        return false;
    }

    // a variable, a field or an element read for its value, with nothing on the way that hands out an address.
    // where the walk has been, that is a call of the type's copy
    bool is_copied_place(AST::ExprNode &expr)
    {
        const AST::ExprNode *place = AST::strip_implicit_casts(&expr);

        if (place != nullptr && place->get_node_type() == AST::NodeType::n_expr_call) {
            const auto &call = static_cast<const AST::FunctionCallExprNode &>(*place);
            const bool copies = call.decl != nullptr && AST::is_copy_function(call.decl) && call.arguments.size() == 1;
            place = copies ? AST::strip_implicit_casts(call.arguments[0]) : nullptr;

            if (place != nullptr && place->get_node_type() == AST::NodeType::n_expr_addrof) {
                place = static_cast<const AST::AddrOfExprNode *>(place)->operand;
            }
        }

        return place != nullptr && AST::is_place_expression(*place) && !place->result_type().is_pointer()
            && !place->result_type().is_unknown() && roots_in(&expr).size() == 1 && !is_copied_by_hand(place->result_type());
    }

    bool is_shared(const AST::ValueType &type)
    {
        return type.is_pointer() || type.is_class() || type.is_interface() || type.is_weak();
    }
}

std::vector<AST::ValueType> AST::named_types(const AST::ValueType &type)
{
    std::vector<ValueType> found;

    visit_held_addresses(type, k_reads_named_types, nullptr, [&](HeldAddress, const ValueType &named) {
        if (std::ranges::find(found, named) != found.end()) {
            return HeldStep::t_known;
        }

        found.push_back(named);
        return HeldStep::t_go_on;
    });

    return found;
}

bool AST::may_hold_an_address(const AST::ValueType &type)
{
    return holds_any_address(type, k_reads_foreign_address);
}

bool AST::only_stores_arguments(const AST::FunctionCallExprNode &node)
{
    const AST::FunctionDeclNode *decl = node.decl;

    if (decl == nullptr || !decl->is_implicitly_generated) {
        return false;
    }

    const AST::ValueType built = decl->get_return_type();

    if (built.is_enum()) {
        return decl->owner_type != nullptr;
    }

    return decl->is_constructor() && built.has_complex_type()
        && AST::find_init(built.get_complex_type()) == nullptr;
}

bool AST::BorrowFlow::reaches(const AST::VarDeclNode *holder, const AST::VarDeclNode *owner, const NodeSet &around) const
{
    std::vector<const VarDeclNode *> pending{holder};
    DeclSet seen;

    while (!pending.empty()) {
        const VarDeclNode *next = pending.back();
        pending.pop_back();

        if (next == owner) {
            return true;
        }

        if (!seen.insert(next).second) {
            continue;
        }

        if (const auto found = _made_from.find(next); found != _made_from.end()) {
            for (const Named &named : found->second) {
                if (around.count(named.by) == 0) {
                    pending.push_back(named.decl);
                }
            }
        }
    }

    return false;
}

bool AST::BorrowFlow::names(const AST::VarDeclNode *holder, const AST::AccessPath &place, const NodeSet &around) const
{
    std::vector<const VarDeclNode *> pending{holder};
    DeclSet seen;

    while (!pending.empty()) {
        const VarDeclNode *next = pending.back();
        pending.pop_back();

        if (_known.count(next) == 0) {
            return true;
        }

        if (!seen.insert(next).second) {
            continue;
        }

        // behind a borrow, what was put away is in the storage it names
        const bool owns = next->has_type() && needs_destruction(value_type_of(next->type()));

        if (const auto found = _made_from.find(next); found != _made_from.end()) {
            for (const Named &named : found->second) {
                if (around.count(named.by) != 0 || (named.stored && owns)) {
                    continue;
                }

                if (named.decl == place.root && !named.copied) {
                    if (path_overlap(named.place, place) == Overlap::t_disjoint) {
                        continue;
                    }

                    return true;
                }

                pending.push_back(named.decl);
            }
        }
    }

    return false;
}

bool AST::BorrowFlow::escaped(const AST::VarDeclNode *owner, const NodeSet &around) const
{
    return std::any_of(_escaped.begin(), _escaped.end(), [&](const Named &escape) {
        return around.count(escape.by) == 0 && reaches(escape.decl, owner, around);
    });
}

void AST::BorrowFlow::visitVarDecl(AST::VarDeclNode &node)
{
    _known.insert(&node);

    if (node.init_expr != nullptr && node.has_type() && may_hold_an_address(node.type())) {
        note(&node, roots_in(node.init_expr), node, false, !node.type().is_pointer() && is_copied_place(*node.init_expr));
        note_place(node);
    }

    RecursiveVisitor::visitVarDecl(node);
}

void AST::BorrowFlow::visit_assign(AST::AssignNode &node)
{
    if (node.target != nullptr && node.value_expr != nullptr
        && may_hold_an_address(node.value_expr->result_type())) {
        const VarDeclNode *root = place_root_of(node.target);
        const DeclSet named = roots_in(node.value_expr);

        note(root, named, node, false, is_copied_place(*node.value_expr));

        // a static, or a place behind a borrow or a handle, outlives this body's locals
        if (root == nullptr || !root->has_type() || is_shared(root->type())) {
            for (const VarDeclNode *decl : named) {
                _escaped.push_back(Named{decl, &node});
            }
        }
    }

    RecursiveVisitor::visit_assign(node);
}

void AST::BorrowFlow::visitFunctionCallExpr(AST::FunctionCallExprNode &node)
{
    note_stored(node);
    RecursiveVisitor::visitFunctionCallExpr(node);
}

void AST::BorrowFlow::visit_indirect_call_expr(AST::IndirectCallExprNode &node)
{
    note_stored(node);
    RecursiveVisitor::visit_indirect_call_expr(node);
}

void AST::BorrowFlow::note_stored(AST::ExprNode &node)
{
    const std::vector<AST::ExprNode *> &arguments = *AST::call_arguments_of(node);

    const auto parameter_type = [&](size_t i) {
        const AST::ValueType type = AST::called_parameter_type(node, i);

        return !type.is_unknown() || arguments[i] == nullptr ? type : arguments[i]->result_type();
    };

    for (size_t i = 0; arguments.size() > 1 && i < arguments.size(); i++) {
        const AST::ValueType type = parameter_type(i);
        const bool written = type.is_pointer() ? !type.pointee().is_const() : is_shared(type);

        if (!written || !may_hold_an_address(type.is_pointer() ? type.pointee() : type)) {
            continue;
        }

        const AST::VarDeclNode *root = AST::place_root_of(arguments[i]);

        for (size_t j = 0; root != nullptr && j < arguments.size(); j++) {
            if (j != i && may_hold_an_address(parameter_type(j))) {
                note(root, roots_in(arguments[j]), node, true);
            }
        }
    }
}

void AST::BorrowFlow::note_place(AST::VarDeclNode &node)
{
    if (!node.type().is_pointer()) {
        return;
    }

    const AccessPath place = access_path_of(node.init_expr);

    // one behind a handle, or behind a name that is given another value, may be anywhere by now
    if (!stays_in_the_frame(place) || !root_owns_its_storage(*place.root)) {
        return;
    }

    for (Named &named : _made_from[&node]) {
        if (named.by == &node && named.decl == place.root) {
            named.place = place;
        }
    }
}

void AST::BorrowFlow::note(const AST::VarDeclNode *holder, const DeclSet &named, const AST::Node &by, bool stored, bool copied)
{
    if (holder == nullptr) {
        return;
    }

    for (const VarDeclNode *decl : named) {
        _made_from[holder].push_back(Named{decl, &by, stored, copied});
    }
}
