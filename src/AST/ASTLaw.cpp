#include "AST/ASTLaw.h"

#include "AST/ASTAttributes.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConformance.h"
#include "AST/ASTDetach.h"
#include "AST/ASTFile.h"
#include "AST/ASTLawCarrier.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTNodeReference.h"
#include "AST/ASTOps.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTCopy.h"
#include "AST/ASTRunWalk.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTSymbol.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/ASTUnseenCode.h"
#include "AST/AttributeNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/OperatorNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>

namespace
{
    constexpr const char *k_law_prefix = "law$";
    constexpr const char *k_proof_prefix = "proof$";

    class CollectCalls : public AST::RecursiveVisitor
    {
    public:
        std::vector<AST::FunctionCallExprNode *> calls;

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            calls.push_back(&node);
            RecursiveVisitor::visitFunctionCallExpr(node);
        }
    };

    std::vector<AST::FunctionCallExprNode *> calls_in_statement(const AST::FunctionDeclNode &law)
    {
        const AST::LawStatement statement = AST::law_statement_of(law);
        CollectCalls collect;

        for (AST::ExprNode *premise : statement.premises) {
            if (premise != nullptr) {
                premise->accept(collect);
            }
        }

        if (statement.claim != nullptr) {
            statement.claim->accept(collect);
        }

        return collect.calls;
    }

    bool is_bodyless_intrinsic(const AST::FunctionDeclNode *decl)
    {
        return decl != nullptr && decl->intrinsic.has_value() && decl->body == nullptr;
    }
};

std::string AST::law_function_name(const std::string &name)
{
    return k_law_prefix + name;
}

std::string AST::proof_function_name(const std::string &name)
{
    return k_proof_prefix + name;
}

AST::LawTargets AST::resolve_law_targets(AST::Bundle &bundle, const AST::FunctionDeclNode &law, const AST::ComplexType *conformer)
{
    LawTargets targets;
    const AST::Namespace *home = law.ast_namespace;

    const auto add = [&](const std::vector<FunctionDeclNode *> &found) {
        for (FunctionDeclNode *decl : found) {
            // a requirement is answered by what the conformer wrote
            if (conformer != nullptr && decl->is_interface_requirement()) {
                for (FunctionDeclNode *answer : find_member_functions(conformer, decl->func_name())) {
                    targets.decls.push_back(answer);
                }

                continue;
            }

            targets.decls.push_back(decl);
        }
    };

    // a law names what its module reaches, like any written name
    const Reach reach = Reach::of(law.declared_in.module);

    for (const FunctionDeclNode::LawTarget &target : law.law_targets) {
        const std::string &name = target.path.back();
        std::vector<FunctionDeclNode *> found;

        if (target.path.size() == 1) {
            if (law.law_owner != nullptr && law.law_owner->kind == ComplexTypeKind::t_interface) {
                found = find_member_functions(law.law_owner, name);
            }

            if (found.empty() && home != nullptr) {
                found = bundle.collector.functions.overloads(name, *home, reach);
            }
        }
        else {
            const std::vector<std::string> prefix(target.path.begin(), target.path.end() - 1);
            std::string spelled;

            for (const std::string &part : prefix) {
                spelled += (spelled.empty() ? "" : "::") + part;
            }

            // a type's member, then a namespace's function
            const Symbol *symbol = home != nullptr ? bundle.collector.namespaces.find_symbol_in_scope(spelled, *home, reach) : nullptr;

            if (symbol == nullptr) {
                symbol = bundle.collector.namespaces.find_symbol(spelled);
            }

            if (symbol != nullptr && symbol->type() == SymbolType::t_type && symbol->node.has_type<TypeDeclNode>()) {
                const ComplexType *owner = &symbol->node.get<TypeDeclNode>().complex_type();
                found = find_member_functions(owner, name);

                for (FunctionDeclNode *member : find_static_functions(owner, name)) {
                    found.push_back(member);
                }
            }
            else if (const Namespace *ns = bundle.collector.namespaces.get(prefix)) {
                found = bundle.collector.functions.declared_overloads(name, *ns, reach);
            }
        }

        if (found.empty()) {
            targets.unknown.push_back(target.token);
        }

        add(found);
    }

    return targets;
}

std::string AST::reached_name(const AST::FunctionDeclNode &decl)
{
    return decl.is_init() && decl.owner_type != nullptr
        ? fmt::format("{}::init", decl.owner_type->name.value_or("<anonymous>"))
        : decl.func_name();
}

std::string AST::law_display_name(const AST::FunctionDeclNode &decl)
{
    const std::string decorated = decl.func_name();
    const size_t separator = decorated.find('$');

    return separator == std::string::npos ? decorated : decorated.substr(separator + 1);
}

std::string AST::law_qualified_name(const AST::FunctionDeclNode &law)
{
    const AST::Namespace *ns = law.ast_namespace != nullptr ? law.ast_namespace->declaring_namespace() : nullptr;
    const std::string prefix = ns != nullptr ? ns->full_name() : "";

    return prefix.empty() ? law_display_name(law) : prefix + ECO_NAMESPACE_SEPARATOR + law_display_name(law);
}

std::string AST::law_obligation_name(const AST::LawObligation &obligation)
{
    return obligation.conformer->namespaced_type_name() + ECO_NAMESPACE_SEPARATOR + law_display_name(*obligation.law);
}

TokenReference AST::law_name_token(const AST::FunctionDeclNode &law)
{
    return law.declaration_token.has_value() ? law.declaration_token.value() : law.name_token.value();
}

AST::LawStatement AST::law_statement_of(const AST::FunctionDeclNode &law)
{
    LawStatement statement;

    if (!law.is_law() || law.body == nullptr) {
        return statement;
    }

    for (const AST::NodeReference &child : law.body->children) {
        if (child.has_type<AST::VarDeclNode>()) {
            if (const auto &premise = child.get<AST::VarDeclNode>(); premise.law_premise) {
                statement.premises.push_back(premise.init_expr);
            }
        }
        else if (child.has_type<AST::ReturnNode>()) {
            statement.claim = child.get<AST::ReturnNode>().expr;
        }
        else if (child.has_type<AST::ScopeNode>()) {
            auto &hoist = child.get<AST::ScopeNode>();

            if (!hoist.children.empty() && hoist.children.back().has_type<AST::ReturnNode>()) {
                statement.claim = hoist.children.back().get<AST::ReturnNode>().expr;
            }
        }
    }

    return statement;
}

bool AST::law_is_axiom(const AST::FunctionDeclNode &law)
{
    // where the attribute was refused, the law is an ordinary one
    return law.is_law_or_proof()
        && law.declared_in.module != nullptr && law.declared_in.module->writes_compiler_attributes
        && law.attributes.get_first(std::string(AST::compiler_attribute::axiom)) != nullptr;
}

std::optional<std::string> AST::axiom_refusal(const AST::FunctionDeclNode &law)
{
    if (!law_is_axiom(law)) {
        return std::nullopt;
    }

    if (law.is_proof() || law.proof_decl != nullptr) {
        return "An axiom is accepted without proof, so it cannot have one.";
    }

    if (law.law_owner != nullptr) {
        return "A law of an interface is owed by every conformer, so it cannot be assumed for them.";
    }

    bool names_one = false;

    for (const AST::FunctionCallExprNode *call : calls_in_statement(law)) {
        if (call->decl == nullptr) {
            return std::string("An axiom states what an intrinsic computes, and this call names no function.");
        }

        if (call->decl->body != nullptr) {
            return fmt::format(
                "An axiom states what an intrinsic computes, and '{}' is not one: a function with a body is "
                "proven from that body.",
                call->decl->func_name()
            );
        }

        if (!is_bodyless_intrinsic(call->decl)) {
            return fmt::format(
                "An axiom states what an intrinsic computes, and '{}' is not one.",
                call->decl->func_name()
            );
        }

        names_one = true;
    }

    if (!names_one) {
        return std::string("An axiom states what an intrinsic computes, and this one names none.");
    }

    return std::nullopt;
}

std::optional<std::string> AST::law_same_refusal(
    const AST::FunctionCallExprNode &call,
    const AST::FunctionDeclNode *current_function
)
{
    if (builtin_kind_of(call.decl) != BuiltinKind::t_law_same) {
        return std::nullopt;
    }

    // `===` mints the call. a written one is the spelling that operator replaced
    if (!call.token_function_name.is_minted()) {
        return "Two values built the same way are compared with '===' - write 'a === b' rather than 'law::same(a, b)'.";
    }

    if (current_function != nullptr && current_function->is_law_or_proof()) {
        return std::nullopt;
    }

    return "'===' states that two values are one value, and only a law or a proof can state that. "
           "Compare them with '==' here.";
}

AST::FunctionCallExprNode *AST::call_under(AST::ExprNode *expr)
{
    for (size_t depth = 0; expr != nullptr && depth < 16; depth++) {
        expr = strip_implicit_casts(expr);

        switch (expr->get_node_type()) {
        case NodeType::n_expr_call:
            return static_cast<FunctionCallExprNode *>(expr);

        case NodeType::n_expr_addrof:
            expr = static_cast<AddrOfExprNode *>(expr)->operand;
            break;

        case NodeType::n_expr_deref:
            expr = static_cast<DerefExprNode *>(expr)->operand;
            break;

        case NodeType::n_expr_temp_bind:
            expr = static_cast<TemporaryBindExprNode *>(expr)->body;
            break;

        default:
            return nullptr;
        }
    }

    return nullptr;
}

AST::FunctionCallExprNode *AST::law_defined_operand(const AST::FunctionCallExprNode &call)
{
    if (builtin_kind_of(call.decl) != BuiltinKind::t_law_defined || call.arguments.size() != 1) {
        return nullptr;
    }

    return call_under(call.arguments[0]);
}

std::optional<std::string> AST::law_defined_refusal(
    const AST::FunctionCallExprNode &call,
    const AST::FunctionDeclNode *current_function
)
{
    const std::optional<BuiltinKind> kind = builtin_kind_of(call.decl);

    if (kind != BuiltinKind::t_law_defined && kind != BuiltinKind::t_law_fits) {
        return std::nullopt;
    }

    if (current_function != nullptr && current_function->is_law_or_proof()) {
        return std::nullopt;
    }

    if (kind == BuiltinKind::t_law_fits) {
        return "'law::fits' states that a program can hold every sequence in its argument, and only a law or a "
               "proof can state that.";
    }

    return "'law::defined' states that evaluating its argument reaches no stop, and only a law or a proof "
           "can state that.";
}

std::optional<std::string> AST::law_decreases_refusal(
    const AST::FunctionCallExprNode &call,
    const AST::FunctionDeclNode *current_function,
    bool leads_a_loop
)
{
    if (builtin_kind_of(call.decl) != BuiltinKind::t_law_decreases) {
        return std::nullopt;
    }

    if (current_function != nullptr && current_function->member_kind == MemberKind::t_proof) {
        return std::nullopt;
    }

    if (leads_a_loop && (current_function == nullptr || !current_function->is_law_or_proof())) {
        return std::nullopt;
    }

    return "'law::decreases' names what an induction is on: a proof's, or a 'while' or 'for' loop's as the "
           "first thing in its body.";
}

std::optional<std::string> AST::law_invariant_refusal(const AST::FunctionCallExprNode &call, bool leads_a_loop)
{
    if (builtin_kind_of(call.decl) != BuiltinKind::t_law_invariant) {
        return std::nullopt;
    }

    if (leads_a_loop) {
        return std::nullopt;
    }

    return "'law::invariant' states what holds each time a loop's condition is tested, so it is the first "
           "thing in the body of a 'while' or a 'for'.";
}

bool AST::is_specification(const AST::FunctionDeclNode *decl)
{
    return decl != nullptr && decl->is_specification;
}

std::optional<std::string> AST::specification_call_refusal(
    const AST::FunctionDeclNode &callee,
    const AST::FunctionDeclNode *current_function,
    bool in_law_step
)
{
    if (!is_specification(&callee) || in_law_step) {
        return std::nullopt;
    }

    if (current_function != nullptr && (current_function->is_law_or_proof() || is_specification(current_function))) {
        return std::nullopt;
    }

    return fmt::format(
        "'{}' is a 'law function', which no program runs: only a law, a proof, another 'law function' "
        "or a 'law::' step's argument can call it.",
        callee.namespaced_func_name()
    );
}

std::optional<std::string> AST::static_constant_refusal(const AST::StaticPropertyExprNode &node)
{
    if (node.decl == nullptr) {
        return "a static property that did not parse";
    }

    if (!node.result_type().is_const()) {
        return fmt::format(
            "the static property '{}', which is not 'const': it is shared state any function may write",
            node.decl->name_full()
        );
    }

    // one storage for the process, and the image seats it too, with what its own version writes
    if (node.owner.has_complex_type() && AST::is_unseen_type(*node.owner.get_complex_type())) {
        return fmt::format(
            "the static property '{}' of a framework, which a later version of its image may start at another value",
            node.decl->name_full()
        );
    }

    return std::nullopt;
}

std::vector<AST::ExprNode *> AST::checked_invariant_conjuncts(AST::ExprNode *holds)
{
    std::vector<ExprNode *> conjuncts;
    std::vector<ExprNode *> pending { holds };

    // left to right, so the first conjunct that calls a specification ends the list
    while (!pending.empty()) {
        ExprNode *expr = pending.back();
        pending.pop_back();

        if (expr == nullptr) {
            continue;
        }

        ExprNode *peeled = strip_implicit_casts(expr);

        if (peeled->get_node_type() == NodeType::n_expr_binary) {
            auto *bin = static_cast<BinaryExprNode *>(peeled);

            if (bin->op_node != nullptr && bin->op_node->op != nullptr
                && bin->op_node->op->type == Token::Type::t_logical_and) {
                pending.push_back(bin->rhs);
                pending.push_back(bin->lhs);
                continue;
            }
        }

        CollectCalls collect;
        expr->accept(collect);

        const bool specifies = std::any_of(collect.calls.begin(), collect.calls.end(), [](const FunctionCallExprNode *call) {
            return is_specification(call->decl);
        });

        if (specifies) {
            return conjuncts;
        }

        conjuncts.push_back(expr);
    }

    // none calls one: the condition as written, one check
    return { holds };
}

std::vector<const AST::FunctionCallExprNode *> AST::leading_loop_steps(const AST::ScopeNode &body)
{
    std::vector<const FunctionCallExprNode *> steps;

    for (const NodeReference &child : body.children) {
        if (!child.has() || child.node()->get_node_type() == NodeType::n_release) {
            continue;
        }

        if (child.node()->get_node_type() != NodeType::n_expr_call) {
            break;
        }

        const auto &call = static_cast<const FunctionCallExprNode &>(*child.node());
        const std::optional<BuiltinKind> kind = builtin_kind_of(call.decl);

        if (kind != BuiltinKind::t_law_invariant && kind != BuiltinKind::t_law_decreases) {
            break;
        }

        steps.push_back(&call);
    }

    return steps;
}

std::unordered_set<const AST::FunctionDeclNode *> AST::axiom_vouched_functions(AST::Bundle &bundle)
{
    std::unordered_set<const AST::FunctionDeclNode *> vouched;

    for (auto &module : bundle.modules) {
        for (AST::File &file : module->files()) {
            if (file.root == nullptr) {
                continue;
            }

            for (const AST::NodeReference &child : file.root->children) {
                if (!child.has_type<AST::FunctionDeclNode>()) {
                    continue;
                }

                const auto &law = child.get<AST::FunctionDeclNode>();

                if (!law.is_law() || !law_is_axiom(law) || axiom_refusal(law).has_value()) {
                    continue;
                }

                for (const AST::FunctionCallExprNode *call : calls_in_statement(law)) {
                    vouched.insert(call->decl);
                }
            }
        }
    }

    return vouched;
}

std::vector<const AST::FunctionDeclNode *> AST::law_statement_callees(const AST::FunctionDeclNode &law)
{
    std::vector<const AST::FunctionDeclNode *> callees;

    for (const AST::FunctionCallExprNode *call : calls_in_statement(law)) {
        if (call->decl != nullptr) {
            callees.push_back(call->decl);
        }
    }

    return callees;
}

std::vector<const AST::FunctionDeclNode *> AST::law_statement_runs(const AST::FunctionDeclNode &law)
{
    const LawStatement statement = law_statement_of(law);
    std::vector<Node *> written(statement.premises.begin(), statement.premises.end());
    written.push_back(statement.claim);

    std::vector<const FunctionDeclNode *> found = functions_run_by(written);

    // what ends in the statement, or in a `law function`, ends in no program
    std::erase_if(found, [](const FunctionDeclNode *run) { return RunningCode::is_teardown(*run); });

    for (size_t i = 0; i < found.size(); i++) {
        if (!is_specification(found[i])) {
            continue;
        }

        for (const FunctionDeclNode *run : functions_run_by(*found[i])) {
            // nor is a copy made there
            const bool planted = RunningCode::is_teardown(*run) || AST::is_copy_function(run);

            if (!planted && std::find(found.begin(), found.end(), run) == found.end()) {
                found.push_back(run);
            }
        }
    }

    return found;
}

std::vector<const AST::FunctionDeclNode *> AST::law_subjects(AST::Bundle &bundle, const AST::FunctionDeclNode &law)
{
    std::vector<const FunctionDeclNode *> found = law_statement_runs(law);

    const auto add = [&](const FunctionDeclNode *decl) {
        if (std::find(found.begin(), found.end(), decl) == found.end()) {
            found.push_back(decl);
        }
    };

    for (const FunctionDeclNode *target : resolve_law_targets(bundle, law, nullptr).decls) {
        // a requirement's answers are what a claim about it runs
        if (target->is_interface_requirement()) {
            continue;
        }

        if (target->is_generic()) {
            std::for_each(target->instances.begin(), target->instances.end(), add);
        }
        else {
            add(target);
        }
    }

    return found;
}

AST::FunctionDeclNode *AST::find_inherited_law(const AST::ComplexType &conformer, const std::string &name)
{
    const std::string wanted = law_function_name(name);

    for (const AST::ValueType &interface : conformer.conformances()) {
        if (!interface.is_interface()) {
            continue;
        }

        for (AST::FunctionDeclNode *law : interface.get_complex_type()->template_or_self()->law_members()) {
            if (law->is_law() && law->func_name() == wanted) {
                return law;
            }
        }
    }

    return nullptr;
}

std::vector<AST::LawObligation> AST::law_obligations(AST::Bundle &bundle)
{
    std::vector<LawObligation> owed;
    AST::TypeRegistry &types = bundle.collector.type_registry;

    for (auto &module : bundle.modules) {
        if (!module->checks_laws) {
            continue;
        }

        for (AST::TypeDeclNode *node : module->nodes.of_type<AST::TypeDeclNode>()) {
            AST::ComplexType &declared = node->complex_type();

            // a generic conformer owes its laws at its parameters' carriers, under their constraints' laws
            AST::LawCarriers carriers;
            AST::ComplexType *at_carriers = nullptr;

            if (node->is_generic() && node->name_token.has_value()) {
                bool owes = false;

                for (const AST::ValueType &interface : declared.conformances()) {
                    owes = owes || (interface.is_interface()
                        && !interface.get_complex_type()->template_or_self()->law_members().empty());
                }

                if (owes) {
                    carriers = law_carriers_of(
                        bundle,
                        *module,
                        declared.type_parameters,
                        declared.ast_namespace,
                        declared.declared_in,
                        *node->name_token
                    );

                    if (!carriers.carriers.empty()) {
                        at_carriers = types.get_or_create_instantiation(&declared, carriers.carriers);
                    }
                }
            }

            AST::ComplexType &conformer = at_carriers != nullptr ? *at_carriers : declared;

            for (const AST::ValueType &interface : conformer.conformances()) {
                if (!interface.is_interface()) {
                    continue;
                }

                const auto &laws = interface.get_complex_type()->template_or_self()->law_members();
                const bool unread = node->is_generic() && at_carriers == nullptr;

                // an unanswered requirement is the type checker's to report, and leaves nothing to state
                if (laws.empty() || (!unread
                        && first_unmet_requirement(&conformer, interface, types, &bundle.collector.functions))) {
                    continue;
                }

                const AST::TypeSubstitution bound = unread
                    ? AST::TypeSubstitution {}
                    : conformance_bindings(&conformer, interface, types).substitution;

                for (AST::FunctionDeclNode *law : laws) {
                    if (!law->is_law() || !law->is_generic()) {
                        continue;
                    }

                    LawObligation obligation;
                    obligation.conformer = node;
                    obligation.module = module.get();
                    obligation.law = law;

                    for (AST::FunctionDeclNode *proof : declared.law_members()) {
                        if (proof->is_proof() && proof->proven_law != nullptr
                            && (proof->proven_law == law || proof->proven_law->template_ref == law)) {
                            obligation.proof = proof;
                        }
                    }

                    if (unread) {
                        obligation.unchecked = carriers.refusal.empty() ? "a generic type is not checked yet" : carriers.refusal;
                    }
                    else {
                        obligation.carriers = carriers.carriers;
                        obligation.assumed = law_carrier_assumptions(carriers.carriers);

                        for (const AST::TypeParamDecl *param : law->type_parameters) {
                            if (const AST::ValueType *argument = bound.lookup(param)) {
                                obligation.arguments.push_back(*argument);
                            }
                        }

                        if (obligation.arguments.size() != law->type_parameters.size()) {
                            continue;
                        }
                    }

                    owed.push_back(std::move(obligation));
                }
            }
        }
    }

    return owed;
}

namespace
{
    // what an unchecked module keeps for a checked law: an interface's template, an axiom, a struct's
    // invariant, and a law of no type with its proof, which may be lent. a conformer's proof is owed
    // only where it is checked
    bool lendable(const AST::FunctionDeclNode &decl)
    {
        // an invariant is what a checked law assumes of a value of its type
        if (decl.is_generic() || AST::law_is_axiom(decl) || AST::law_is_invariant(decl)) {
            return true;
        }

        const AST::FunctionDeclNode *law = decl.is_proof() ? decl.proven_law : &decl;

        return law != nullptr && law->law_owner == nullptr;
    }
}

void AST::retire_laws(AST::Bundle &bundle, const std::set<std::string> &keeping)
{
    AST::DetachBatch gone;

    for (auto &module : bundle.modules) {
        module->checks_laws = keeping.count(module->name) > 0;

        if (module->checks_laws) {
            continue;
        }

        for (AST::File &file : module->files()) {
            if (file.root == nullptr) {
                continue;
            }

            auto &children = file.root->children;

            const auto retired = std::stable_partition(children.begin(), children.end(), [&](const AST::NodeReference &child) {
                if (!child.has_type<AST::FunctionDeclNode>()) {
                    return true;
                }

                const auto &decl = child.get<AST::FunctionDeclNode>();

                return !decl.is_law_or_proof() || (!keeping.empty() && lendable(decl));
            });

            for (auto it = retired; it != children.end(); ++it) {
                auto &decl = it->get<AST::FunctionDeclNode>();

                if (decl.law_owner != nullptr) {
                    decl.law_owner->forget_law_member(&decl);
                }

                gone.collect(decl);
            }

            children.erase(retired, children.end());
        }
    }

    gone.flush(bundle);
}
