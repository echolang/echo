#include "AST/ASTLawAgreement.h"

#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConformance.h"
#include "AST/ASTConstructForward.h"
#include "AST/ASTCopy.h"
#include "AST/ASTLawCarrier.h"
#include "AST/ASTLawTerm.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTOperatorOwnership.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRunWalk.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTSourceToken.h"
#include "AST/AssignNode.h"
#include "AST/ConstIfNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "Token.h"

#include <fmt/core.h>

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace
{
    typedef std::vector<std::pair<const AST::ComplexType *, AST::ValueType>> Bound;
    typedef std::tuple<const AST::File *, size_t, size_t> Position;

    Position position_of(const AST::Node &node)
    {
        const TokenReference *token = AST::source_token_of(node);

        if (token == nullptr || !token->is_valid()) {
            return { nullptr, 0, 0 };
        }

        return { token->token().file, token->token().line, token->token().char_offset };
    }

    // the declarations a body's calls chose, by where each is written. what the compiler plants to copy
    // and to end a value is the type's own, and is asked of the type
    // what resolution scored: a borrow taken, a value loaded through one and a conversion are nodes it added.
    // a copy of a value was planted long after, and lends it to the constructor
    bool handed_as_written(const AST::ExprNode *argument, const AST::ValueType &wanted)
    {
        if (argument != nullptr && argument->get_node_type() == AST::NodeType::n_expr_call) {
            const auto *copy = static_cast<const AST::FunctionCallExprNode *>(argument);
            const bool planted = AST::is_copy_function(copy->decl) && copy->arguments.size() == 1 && copy->arguments[0] != nullptr;

            argument = planted && copy->arguments[0]->get_node_type() == AST::NodeType::n_expr_addrof
                ? static_cast<const AST::AddrOfExprNode *>(copy->arguments[0])->operand
                : nullptr;
        }

        if (argument == nullptr || !(argument->result_type() == wanted)) {
            return false;
        }

        switch (argument->get_node_type()) {
            case AST::NodeType::n_varref:
                return true;

            // address arithmetic: a sum of numbers may have been typed by its destination
            case AST::NodeType::n_expr_binary:
                return argument->result_type().is_pointer();

            case AST::NodeType::n_type_cast:
                return !static_cast<const AST::TypeCastNode *>(argument)->is_implcit;

            default:
                return false;
        }
    }

    struct ChosenCalls : AST::RunWalk
    {
        // the calls no module can take over
        std::set<const AST::FunctionDeclNode *> settled;
        std::set<const AST::FunctionDeclNode *> unsettled;

        std::map<Position, std::vector<const AST::FunctionDeclNode *>> at;

        // each copy and each end of a value, by what runs, and the counts of handles taken and given up
        std::set<const AST::FunctionDeclNode *> copies_and_ends;
        size_t counts = 0;

        // the law whose statement this is, null in a function's body
        const AST::FunctionDeclNode *law = nullptr;

        // a law's own parameter ends with the statement, which no program runs
        bool ends_a_quantified(const AST::FunctionCallExprNode &node) const
        {
            if (law == nullptr || AST::is_copy_function(node.decl) || node.arguments.empty() || node.arguments[0] == nullptr) {
                return false;
            }

            const AST::ExprNode *ended = node.arguments[0];

            if (ended->get_node_type() == AST::NodeType::n_expr_addrof) {
                ended = static_cast<const AST::AddrOfExprNode *>(ended)->operand;
            }

            if (ended == nullptr || ended->get_node_type() != AST::NodeType::n_varref) {
                return false;
            }

            const auto *read = static_cast<const AST::VarRefNode *>(ended);

            return read->is_var() && std::ranges::find(law->args, &read->get_var().decl()) != law->args.end();
        }

        void visit_retain_expr(AST::RetainExprNode &node) override
        {
            counts++;
            AST::RecursiveVisitor::visit_retain_expr(node);
        }

        void visit_closure_expr(AST::ClosureExprNode &node) override
        {
            AST::RecursiveVisitor::visit_closure_expr(node);

            if (node.decl != nullptr && node.decl->body != nullptr) {
                node.decl->body->accept(*this);
            }
        }

    protected:
        void runs(const AST::FunctionDeclNode *decl, const AST::Node &node, AST::RunBy by) override
        {
            const auto *call = by == AST::RunBy::t_call ? static_cast<const AST::FunctionCallExprNode *>(&node) : nullptr;
            const bool planted = call != nullptr && decl != nullptr
                && (AST::RunningCode::is_teardown(*decl) || AST::is_copy_function(decl));

            if (planted) {
                if (!ends_a_quantified(*call)) {
                    copies_and_ends.insert(decl);
                }

                return;
            }

            at[position_of(node)].push_back(decl);
            const bool closed = call != nullptr && (AST::is_settled_call(*call) || AST::calls_a_types_own_operator(*call));
            (closed ? settled : unsettled).insert(decl);
        }

        void runs_by_type(const AST::Node &) override { counts++; }
    };

    // the type of every value a body works with
    struct HeldTypes : AST::RecursiveVisitor
    {
        std::vector<AST::ValueType> types;

        void visitVarDecl(AST::VarDeclNode &node) override
        {
            types.push_back(node.type());
            AST::RecursiveVisitor::visitVarDecl(node);
        }

    protected:
        AST::ExprNode *rewrite_value_edge(AST::ExprNode *expr) override
        {
            note(expr);
            return AST::RecursiveVisitor::rewrite_value_edge(expr);
        }

        AST::ExprNode *rewrite_place_edge(AST::ExprNode *expr) override
        {
            note(expr);
            return AST::RecursiveVisitor::rewrite_place_edge(expr);
        }

    private:
        void note(AST::ExprNode *expr)
        {
            if (expr != nullptr) {
                types.push_back(expr->result_type());
            }
        }
    };

    bool holds(const AST::FunctionDeclNode &decl, const std::function<bool(const AST::ValueType &)> &asked)
    {
        HeldTypes held;
        held.types.push_back(decl.get_return_type());

        for (const AST::VarDeclNode *arg : decl.args) {
            if (arg != nullptr) {
                held.types.push_back(arg->type());
            }
        }

        if (decl.body != nullptr) {
            decl.body->accept(held);
        }

        return std::ranges::any_of(held.types, asked);
    }

    // is an optional of a carrier anywhere in a value of this type
    bool holds_optional(const AST::ValueType &type, std::set<const AST::ComplexType *> &seen)
    {
        if (type.is_pointer()) {
            return holds_optional(type.pointee(), seen);
        }

        if (!type.has_complex_type() || type.get_complex_type() == nullptr) {
            return false;
        }

        const AST::ComplexType *complex = type.get_complex_type();

        if (!seen.insert(complex).second) {
            return false;
        }

        if (complex->is_optional && AST::mentions_law_carrier(type.optional_payload())) {
            return true;
        }

        if (std::ranges::any_of(complex->instantiation_args, [&](const AST::ValueType &one) { return holds_optional(one, seen); })) {
            return true;
        }

        for (size_t i = 0; AST::mentions_law_carrier(type) && i < complex->property_count(); i++) {
            if (holds_optional(complex->get_property_type(i), seen)) {
                return true;
            }
        }

        return false;
    }

    // everything written in an arm of a `const if`, which a type may leave out
    struct ConstArms : AST::RecursiveVisitor
    {
        std::set<Position> written;
        size_t depth = 0;

        void visit_const_if(AST::ConstIfNode &node) override
        {
            depth++;
            AST::RecursiveVisitor::visit_const_if(node);
            depth--;
        }

    protected:
        AST::ExprNode *rewrite_value_edge(AST::ExprNode *expr) override
        {
            note(expr);
            return AST::RecursiveVisitor::rewrite_value_edge(expr);
        }

        AST::ExprNode *rewrite_place_edge(AST::ExprNode *expr) override
        {
            note(expr);
            return AST::RecursiveVisitor::rewrite_place_edge(expr);
        }

        void statement_edge(AST::Node *node) override
        {
            note(node);
            AST::RecursiveVisitor::statement_edge(node);
        }

    private:
        void note(const AST::Node *node)
        {
            if (depth > 0 && node != nullptr) {
                written.insert(position_of(*node));
            }
        }
    };

    // `at_types` is `at_carriers` with one type in each carrier's place. a `const` on what stands there
    // is how the place was reached, which no reading of a value asks
    bool match(const AST::ValueType &at_carriers, const AST::ValueType &at_types, Bound &bound, size_t depth)
    {
        if (depth > 32) {
            return false;
        }

        if (at_carriers.has_complex_type() && at_carriers.get_complex_type() != nullptr
            && at_carriers.get_complex_type()->law_carrier_of != nullptr) {
            const AST::ComplexType *carrier = at_carriers.get_complex_type();
            const AST::ValueType placed = AST::ValueType::make_mutable(at_types);

            for (const auto &[already, type] : bound) {
                if (already == carrier) {
                    return type == placed;
                }
            }

            bound.emplace_back(carrier, placed);
            return true;
        }

        if (at_carriers.is_pointer() || at_types.is_pointer()) {
            return at_carriers.is_pointer() && at_types.is_pointer() && at_carriers.is_nullable() == at_types.is_nullable()
                && match(at_carriers.pointee(), at_types.pointee(), bound, depth + 1);
        }

        if (!AST::mentions_law_carrier(at_carriers)) {
            return AST::ValueType::make_mutable(at_carriers) == AST::ValueType::make_mutable(at_types);
        }

        if (!at_carriers.has_complex_type() || !at_types.has_complex_type()) {
            return false;
        }

        const AST::ComplexType *left = at_carriers.get_complex_type();
        const AST::ComplexType *right = at_types.get_complex_type();

        // a tagged optional has no arguments of its own: its payload is what stands in it
        if (left->is_optional || right->is_optional) {
            return left->is_optional && right->is_optional
                && match(at_carriers.optional_payload(), at_types.optional_payload(), bound, depth + 1);
        }

        if (left->template_or_self() != right->template_or_self() || left->instantiation_args.size() != right->instantiation_args.size()) {
            return false;
        }

        for (size_t i = 0; i < left->instantiation_args.size(); i++) {
            if (!match(left->instantiation_args[i], right->instantiation_args[i], bound, depth + 1)) {
                return false;
            }
        }

        return true;
    }

    // the type a function belongs to: a constructor's is what it makes
    const AST::ComplexType *type_of(const AST::FunctionDeclNode &decl)
    {
        if (decl.owner_type != nullptr || !decl.is_constructor() || !decl.get_return_type().has_complex_type()) {
            return decl.owner_type;
        }

        return decl.get_return_type().get_complex_type();
    }

    std::vector<AST::ValueType> arguments_of(const AST::FunctionDeclNode &decl)
    {
        if (!decl.instantiation_args.empty()) {
            return decl.instantiation_args;
        }

        const AST::ComplexType *type = type_of(decl);
        return type != nullptr ? type->instantiation_args : std::vector<AST::ValueType> {};
    }

    // one function the compiler wrote for each instance of a type: it has no template, its type's is the one
    bool one_the_compiler_wrote(const AST::FunctionDeclNode &a, const AST::FunctionDeclNode &b)
    {
        const AST::ComplexType *left = type_of(a);
        const AST::ComplexType *right = type_of(b);

        return a.is_implicitly_generated && b.is_implicitly_generated && a.template_ref == nullptr && b.template_ref == nullptr
            && left != nullptr && right != nullptr && left->template_or_self() == right->template_or_self()
            && a.func_name() == b.func_name() && a.args.size() == b.args.size() && AST::is_copy_function(&a) == AST::is_copy_function(&b);
    }

    // a type with each carrier in it replaced by what stands in its place
    AST::ValueType placed(const AST::ValueType &type, const Bound &bound, AST::TypeRegistry &types)
    {
        if (type.has_complex_type() && type.get_complex_type()->law_carrier_of != nullptr) {
            for (const auto &[carrier, stands] : bound) {
                if (carrier == type.get_complex_type()) {
                    return stands;
                }
            }

            return type;
        }

        if (!type.has_complex_type() || !type.get_complex_type()->is_instantiated() || !AST::mentions_law_carrier(type)) {
            return type;
        }

        std::vector<AST::ValueType> arguments;

        for (const AST::ValueType &argument : type.get_complex_type()->instantiation_args) {
            arguments.push_back(placed(argument, bound, types));
        }

        const auto *tmpl = type.get_complex_type()->template_or_self();
        return AST::ValueType::make_complex(types.get_or_create_instantiation(const_cast<AST::ComplexType *>(tmpl), arguments));
    }

    class Comparison
    {
    public:
        Comparison(
            AST::Bundle &bundle,
            const Bound &bound,
            AST::LawTypeUse may
        ) :
            _bundle(bundle), _bound(bound), _may(may)
        {};

        std::optional<std::string> bodies(const AST::FunctionDeclNode &at_carriers, const AST::FunctionDeclNode &at_types)
        {
            if (!_seen.emplace(&at_carriers, &at_types).second) {
                return std::nullopt;
            }

            if (at_carriers.body == nullptr || at_types.body == nullptr) {
                return at_carriers.body == nullptr && at_types.body == nullptr
                    ? std::nullopt
                    : std::optional(fmt::format("'{}' has a body at only one of them", at_carriers.func_name()));
            }

            ChosenCalls carriers;
            ChosenCalls types;
            carriers.law = at_carriers.is_law() ? &at_carriers : nullptr;
            types.law = at_types.is_law() ? &at_types : nullptr;
            at_carriers.body->accept(carriers);
            at_types.body->accept(types);

            const bool runs_more = types.counts > carriers.counts
                || !std::ranges::includes(carriers.copies_and_ends, types.copies_and_ends);

            if (_may == AST::LawTypeUse::t_name && holds(at_carriers, [](const AST::ValueType &type) { return AST::mentions_law_carrier(type); })) {
                return fmt::format("'{}' holds one", at_carriers.func_name());
            }

            if (_may != AST::LawTypeUse::t_any && runs_more) {
                return fmt::format("'{}' copies one or ends one there, which may run code of its own", at_carriers.func_name());
            }

            ConstArms arms;

            if (at_carriers.template_ref != nullptr && at_carriers.template_ref->body != nullptr) {
                at_carriers.template_ref->body->accept(arms);
            }

            for (const auto &[position, chosen] : types.at) {
                if (!carriers.at.contains(position)) {
                    return fmt::format("'{}' calls '{}' there and nowhere else", at_carriers.func_name(), name_of(chosen.front()));
                }
            }

            for (const auto &[position, chosen] : carriers.at) {
                const auto there = types.at.find(position);

                if (there == types.at.end()) {
                    const bool absent = arms.written.contains(position)
                        || std::ranges::all_of(chosen, [&](const AST::FunctionDeclNode *decl) { return is_builtin_answer(decl); });

                    if (absent) {
                        continue;
                    }

                    return fmt::format("'{}' does not call '{}' there", at_carriers.func_name(), name_of(chosen.front()));
                }

                if (there->second.size() != chosen.size()) {
                    return fmt::format("'{}' calls '{}' another number of times there", at_carriers.func_name(), name_of(chosen.front()));
                }

                for (size_t i = 0; i < chosen.size(); i++) {
                    if (const std::optional<std::string> differs = calls(at_carriers, chosen[i], there->second[i])) {
                        return differs;
                    }
                }
            }

            return std::nullopt;
        }

    private:
        AST::Bundle &_bundle;
        const Bound &_bound;
        AST::LawTypeUse _may;
        std::set<std::pair<const AST::FunctionDeclNode *, const AST::FunctionDeclNode *>> _seen;

        static std::string name_of(const AST::FunctionDeclNode *decl)
        {
            return decl != nullptr ? decl->func_name() : "something with no name";
        }

        const AST::ValueType *standing_for(const AST::ComplexType *carrier) const
        {
            const auto found = std::ranges::find_if(_bound, [&](const auto &pair) { return pair.first == carrier; });
            return found != _bound.end() ? &found->second : nullptr;
        }

        // the carrier whose answer this is, an operator's by the operands it names
        static const AST::ComplexType *answering(const AST::FunctionDeclNode &decl)
        {
            if (decl.owner_type != nullptr && decl.owner_type->law_carrier_of != nullptr) {
                return decl.owner_type;
            }

            // a conformance of the carrier states the requirement
            std::vector<const AST::ComplexType *> named;

            for (const AST::VarDeclNode *arg : decl.args) {
                if (arg != nullptr) {
                    AST::law_carriers_in(arg->type(), named);
                }
            }

            const AST::ComplexType *interface = decl.answered_requirement != nullptr ? decl.answered_requirement->owner_type : nullptr;

            for (const AST::ComplexType *carrier : named) {
                for (const AST::ValueType &one : carrier->conformances()) {
                    if (interface != nullptr && one.get_complex_type()->template_or_self() == interface->template_or_self()) {
                        return carrier;
                    }
                }
            }

            return nullptr;
        }

        // an operator requirement a type with no declaration answers by what the operator means there
        bool is_builtin_answer(const AST::FunctionDeclNode *decl) const
        {
            if (decl == nullptr || !decl->answers_for_carrier || !decl->is_operator()) {
                return false;
            }

            const AST::ComplexType *carrier = answering(*decl);
            const AST::ValueType *type = carrier != nullptr ? standing_for(carrier) : nullptr;

            return type != nullptr && !type->has_complex_type();
        }

        bool answers(const AST::FunctionDeclNode &answer, const AST::FunctionDeclNode &chosen) const
        {
            const AST::ComplexType *carrier = answering(answer);
            const AST::ValueType *type = carrier != nullptr ? standing_for(carrier) : nullptr;
            const AST::FunctionDeclNode *requirement = answer.answered_requirement;

            if (type == nullptr || requirement == nullptr || !type->has_complex_type()) {
                return false;
            }

            AST::TypeRegistry &types = _bundle.collector.type_registry;
            const AST::ComplexType *declared = type->get_complex_type();
            const AST::FunctionDeclNode *stated = requirement->template_or_self();

            for (const AST::ValueType &interface : carrier->conformances()) {
                const std::vector<AST::FunctionDeclNode *> &requirements = AST::interface_requirements(interface.get_complex_type()->template_or_self());
                const auto slot = std::ranges::find_if(requirements, [&](const AST::FunctionDeclNode *one) {
                    return one == requirement || one == stated;
                });

                if (slot == requirements.end()) {
                    continue;
                }

                const AST::ValueType wanted = placed(interface, _bound, types);

                if (std::ranges::none_of(declared->conformances(), [&](const AST::ValueType &one) { return one == wanted; })) {
                    continue;
                }

                const size_t k = static_cast<size_t>(slot - requirements.begin());
                const std::vector<AST::FunctionDeclNode *> slots = AST::interface_implementations(declared, wanted, types);
                const AST::FunctionDeclNode *own = k < slots.size() ? slots[k] : nullptr;

                if (own == nullptr) {
                    own = AST::operator_answer(declared, wanted, **slot, types, _bundle.collector.functions);
                }

                if (own != nullptr && (own == &chosen || own == chosen.template_ref
                    || (own->template_ref != nullptr && own->template_ref == chosen.template_ref))) {
                    return true;
                }
            }

            return false;
        }

        std::optional<std::string> calls(
            const AST::FunctionDeclNode &body,
            const AST::FunctionDeclNode *at_carriers,
            const AST::FunctionDeclNode *at_types
        )
        {
            const auto differs = [&]() {
                return fmt::format("the call of '{}' in '{}' chooses another declaration there", name_of(at_carriers), body.func_name());
            };

            if (at_carriers == nullptr || at_types == nullptr) {
                return differs();
            }

            if (at_carriers == at_types) {
                return std::nullopt;
            }

            if (at_carriers->answers_for_carrier) {
                return answers(*at_carriers, *at_types) ? std::nullopt : std::optional(differs());
            }

            const bool written_for = one_the_compiler_wrote(*at_carriers, *at_types);

            if (at_carriers->template_ref != at_types->template_ref || (at_carriers->template_ref == nullptr && !written_for)) {
                return differs();
            }

            const std::vector<AST::ValueType> generic = arguments_of(*at_carriers);
            const std::vector<AST::ValueType> concrete = arguments_of(*at_types);
            Bound bound = _bound;

            if (generic.size() != concrete.size()) {
                return differs();
            }

            for (size_t i = 0; i < generic.size(); i++) {
                if (!match(generic[i], concrete[i], bound, 0)) {
                    return differs();
                }
            }

            return bodies(*at_carriers, *at_types);
        }
    };
};

bool AST::is_settled_call(const AST::FunctionCallExprNode &call)
{
    if (call.decl == nullptr || call.explicit_type_args.empty()) {
        return false;
    }

    // a block's own names are the body's
    const Namespace *asked = call.lookup_namespace;

    while (asked != nullptr && asked->is_lexical()) {
        asked = asked->parent();
    }

    const FunctionDeclNode &declared = *call.decl->template_or_self();

    if (asked == nullptr || declared.ast_namespace != asked || call.arguments.size() != call.decl->args.size()) {
        return false;
    }

    for (size_t i = 0; i < call.arguments.size(); i++) {
        if (!handed_as_written(call.arguments[i], call.decl->parameter_type(i))) {
            return false;
        }
    }

    return true;
}

std::vector<AST::ChosenCall> AST::chosen_calls(const AST::FunctionDeclNode &decl)
{
    std::vector<ChosenCall> found;

    if (decl.body != nullptr) {
        ChosenCalls calls;
        decl.body->accept(calls);

        for (const auto &[position, chosen] : calls.at) {
            for (const FunctionDeclNode *callee : chosen) {
                found.push_back({ callee, !calls.unsettled.contains(callee) && calls.settled.contains(callee) });
            }
        }
    }

    return found;
}

bool AST::fit_one_call(const AST::FunctionDeclNode &a, const AST::FunctionDeclNode &b)
{
    const auto least = [](const FunctionDeclNode &decl) {
        return static_cast<size_t>(std::ranges::count_if(decl.args, [](const VarDeclNode *arg) {
            return arg == nullptr || arg->init_expr == nullptr;
        }));
    };

    // the last one may gather however many are written
    const auto takes = [](const FunctionDeclNode &decl, size_t count) {
        return count <= decl.args.size() || AST::construct_param_of(decl) != nullptr;
    };

    return takes(a, least(b)) && takes(b, least(a));
}

std::vector<AST::LawPlacement> AST::law_placements(AST::Bundle &bundle, const std::vector<const AST::FunctionDeclNode *> &roots)
{
    std::vector<LawPlacement> placements;
    std::set<const FunctionDeclNode *> seen;

    const auto over_a_carrier = [](const FunctionDeclNode &decl) {
        return is_over_law_carrier(decl) || std::ranges::any_of(arguments_of(decl), [](const ValueType &type) { return mentions_law_carrier(type); });
    };

    const auto instances_of = [&](const FunctionDeclNode &root) {
        std::vector<const FunctionDeclNode *> found;

        if (root.template_ref != nullptr) {
            found.assign(root.template_ref->instances.begin(), root.template_ref->instances.end());
            return found;
        }

        for (auto &module : bundle.modules) {
            for (const FunctionDeclNode *decl : module->nodes.of_type<FunctionDeclNode>()) {
                if (one_the_compiler_wrote(root, *decl)) {
                    found.push_back(decl);
                }
            }
        }

        return found;
    };

    for (const FunctionDeclNode *root : roots) {
        if (root == nullptr || (root->template_ref == nullptr && !root->is_implicitly_generated) || root->is_builtin()
            || root->answers_for_carrier || !over_a_carrier(*root) || !seen.insert(root).second) {
            continue;
        }

        const std::vector<ValueType> generic = arguments_of(*root);

        for (const FunctionDeclNode *instance : instances_of(*root)) {
            if (instance == nullptr || over_a_carrier(*instance)) {
                continue;
            }

            const std::vector<ValueType> concrete = arguments_of(*instance);
            LawPlacement placement { root, instance, {} };

            bool placed = generic.size() == concrete.size();

            for (size_t i = 0; placed && i < generic.size(); i++) {
                placed = !contains_type_param(concrete[i]) && match(generic[i], concrete[i], placement.bound, 0);
            }

            if (placed) {
                placements.push_back(std::move(placement));
            }
        }
    }

    return placements;
}

bool AST::forms_optional(
    const AST::FunctionDeclNode &at_carriers,
    const std::function<bool(const AST::FunctionDeclNode &)> &reads_body
)
{
    std::set<const FunctionDeclNode *> seen;
    std::set<const ComplexType *> types;
    std::vector<const FunctionDeclNode *> pending { &at_carriers };

    while (!pending.empty()) {
        const FunctionDeclNode *decl = pending.back();
        pending.pop_back();

        if (decl == nullptr || !seen.insert(decl).second) {
            continue;
        }

        if (holds(*decl, [&](const ValueType &type) { return holds_optional(type, types); })) {
            return true;
        }

        if (decl->body == nullptr || !reads_body(*decl)) {
            continue;
        }

        for (const FunctionDeclNode *run : functions_run_by(*decl)) {
            pending.push_back(run);
        }
    }

    return false;
}

std::optional<std::string> AST::law_disagreement(
    AST::Bundle &bundle,
    const AST::LawPlacement &placement,
    AST::LawTypeUse may
)
{
    Comparison comparison(bundle, placement.bound, may);
    return comparison.bodies(*placement.at_carriers, *placement.at_types);
}
