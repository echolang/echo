#include "AST/ASTLawTerm.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTConstructForward.h"
#include "AST/ASTFile.h"
#include "AST/ASTFunctionRegistry.h"
#include "AST/ASTLawAgreement.h"
#include "AST/ASTLawCarrier.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTReach.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTTypeParam.h"
#include "AST/ConstExprNode.h"
#include "AST/ConstIfNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <set>

namespace
{
    // instantiated over a law's carrier, through its own parameters or its owner's
    bool over_a_carrier(const AST::FunctionDeclNode &decl)
    {
        return std::any_of(decl.instantiation_args.begin(), decl.instantiation_args.end(), [](const AST::ValueType &arg) {
            return AST::mentions_law_carrier(arg);
        });
    }

    // a `const(...)`, which a template decides by what its type is. a `const if` asking of a carrier was
    // lowered to the `if` it is at each type
    struct TypeQuestion : AST::RecursiveVisitor
    {
        bool found = false;

        void visit_const_expr(AST::ConstExprNode &) override { found = true; }
    };

    // could some type in a carrier's place make these two the same: a carrier or a parameter meets
    // anything, a type made from a template only the same template's. a declared conversion ranks below
    // every fit a binding gives, so it is no rival
    bool could_meet(AST::ValueType a, AST::ValueType b, size_t depth)
    {
        if (depth > 32) {
            return true;
        }

        while (a.is_pointer()) {
            a = a.pointee();
        }

        while (b.is_pointer()) {
            b = b.pointee();
        }

        a = AST::ValueType::make_mutable(a);
        b = AST::ValueType::make_mutable(b);

        if (a.is_type_param() || b.is_type_param() || a.is_unknown() || b.is_unknown()) {
            return true;
        }

        const auto carrier = [](const AST::ValueType &type) {
            return type.has_complex_type() && type.get_complex_type()->law_carrier_of != nullptr;
        };

        if (carrier(a) || carrier(b)) {
            return true;
        }

        if (a.has_complex_type() && b.has_complex_type()) {
            const AST::ComplexType *left = a.get_complex_type();
            const AST::ComplexType *right = b.get_complex_type();

            if (left->template_or_self() != right->template_or_self()) {
                return false;
            }

            if (left->instantiation_args.size() != right->instantiation_args.size()) {
                return left->instantiation_args.empty() || right->instantiation_args.empty();
            }

            for (size_t i = 0; i < left->instantiation_args.size(); i++) {
                if (!could_meet(left->instantiation_args[i], right->instantiation_args[i], depth + 1)) {
                    return false;
                }
            }

            return true;
        }

        return a == b;
    }

    typedef std::vector<std::pair<const AST::TypeParamDecl *, const AST::TypeParamDecl *>> Renamed;

    // the same type once each parameter of one is written as the one it stands beside, never two as one
    bool same_type(const AST::ValueType &a, const AST::ValueType &b, Renamed &renamed, size_t depth)
    {
        if (depth > 32 || a.is_const() != b.is_const()) {
            return false;
        }

        if (a.is_pointer() || b.is_pointer()) {
            return a.is_pointer() && b.is_pointer() && a.is_nullable() == b.is_nullable()
                && same_type(a.pointee(), b.pointee(), renamed, depth + 1);
        }

        if (a.is_type_param() && b.is_type_param()) {
            if (a.is_nullable() != b.is_nullable()) {
                return false;
            }

            for (const auto &[left, right] : renamed) {
                if (left == a.get_type_param() || right == b.get_type_param()) {
                    return left == a.get_type_param() && right == b.get_type_param();
                }
            }

            renamed.emplace_back(a.get_type_param(), b.get_type_param());
            return true;
        }

        if (a.has_complex_type() && b.has_complex_type()) {
            const AST::ComplexType *left = a.get_complex_type();
            const AST::ComplexType *right = b.get_complex_type();

            if (left == right) {
                return true;
            }

            if (left->template_or_self() != right->template_or_self() || left->instantiation_args.empty()
                || left->instantiation_args.size() != right->instantiation_args.size()) {
                return false;
            }

            for (size_t i = 0; i < left->instantiation_args.size(); i++) {
                if (!same_type(left->instantiation_args[i], right->instantiation_args[i], renamed, depth + 1)) {
                    return false;
                }
            }

            return true;
        }

        return a == b;
    }

    // two overloads no type tells apart: the same parameters under the same constraints, but for how each
    // is lent, which is the argument's place to answer
    bool alike(const AST::FunctionDeclNode &a, const AST::FunctionDeclNode &b)
    {
        const auto lent = [](AST::ValueType type) {
            if (type.is_pointer() && !type.is_nullable()) {
                type = type.pointee();
            }

            return AST::ValueType::make_mutable(type);
        };

        if (a.args.size() != b.args.size() || a.type_parameters.size() != b.type_parameters.size()
            || !a.where_clauses.empty() || !b.where_clauses.empty()) {
            return false;
        }

        Renamed renamed;

        for (size_t i = 0; i < a.args.size(); i++) {
            if (a.args[i] == nullptr || b.args[i] == nullptr
                || !same_type(lent(a.args[i]->type()), lent(b.args[i]->type()), renamed, 0)) {
                return false;
            }
        }

        // a constraint may name a parameter no argument does, which joins the pairs asked
        for (size_t i = 0; i < renamed.size(); i++) {
            const std::vector<AST::ValueType> &left = renamed[i].first->constraint;
            const std::vector<AST::ValueType> &right = renamed[i].second->constraint;

            if (left.size() != right.size()) {
                return false;
            }

            for (size_t k = 0; k < left.size(); k++) {
                if (!same_type(left[k], right[k], renamed, 0)) {
                    return false;
                }
            }
        }

        return true;
    }

    // could a call that chose `chosen`, read here as `decl`, have chosen `other` were another type in the
    // carrier's place. whether it named its arguments or left out a default is gone by now, so either may be
    bool could_choose(const AST::FunctionDeclNode &other, const AST::FunctionDeclNode &decl, const AST::FunctionDeclNode &chosen)
    {
        const AST::VarDeclNode *gathering = AST::construct_param_of(other);

        for (size_t i = 0; i < decl.args.size() && i < chosen.args.size(); i++) {
            const AST::VarDeclNode *taken = chosen.args[i];

            if (taken != nullptr && (taken->init_expr != nullptr || taken == AST::construct_param_of(chosen))) {
                continue;
            }

            bool meets = i >= other.args.size() && gathering != nullptr;

            for (size_t k = 0; k < other.args.size() && !meets; k++) {
                const AST::VarDeclNode *slot = other.args[k];
                const bool its_place = k == i || (slot != nullptr && taken != nullptr
                    && (slot->name_full() == taken->name_full() || (slot->has_label() && slot->label() == taken->label())));

                meets = its_place && slot != nullptr && decl.args[i] != nullptr
                    && (slot == gathering || could_meet(slot->type(), decl.args[i]->type(), 0));
            }

            if (!meets) {
                return false;
            }
        }

        return true;
    }

    // the declarations a call of `decl` could have chosen at another type: every one of its name that takes
    // as many arguments, whoever declared it
    std::vector<const AST::FunctionDeclNode *> rivals(const AST::FunctionDeclNode &decl, const AST::FunctionRegistry *registry)
    {
        std::vector<const AST::FunctionDeclNode *> found;
        const std::string name = decl.func_name();

        // a requirement is answered and never chosen, and an answer stands only at its own carrier
        const auto arity = [&](const AST::FunctionDeclNode *other) {
            return other != nullptr && AST::fit_one_call(*other, decl) && !other->is_interface_requirement()
                && !other->answers_for_carrier;
        };

        if (decl.owner_type != nullptr) {
            for (const AST::FunctionDeclNode *member : AST::find_member_functions(decl.owner_type, name)) {
                if (arity(member)) {
                    found.push_back(member);
                }
            }

            for (const AST::FunctionDeclNode *member : decl.owner_type->template_or_self()->static_methods()) {
                if (member->func_name() == name && arity(member)) {
                    found.push_back(member);
                }
            }

            return found;
        }

        if (registry == nullptr || decl.ast_namespace == nullptr) {
            return found;
        }

        for (const AST::FunctionDeclNode *other : registry->overloads(name, *decl.ast_namespace, AST::Reach::everything())) {
            if (arity(other)) {
                found.push_back(other);
            }
        }

        return found;
    }
}

void AST::LawTranslator::refuse_type_question(const AST::FunctionDeclNode &decl, const AST::Node *at)
{
    if (!over_a_carrier(decl) || decl.template_ref == nullptr || decl.template_ref->body == nullptr) {
        return;
    }

    TypeQuestion question;
    decl.template_ref->body->accept(question);

    if (question.found) {
        refuse(fmt::format(
            "'{}', which decides at compile time by what its type is, so it reads differently at each type a law "
            "is about",
            decl.func_name()
        ), at);
    }
}

void AST::LawTranslator::refuse_unstable_call(const AST::FunctionDeclNode &decl, const AST::Node *at)
{
    if (!over_a_carrier(decl) || decl.template_ref == nullptr) {
        return;
    }

    if (at != nullptr && at->get_node_type() == NodeType::n_expr_call
        && is_settled_call(*static_cast<const FunctionCallExprNode *>(at))) {
        return;
    }

    const FunctionDeclNode *chosen = decl.template_ref;

    for (const FunctionDeclNode *other : rivals(*chosen, _registry)) {
        if (other != chosen && could_choose(*other, decl, *chosen) && !alike(*other, *chosen)) {
            refuse(fmt::format(
                "a call to '{}', which has another overload of its arity another type in the law's parameter's "
                "place could choose",
                chosen->func_name()
            ), at);
        }
    }

    // in a body, a free function or an operator handed a carrier, or a type holding one, is one the module of
    // a type may declare again for that type, unseen here: that type's instance of the body would choose
    // it. the law's own statement names its functions. a method or a constructor is never declared from
    // outside its type, and a requirement is answered by the type itself. a body of a test-only file has no
    // instance another module asked for
    const File *file = !_frames.empty() ? _frames.back().decl->declared_in.file : nullptr;
    const bool unseen = !_frames.empty() && (file == nullptr || !file->tests_only);

    if (unseen && !decl.is_member() && !decl.is_constructor() && !decl.answers_for_carrier) {
        for (const VarDeclNode *param : decl.args) {
            if (param == nullptr || !param->has_type()) {
                continue;
            }

            if (mentions_law_carrier(param->type())) {
                refuse(fmt::format(
                    "a call to '{}' over the law's type parameter, which another module could declare again for "
                    "its own type",
                    chosen->func_name()
                ), at);
            }
        }
    }
}

void AST::LawTranslator::refuse_unstable_operation(const AST::FunctionDeclNode &decl, const AST::Node *at)
{
    const auto known = _unstable_operations.find(&decl);

    if (known != _unstable_operations.end()) {
        if (!known->second.empty()) {
            refuse(known->second, at);
        }

        return;
    }

    std::string &found = _unstable_operations[&decl];
    std::set<const FunctionDeclNode *> seen;
    std::vector<const FunctionDeclNode *> pending { &decl };

    while (!pending.empty() && found.empty()) {
        const FunctionDeclNode *body = pending.back();
        pending.pop_back();

        if (!seen.insert(body).second) {
            continue;
        }

        for (const auto &[callee, settled] : chosen_calls(*body)) {
            if (callee == nullptr || callee->is_builtin()) {
                continue;
            }

            const bool of_a_type = callee->is_member() || callee->is_constructor();

            // the element type's own, as a container's is to end or copy it
            const Module *module = callee->declared_in.module;

            if (!of_a_type && module != nullptr && !module->compiler_supplied && module != decl.declared_in.module) {
                found = fmt::format(
                    "'{}', which calls the '{}' declared in '{}' and so is not the operation a law reads it as",
                    decl.func_name(), callee->func_name(), module->name
                );
                break;
            }

            const bool handed = std::any_of(callee->args.begin(), callee->args.end(), [](const VarDeclNode *param) {
                return param != nullptr && param->has_type() && mentions_law_carrier(param->type());
            });

            if (!of_a_type && !settled && handed) {
                found = fmt::format(
                    "'{}', which calls '{}' over the law's type parameter, and another module could declare that "
                    "again for its own type",
                    decl.func_name(), callee->func_name()
                );
                break;
            }

            pending.push_back(callee);
        }
    }

    if (!found.empty()) {
        refuse(found, at);
    }
}

bool AST::LawTranslator::sort_holds_carrier(const Proof::Sort &sort)
{
    if (!sort.is_data()) {
        return false;
    }

    if (_carriers.contains(sort.datatype)) {
        return true;
    }

    if (const auto known = _holds_carrier.find(sort.datatype); known != _holds_carrier.end()) {
        return known->second;
    }

    // every datatype reached from this one: only the answer for the one asked is kept, since one met
    // again on a cycle was not yet worked out when it was met
    std::set<Proof::datatype_id_t> seen;
    std::vector<Proof::datatype_id_t> pending { sort.datatype };
    bool holds = false;

    while (!pending.empty() && !holds) {
        const Proof::datatype_id_t at = pending.back();
        pending.pop_back();

        if (!seen.insert(at).second) {
            continue;
        }

        if (_carriers.contains(at)) {
            holds = true;
            break;
        }

        for (const Proof::Constructor &constructor : _store->datatype(at).constructors) {
            for (const Proof::Sort &field : constructor.fields) {
                if (field.is_data()) {
                    pending.push_back(field.datatype);
                }
            }
        }
    }

    _holds_carrier[sort.datatype] = holds;
    return holds;
}

bool AST::LawTranslator::compares_carriers(Proof::term_id_t root)
{
    std::set<Proof::term_id_t> seen;
    std::set<Proof::function_id_t> bodies;
    std::vector<Proof::term_id_t> pending { root };

    while (!pending.empty()) {
        const Proof::term_id_t id = pending.back();
        pending.pop_back();

        if (id == Proof::k_no_term || !seen.insert(id).second) {
            continue;
        }

        const Proof::Term &term = _store->at(id);

        if (term.is_op(Proof::Op::t_eq) && !term.args.empty() && sort_holds_carrier(_store->at(term.args[0]).sort)) {
            return true;
        }

        if (term.kind == Proof::TermKind::t_app && bodies.insert(static_cast<Proof::function_id_t>(term.value)).second) {
            pending.push_back(_store->function(static_cast<Proof::function_id_t>(term.value)).body);
        }

        pending.insert(pending.end(), term.args.begin(), term.args.end());
    }

    return false;
}

std::optional<Proof::term_id_t> AST::LawTranslator::carrier_query(const AST::FunctionDeclNode &decl, const AST::Node *at)
{
    if (!decl.is_builtin() || decl.instantiation_args.empty() || !AST::mentions_law_carrier(decl.instantiation_args[0])) {
        return std::nullopt;
    }

    const BuiltinKind kind = AST::builtin_kind_for(decl.builtin.value());

    if (AST::builtin_foldability(kind) == AST::BuiltinFoldability::t_not_a_query) {
        return std::nullopt;
    }

    // what it answers is one fact about each type, which a law about every type knows nothing of
    const std::string name = fmt::format("{}<{}>", decl.func_name(), decl.instantiation_args[0].get_type_desciption());

    if (const auto known = _carrier_queries.find(name); known != _carrier_queries.end()) {
        return _store->app(known->second, {});
    }

    const Proof::function_id_t id = _store->declare_function(name, sort_of(decl.get_return_type(), at));
    _store->define_function(id, {}, Proof::k_no_term);
    _carrier_queries.emplace(name, id);

    return _store->app(id, {});
}
