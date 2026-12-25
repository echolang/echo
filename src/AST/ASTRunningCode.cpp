#include "AST/ASTRunningCode.h"

#include "AST/ASTAtomics.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTConstness.h"
#include "AST/ASTCopy.h"
#include "AST/ASTLaw.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRunWalk.h"
#include "AST/ASTUnseenCode.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ReleaseNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/VarDeclNode.h"

#include <algorithm>
#include <iterator>
#include <unordered_set>

namespace
{
    typedef AST::ValueType ValueType;
    typedef AST::ValueTypeKind ValueTypeKind;
    typedef AST::NodeType NodeType;

    template <typename Value>
    void note(std::vector<Value> &into, const Value &value)
    {
        if (std::find(into.begin(), into.end(), value) == into.end()) {
            into.push_back(value);
        }
    }

    // every node of a body where a value may end
    struct EndNodes : AST::RunWalk
    {
        // a call of the library's says what it ends by its types
        bool with_calls = false;
        std::vector<const AST::Node *> found;

    protected:
        void runs(const AST::FunctionDeclNode *, const AST::Node &at, AST::RunBy by) override
        {
            if (with_calls && by == AST::RunBy::t_call) {
                found.push_back(&at);
            }
        }

        void runs_by_type(const AST::Node &at) override { found.push_back(&at); }
    };

    // the only owner of what it is, so whoever takes it may be the one to end it
    bool hands_over_alone(const AST::ExprNode &argument)
    {
        const AST::ExprNode *value = AST::strip_implicit_casts(&argument);

        if (value == nullptr || value->hands_over) {
            return true;
        }

        if (value->bytewise_copy || value->get_node_type() == NodeType::n_expr_retain || AST::storage_of(*value) == AST::StorageClass::t_place) {
            return false;
        }

        const auto *call = value->get_node_type() == NodeType::n_expr_call ? static_cast<const AST::FunctionCallExprNode *>(value) : nullptr;
        return call == nullptr || call->decl == nullptr || !AST::is_copy_function(call->decl);
    }
};

namespace
{
    // a library function over plain values alone: nothing of the program's is in its reach
    bool is_over_plain_values(const AST::FunctionDeclNode &decl)
    {
        return AST::RunningCode::is_supplied(decl) && decl.template_ref == nullptr
            && std::all_of(decl.args.begin(), decl.args.end(), [](const AST::VarDeclNode *arg) {
                const AST::ValueType type = arg != nullptr && arg->has_type() ? AST::value_type_of(arg->type()) : AST::ValueType::make_unknown();

                if (type.is_primitive()) {
                    return true;
                }

                if (!type.is_struct() || type.get_complex_type()->is_instantiated() || !AST::RunningCode::is_supplied_type(*type.get_complex_type())) {
                    return false;
                }

                for (size_t i = 0; i < type.get_complex_type()->property_count(); i++) {
                    const AST::ValueType &held = type.get_complex_type()->get_property_type(i);

                    if (held.is_callable() || held.is_interface()) {
                        return false;
                    }
                }

                return true;
            });
    }

    // whether a body names anything but its own arguments and locals
    struct Outside : AST::RunWalk
    {
        bool reached = false;
        std::vector<const AST::FunctionDeclNode *> callees;

        void visit_static_property(AST::StaticPropertyExprNode &node) override
        {
            reached = reached || AST::static_constant_refusal(node).has_value();
            AST::RunWalk::visit_static_property(node);
        }

    protected:
        void runs(const AST::FunctionDeclNode *decl, const AST::Node &, AST::RunBy by) override
        {
            note<const AST::FunctionDeclNode *>(callees, decl);
            reached = reached || by == AST::RunBy::t_address;
        }

        // the last handle of an object goes, whichever destructor that runs
        void runs_by_type(const AST::Node &) override { reached = true; }
    };
};

bool AST::reads_only_its_arguments(const AST::FunctionDeclNode &decl)
{
    std::unordered_set<const FunctionDeclNode *> seen { &decl };
    std::vector<const FunctionDeclNode *> next { &decl };

    while (!next.empty()) {
        const FunctionDeclNode *one = next.back();
        next.pop_back();

        if (is_over_plain_values(*one)) {
            continue;
        }

        if (one->body == nullptr || one->answers_for_carrier || one->is_interface_requirement()) {
            return false;
        }

        Outside outside;
        const_cast<ScopeNode *>(one->body)->accept(outside);

        if (outside.reached) {
            return false;
        }

        for (const FunctionDeclNode *callee : outside.callees) {
            if (callee == nullptr) {
                return false;
            }

            if (seen.insert(callee).second) {
                next.push_back(callee);
            }
        }
    }

    return true;
}

bool AST::RunningCode::is_supplied_type(const AST::ComplexType &type)
{
    const Module *module = type.template_or_self()->declared_in.module;
    return module != nullptr && module->compiler_supplied;
}

bool AST::RunningCode::is_supplied(const AST::FunctionDeclNode &decl)
{
    const FunctionDeclNode *written = &decl;

    while (written->template_ref != nullptr) {
        written = written->template_ref;
    }

    if (written->declared_in.module != nullptr) {
        return written->declared_in.module->compiler_supplied;
    }

    // one the compiler wrote is its type's
    const ComplexType *owner = AST::enclosing_type_of(decl);
    return owner != nullptr && is_supplied_type(*owner);
}

bool AST::RunningCode::is_planted_teardown(const AST::FunctionDeclNode *decl)
{
    if (decl == nullptr || !decl->is_implicitly_generated || !decl->get_return_type().is_void()) {
        return false;
    }

    const std::string name = decl->func_name();
    return !name.empty() && name.front() == '$';
}

bool AST::RunningCode::is_teardown(const AST::FunctionDeclNode &decl)
{
    // a static's first value is planted beside them
    return decl.is_destructor() || (is_planted_teardown(&decl) && decl.func_name().rfind("$static_init", 0) != 0);
}

void AST::RunningCode::set_program(AST::RunningCode::Program program)
{
    _program = std::move(program);
    _values = std::unordered_set<const FunctionDeclNode *>(_program.values.begin(), _program.values.end());
    _reach.clear();

    for (const FunctionDeclNode *decl : _program.functions) {
        if (decl->is_destructor() && !decl->args.empty() && decl->args[0] != nullptr) {
            _destructors.emplace(AST::value_type_of(decl->args[0]->type()).get_complex_type(), decl);
        }
    }

    std::vector<const FunctionDeclNode *> run = _program.functions;
    run.insert(run.end(), _program.started.begin(), _program.started.end());

    const std::unordered_set<const FunctionDeclNode *> reached = reached_from(run);
    _threads = std::any_of(reached.begin(), reached.end(), [&](const FunctionDeclNode *decl) { return may_start_a_thread(*decl); });

    if (_threads) {
        settle_beside();
    }
}

void AST::RunningCode::settle_beside()
{
    // what a thread runs, and the destructors of whatever ends there. a framework has the methods of what it
    // is handed to run on one as well
    std::vector<const FunctionDeclNode *> next = _program.unseen.empty() ? _program.values : _program.callbacks;

    while (!next.empty()) {
        std::vector<const FunctionDeclNode *> added;

        for (const FunctionDeclNode *one : reached_from(next)) {
            if (_beside.insert(one).second) {
                added.push_back(one);
            }
        }

        next.clear();

        for (const FunctionDeclNode *one : added) {
            EndNodes ends;
            ends.with_calls = !is_supplied(*one);

            if (one->body != nullptr) {
                const_cast<ScopeNode *>(one->body)->accept(ends);
            }

            for (const Node *node : ends.found) {
                for (const Running::End &end : at(*node).ends) {
                    for (const FunctionDeclNode *destructor : ending(end.type).destructors) {
                        if (!_beside.contains(destructor)) {
                            note(next, destructor);
                        }
                    }
                }
            }
        }
    }
}

bool AST::RunningCode::may_start_a_thread(const AST::FunctionDeclNode &decl)
{
    // C, and a framework, keep what they are handed for whenever they like
    if (!decl.extern_symbol.has_value() && !decl.body_unseen) {
        return false;
    }

    return std::any_of(decl.args.begin(), decl.args.end(), [&](const VarDeclNode *arg) {
        if (arg == nullptr || !arg->has_type()) {
            return false;
        }

        Brought handed;
        std::vector<const ComplexType *> seen;
        collect_brought(arg->type(), handed, seen);

        return !handed.callables.empty() || (decl.body_unseen && (handed.anything || !handed.interfaces.empty()));
    });
}

const AST::RunningCode::Reach &AST::RunningCode::reach(const AST::FunctionDeclNode &decl)
{
    const auto known = _reach.find(&decl);

    if (known != _reach.end()) {
        return known->second;
    }

    Reach found;

    for (const FunctionDeclNode *one : reached_from({ &decl })) {
        const std::optional<BuiltinKind> builtin = AST::builtin_kind_of(one);

        // reading a word another thread writes is how one waits with no call at all
        found.waits = found.waits || one->extern_symbol.has_value() || one->body_unseen || (builtin.has_value() && AST::is_atomic_builtin(*builtin));

        // a framework may end what it was given long before
        found.lets_go_of_any = found.lets_go_of_any || builtin == BuiltinKind::t_erased_release || one->body_unseen;
    }

    return _reach.emplace(&decl, found).first->second;
}

std::unordered_set<const AST::FunctionDeclNode *> AST::RunningCode::reached_from(const std::vector<const AST::FunctionDeclNode *> &decls)
{
    std::unordered_set<const FunctionDeclNode *> found(decls.begin(), decls.end());
    std::vector<const FunctionDeclNode *> next = decls;

    while (!next.empty()) {
        const FunctionDeclNode *one = next.back();
        next.pop_back();

        const auto known = _run_by.find(one);
        const auto &run_by = known != _run_by.end() ? known->second : _run_by.emplace(one, AST::functions_run_by(*one)).first->second;

        for (const FunctionDeclNode *callee : run_by) {
            for (const FunctionDeclNode *run : _runs(*callee)) {
                if (found.insert(run).second) {
                    next.push_back(run);
                }
            }
        }
    }

    return found;
}

AST::Running AST::RunningCode::at(const AST::Node &node)
{
    Running found;

    switch (node.get_node_type()) {
        case NodeType::n_expr_call:
            called(static_cast<const FunctionCallExprNode &>(node), found);
            return found;

        case NodeType::n_expr_indirect_call:
            found.called_back = &called_back(static_cast<const IndirectCallExprNode &>(node));
            found.waits = _threads;
            return found;

        // the first read of one runs its initializer
        case NodeType::n_expr_static_property: {
            const auto &property = static_cast<const StaticPropertyExprNode &>(node);

            if (property.init != nullptr && !property.seats) {
                found.functions.push_back(property.init);
            }

            return found;
        }

        case NodeType::n_release:
            found.ends.push_back({ AST::value_type_of(static_cast<const ReleaseNode &>(node).target->result_type()) });
            return found;

        case NodeType::n_assign:
            if (static_cast<const AssignNode &>(node).releases_old) {
                found.ends.push_back({ AST::value_type_of(static_cast<const AssignNode &>(node).target->result_type()) });
            }

            return found;

        // what is under them says it all
        case NodeType::n_void:
        case NodeType::n_null:
        case NodeType::n_scope:
        case NodeType::n_operator:
        case NodeType::n_literal:
        case NodeType::n_literal_float:
        case NodeType::n_literal_int:
        case NodeType::n_literal_bool:
        case NodeType::n_literal_string:
        case NodeType::n_vardecl:
        case NodeType::n_const_decl:
        case NodeType::n_var:
        case NodeType::n_varref:
        case NodeType::n_type:
        case NodeType::n_type_cast:
        case NodeType::n_expr_binary:
        case NodeType::n_expr_unary:
        case NodeType::n_expr_addrof:
        case NodeType::n_expr_deref:
        case NodeType::n_expr_peel:
        case NodeType::n_expr_move:
        case NodeType::n_expr_index:
        case NodeType::n_expr_void:
        case NodeType::n_expr_class_alloc:
        case NodeType::n_expr_retain:
        case NodeType::n_expr_strong:
        case NodeType::n_expr_null_coalesce:
        case NodeType::n_expr_optional_chain:
        case NodeType::n_expr_chain_base:
        case NodeType::n_expr_closure:
        case NodeType::n_expr_function_ref:
        case NodeType::n_expr_instanceof:
        case NodeType::n_expr_temp_bind:
        case NodeType::n_expr_match:
        case NodeType::n_expr_generic_value:
        case NodeType::n_expr_constant_data:
        // the list of a C variadic tail. any other is a fill by now
        case NodeType::n_expr_array_literal:
        case NodeType::n_func_decl:
        case NodeType::n_func_return:
        case NodeType::n_if_statement:
        case NodeType::n_guard:
        case NodeType::n_while_statement:
        case NodeType::n_for_statement:
        case NodeType::n_loop_control:
        case NodeType::n_namespace_decl:
        case NodeType::n_use_decl:
        case NodeType::n_type_alias:
        case NodeType::n_namespace:
        case NodeType::n_attribute:
        case NodeType::n_type_decl:
        case NodeType::n_member_access:
            return found;

        // rewritten into calls before anybody asks
        case NodeType::n_string_interpolation:
        case NodeType::n_expr_map_literal:
        case NodeType::n_expr_const_ref:
        case NodeType::n_expr_const:
        case NodeType::n_const_if:
        case NodeType::n_foreach:
            break;
    }

    found.called_back = &_program.callbacks;
    found.waits = _threads;
    found.ends.push_back({});
    return found;
}

void AST::RunningCode::called(const AST::FunctionCallExprNode &call, AST::Running &into)
{
    if (AST::is_print_call(call)) {
        return;
    }

    if (call.decl == nullptr) {
        into.called_back = &_program.callbacks;
        into.waits = _threads;
        into.ends.push_back({});
        return;
    }

    const FunctionDeclNode &callee = *call.decl;

    into.is_end = is_teardown(callee);

    if (into.is_end && !callee.args.empty()) {
        into.takes.push_back(0);
    }

    bool unread = false;

    for (const FunctionDeclNode *run : _runs(callee)) {
        if (run->body != nullptr && !is_supplied(*run)) {
            into.functions.push_back(run);
        }
        else {
            unread = unread || !run->is_interface_requirement() || answered_unseen(*run);
        }
    }

    if (unread) {
        by_types(call, into);
    }
}

bool AST::RunningCode::answered_unseen(const AST::FunctionDeclNode &requirement) const
{
    return !_program.unseen.empty() && requirement.owner_type != nullptr && AST::may_name(_program.unseen, *requirement.owner_type);
}

void AST::RunningCode::by_types(const AST::FunctionCallExprNode &call, AST::Running &into)
{
    const FunctionDeclNode &callee = *call.decl;
    const std::optional<BuiltinKind> builtin = AST::builtin_kind_of(&callee);

    // the cell a case is made in is a new one, and what shows a value keeps nothing of it
    if (builtin == BuiltinKind::t_enum_indirect_alloc || builtin == BuiltinKind::t_dprint) {
        return;
    }

    into.called_back = &called_back(call);

    const bool answered = callee.is_interface_requirement() && answered_unseen(callee);
    into.waits = into.waits || (_threads && (answered || reach(callee).waits));

    if (into.is_end) {
        into.ends.push_back({ callee.args.empty() ? ValueType::make_unknown() : AST::value_type_of(callee.args[0]->type()), 0 });
        return;
    }

    if (answered || reach(callee).lets_go_of_any) {
        into.ends.push_back({});
    }

    const ValueType answer = call.result_type();
    const bool lends = answer.is_pointer() || _ask.container(answer) == ContainerKind::t_views;

    for (size_t i = 0; i < call.arguments.size() && i < callee.args.size(); i++) {
        if (call.arguments[i] == nullptr || callee.args[i] == nullptr || !callee.args[i]->has_type()) {
            continue;
        }

        const ValueType type = callee.args[i]->type();

        // one handed over whole goes where it is put, or ends
        if (!type.is_pointer()) {
            if (!_ask.stores_values(callee) && hands_over_alone(*call.arguments[i])) {
                into.ends.push_back({ type, i });
            }

            continue;
        }

        // through a view of it, a function of the library may write what its own body never names
        if (_ask.writes(callee, i).any || (!type.pointee().is_const() && !_ask.is_operation(callee) && !lends)) {
            into.takes.push_back(i);
            into.ends.push_back({ type.pointee(), i });
        }
    }
}

const AST::Ending &AST::RunningCode::ending(const AST::ValueType &type)
{
    const ValueType plain = ValueType::make_mutable(type);
    const auto known = _endings.find(plain);

    if (known != _endings.end()) {
        return known->second;
    }

    Ending found;
    std::vector<const ComplexType *> seen;
    collect_ending(plain, found, seen);

    // whichever object it is: every one there is
    if (found.any_object) {
        for (const auto &[owner, destructor] : _destructors) {
            note(found.destructors, destructor);
        }

        for (const ClosureExprNode *closure : _program.closures) {
            if (closure->environment_type != nullptr) {
                note<const ComplexType *>(found.environments, closure->environment_type);
            }
        }

        found.waits = _threads;
    }

    return _endings.emplace(plain, std::move(found)).first->second;
}

void AST::RunningCode::collect_ending(const AST::ValueType &type, AST::Ending &into, std::vector<const AST::ComplexType *> &seen)
{
    switch (type.get_kind()) {
        // words that own nothing. a weak handle's block outlives its object, and holds none
        case ValueTypeKind::t_primitive:
        case ValueTypeKind::t_pointer:
        case ValueTypeKind::t_weak:
        case ValueTypeKind::t_c_function:
        case ValueTypeKind::t_simd:
        case ValueTypeKind::t_opaque:
        case ValueTypeKind::t_const_value:
            return;

        case ValueTypeKind::t_unknown:
        case ValueTypeKind::t_generic:
        case ValueTypeKind::t_kind_class:
        case ValueTypeKind::t_kind_extern_interface:
        case ValueTypeKind::t_kind_plain:
        case ValueTypeKind::t_interface:
            into.any_object = true;
            return;

        case ValueTypeKind::t_inline_array:
            collect_ending(type.array_element(), into, seen);
            return;

        // any closure of its signature, and whichever where none is
        case ValueTypeKind::t_callable: {
            const ValueType plain = ValueType::make_mutable(type);
            bool found = false;

            for (const ClosureExprNode *closure : _program.closures) {
                if (ValueType::make_mutable(closure->result_type()) != plain) {
                    continue;
                }

                found = true;

                if (closure->environment_type != nullptr && std::find(seen.begin(), seen.end(), closure->environment_type) == seen.end()) {
                    seen.push_back(closure->environment_type);
                    into.environments.push_back(closure->environment_type);

                    for (size_t i = 0; i < closure->environment_type->property_count(); i++) {
                        collect_ending(closure->environment_type->get_property_type(i), into, seen);
                    }
                }
            }

            into.any_object = into.any_object || !found;
            return;
        }

        case ValueTypeKind::t_class:
        case ValueTypeKind::t_struct:
        case ValueTypeKind::t_enum:
            break;
    }

    const ComplexType *complex = type.has_complex_type() ? type.get_complex_type() : nullptr;

    if (complex == nullptr || std::find(seen.begin(), seen.end(), complex) != seen.end()) {
        into.any_object = into.any_object || complex == nullptr;
        return;
    }

    seen.push_back(complex);
    const ContainerKind container = _ask.container(type);

    // a view owns nothing, and text its bytes alone
    if (container == ContainerKind::t_views || (container == ContainerKind::t_owns && complex->instantiation_args.empty())) {
        return;
    }

    if (type.is_class()) {
        into.objects.push_back(complex);
    }

    // what a framework's object holds, and what ending it runs, is its image's to say
    if (AST::is_unseen_type(*complex) && (type.is_class() || AST::find_destructor(complex) != nullptr)) {
        into.any_object = true;
    }

    const bool supplied = is_supplied_type(*complex);
    const FunctionDeclNode *destructor = AST::find_destructor(complex);

    if (destructor != nullptr && supplied) {
        into.waits = into.waits || (_threads && reach(*destructor).waits);
        into.any_object = into.any_object || reach(*destructor).lets_go_of_any;
    }
    else if (destructor != nullptr) {
        // one no body of the program calls ends nothing
        if (const auto own = _destructors.find(complex); own != _destructors.end()) {
            note(into.destructors, own->second);
        }
    }

    for (size_t i = 0; supplied && i < complex->instantiation_args.size(); i++) {
        collect_ending(complex->instantiation_args[i], into, seen);
    }

    for (size_t i = 0; i < complex->property_count(); i++) {
        const ValueType property = complex->get_property_type(i);
        const bool owned = supplied && destructor != nullptr && property.is_pointer() && property.is_nullable();
        collect_ending(owned ? property.pointee() : property, into, seen);
    }
}

const std::vector<const AST::FunctionDeclNode *> &AST::RunningCode::called_back(const AST::FunctionCallExprNode &call)
{
    if (call.decl == nullptr) {
        return _program.callbacks;
    }

    std::vector<ValueType> types = call.decl->instantiation_args;
    types.push_back(call.result_type());

    for (const ExprNode *argument : call.arguments) {
        types.push_back(argument != nullptr ? argument->result_type() : ValueType::make_unknown());
    }

    return those_run_by(call, types);
}

const std::vector<const AST::FunctionDeclNode *> &AST::RunningCode::called_back(const AST::IndirectCallExprNode &call)
{
    return those_run_by(call, { call.callee_type() });
}

const std::vector<const AST::FunctionDeclNode *> &AST::RunningCode::those_run_by(const AST::Node &call, const std::vector<AST::ValueType> &types)
{
    const auto known = _called_back.find(&call);

    if (known != _called_back.end()) {
        return known->second;
    }

    Brought brought;
    std::vector<const ComplexType *> seen;

    for (const ValueType &type : types) {
        collect_brought(type, brought, seen);
    }

    std::vector<const FunctionDeclNode *> found;

    std::copy_if(_program.callbacks.begin(), _program.callbacks.end(), std::back_inserter(found), [&](const FunctionDeclNode *decl) {
        return may_run(*decl, brought);
    });

    return _called_back.emplace(&call, std::move(found)).first->second;
}

bool AST::RunningCode::may_run(const AST::FunctionDeclNode &decl, const AST::RunningCode::Brought &brought)
{
    if (brought.anything) {
        return true;
    }

    // a function value of as many parameters
    const size_t own = decl.is_closure ? 1 : 0;

    if (_values.contains(&decl) && std::any_of(brought.callables.begin(), brought.callables.end(), [&](const ValueType &type) {
        return type.signature().parameter_types.size() + own == decl.args.size();
    })) {
        return true;
    }

    // an answer to a requirement, and the end of whatever object is behind it
    if (!brought.interfaces.empty() && (decl.is_destructor() || std::any_of(brought.interfaces.begin(), brought.interfaces.end(), [&](const ComplexType *type) {
        const std::vector<FunctionDeclNode *> &asked = type->template_or_self()->methods();
        return std::any_of(asked.begin(), asked.end(), [&](const FunctionDeclNode *one) { return one != nullptr && one->func_name() == decl.func_name(); });
    }))) {
        return true;
    }

    if (brought.types.empty() || decl.is_closure) {
        return false;
    }

    const std::vector<const ComplexType *> &named = types_named_by(decl);

    return std::any_of(named.begin(), named.end(), [&](const ComplexType *type) {
        return std::find(brought.types.begin(), brought.types.end(), type) != brought.types.end();
    });
}

const std::vector<const AST::ComplexType *> &AST::RunningCode::types_named_by(const AST::FunctionDeclNode &decl)
{
    const auto known = _named_by.find(&decl);

    if (known != _named_by.end()) {
        return known->second;
    }

    Brought named;
    std::vector<const ComplexType *> seen;
    collect_brought(decl.get_return_type(), named, seen);

    if (const ComplexType *owner = AST::enclosing_type_of(decl)) {
        note(named.types, owner);
    }

    for (const VarDeclNode *param : decl.args) {
        if (param != nullptr && param->has_type()) {
            collect_brought(param->type(), named, seen);
        }
    }

    return _named_by.emplace(&decl, std::move(named.types)).first->second;
}

void AST::RunningCode::collect_brought(const AST::ValueType &type, AST::RunningCode::Brought &into, std::vector<const AST::ComplexType *> &seen)
{
    switch (type.get_kind()) {
        case ValueTypeKind::t_primitive:
        case ValueTypeKind::t_simd:
        case ValueTypeKind::t_opaque:
        case ValueTypeKind::t_const_value:
            return;

        case ValueTypeKind::t_unknown:
        case ValueTypeKind::t_generic:
        case ValueTypeKind::t_kind_class:
        case ValueTypeKind::t_kind_extern_interface:
        case ValueTypeKind::t_kind_plain:
            into.anything = true;
            return;

        case ValueTypeKind::t_callable:
        case ValueTypeKind::t_c_function:
            into.callables.push_back(type);
            return;

        case ValueTypeKind::t_pointer:
            collect_brought(type.pointee(), into, seen);
            return;

        case ValueTypeKind::t_weak:
            collect_brought(type.weak_target(), into, seen);
            return;

        case ValueTypeKind::t_inline_array:
            collect_brought(type.array_element(), into, seen);
            return;

        case ValueTypeKind::t_interface:
        case ValueTypeKind::t_class:
        case ValueTypeKind::t_struct:
        case ValueTypeKind::t_enum:
            break;
    }

    const ComplexType *complex = type.has_complex_type() ? type.get_complex_type() : nullptr;

    if (complex == nullptr) {
        into.anything = true;
        return;
    }

    if (std::find(seen.begin(), seen.end(), complex) != seen.end()) {
        return;
    }

    seen.push_back(complex);

    if (type.is_interface()) {
        into.interfaces.push_back(complex);
    }
    // a type of the program's own has methods, operators and a destructor the library may call
    else if (!is_supplied_type(*complex) && !complex->is_optional) {
        into.types.push_back(complex);
    }

    for (const ValueType &argument : complex->instantiation_args) {
        collect_brought(argument, into, seen);
    }

    for (size_t i = 0; i < complex->property_count(); i++) {
        collect_brought(complex->get_property_type(i), into, seen);
    }
}
