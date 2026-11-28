#include "AST/ASTLawTerm.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTConstFold.h"
#include "AST/ASTLaw.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTValueType.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/OperatorNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <utility>

namespace
{
    using Proof::Op;
    using Proof::Sort;
    using Proof::term_id_t;

    // thrown from anywhere in a translation, caught where a law or a function began
    struct Refused
    {
        AST::LawRefusal refusal;
    };
};

void AST::LawTranslator::refuse(const std::string &what, const AST::Node *at)
{
    LawRefusal refusal;
    refusal.what = what;

    if (at != nullptr) {
        if (const TokenReference *token = AST::source_token_of(*at)) {
            refusal.at.emplace(*token);
        }
    }

    if (!_frames.empty()) {
        refusal.function = _frames.back().decl->func_name();
    }

    throw Refused { std::move(refusal) };
}

bool AST::LawTranslator::is_planted_teardown(const AST::FunctionDeclNode *decl)
{
    return decl != nullptr && decl->is_implicitly_generated && decl->get_return_type().is_void()
        && !decl->func_name().empty() && decl->func_name().front() == '$';
}

Proof::Sort AST::LawTranslator::sort_of(const AST::ValueType &written, const AST::Node *at)
{
    ValueType type = written;

    // a borrow is the value it reads
    if (type.is_pointer()) {
        if (type.is_nullable()) {
            refuse(fmt::format("the type '{}', which may be absent", written.get_type_desciption()), at);
        }

        type = type.pointee();
    }

    // a value that may be absent is a datatype of two cases: none, or the payload
    if (type.is_wrapped_optional()) {
        return Sort::data(datatype_of(type.get_complex_type(), at));
    }

    if (type.is_nullable()) {
        refuse(fmt::format("the type '{}', which may be absent", written.get_type_desciption()), at);
    }

    if (type.is_boolean_type()) {
        return Sort::boolean();
    }

    if (type.is_integer_type()) {
        const IntegerSize size = get_integer_size(type.get_primitive_type());
        return Sort::integer(static_cast<uint8_t>(size.bit_width()), size.is_signed);
    }

    // a container is the value its model keeps, never the storage its fields describe
    if (type.is_struct()) {
        if (const ContainerModel model = container_model_of(type.get_complex_type()); model != ContainerModel::t_none) {
            return model_sort(type.get_complex_type(), model, at);
        }
    }

    if (type.is_struct() || type.is_enum()) {
        return Sort::data(datatype_of(type.get_complex_type(), at));
    }

    refuse(fmt::format("the type '{}'", written.get_type_desciption()), at);
}

Proof::datatype_id_t AST::LawTranslator::datatype_of(AST::ComplexType *type, const AST::Node *at)
{
    if (const auto known = _datatypes.find(type); known != _datatypes.end()) {
        return known->second;
    }

    const std::string name = type->name.value_or("<anonymous>");

    if (const auto known = _refused_types.find(type); known != _refused_types.end()) {
        refuse(known->second, at);
    }

    if (type->is_generic() && !type->is_instantiated() && !type->is_optional) {
        refuse(fmt::format("the type '{}'", name), at);
    }

    if (type->is_open_enum()) {
        refuse(fmt::format("the open enum '{}', which has values no case names", name), at);
    }

    if (AST::find_destructor(type) != nullptr) {
        refuse(fmt::format("the type '{}', whose destructor runs code a value does not show", name), at);
    }

    if (const FunctionDeclNode *copy = AST::find_copy_constructor(type); copy != nullptr && !copy->is_implicitly_generated) {
        refuse(fmt::format("the type '{}', whose copy constructor runs code a value does not show", name), at);
    }

    // entered before its fields are read, so a type that holds itself finds itself
    const Proof::datatype_id_t id = _store->add_datatype({ name, {} });
    _datatypes.emplace(type, id);

    // `null`, then the payload: the two states a `T?` has, in the order its `__has` is false then true
    if (type->is_optional) {
        try {
            const Proof::Sort payload = sort_of(type->get_property_type(k_optional_value_index), at);
            _store->datatype(id).constructors = {
                Proof::Constructor { "null", {}, {} },
                Proof::Constructor { "some", { payload }, { "value" } },
            };
        }
        catch (Refused &) {
            _datatypes.erase(type);
            throw;
        }

        return id;
    }

    std::vector<Proof::Constructor> constructors;
    std::string field;

    try {
        if (type->kind == ComplexTypeKind::t_enum) {
            for (const ComplexType::EnumCase &entry : type->enum_cases()) {
                Proof::Constructor constructor;
                constructor.name = entry.name;

                for (size_t i = 0; i < entry.payload_field_count; i++) {
                    field = i < entry.payload_field_names.size() ? entry.payload_field_names[i] : fmt::format("{}", i);
                    constructor.fields.push_back(sort_of(type->get_property_type(entry.first_payload_property + i), at));
                    constructor.field_names.push_back(field);
                }

                constructors.push_back(std::move(constructor));
            }
        }
        else {
            Proof::Constructor constructor;
            constructor.name = name;

            for (size_t i = 0; i < type->property_count(); i++) {
                field = type->get_property(i).name;
                constructor.fields.push_back(sort_of(type->get_property_type(i), at));
                constructor.field_names.push_back(field);
            }

            constructors.push_back(std::move(constructor));
        }
    }
    catch (Refused &inner) {
        // a half-read type must not answer for the whole one later
        _datatypes.erase(type);

        // what a library type is made of is not its user's to fix
        const bool supplied = type->declared_in.module != nullptr && type->declared_in.module->compiler_supplied;

        const std::string why = supplied
            ? fmt::format("the type '{}'", name)
            : fmt::format("the type '{}', whose field '{}' is {}", name, field, inner.refusal.what);

        _refused_types.emplace(type, why);
        refuse(why, at);
    }

    _store->datatype(id).constructors = std::move(constructors);

    return id;
}

Proof::term_id_t AST::LawTranslator::parameter(const AST::VarDeclNode &decl, const std::string &name)
{
    const ValueType type = decl.type();

    // a borrow that may be written through changes its caller, which a value cannot say
    if (type.is_pointer() && !type.is_nullable() && !type.pointee().is_const()) {
        refuse(fmt::format("the parameter '{}', which it may write through", decl.name_full()), &decl);
    }

    return _store->var(name, sort_of(type, &decl));
}

Proof::function_id_t AST::LawTranslator::function_of(AST::FunctionDeclNode *decl, const AST::Node *at)
{
    if (const auto refused = _refused.find(decl); refused != _refused.end()) {
        throw Refused { refused->second };
    }

    if (const auto known = _functions.find(decl); known != _functions.end()) {
        // still being read by a caller: every function from there to here is one cycle of recursion
        const auto reading = std::find_if(_frames.begin(), _frames.end(), [&](const Frame &frame) {
            return frame.decl == decl;
        });

        if (reading != _frames.end() && reading + 1 != _frames.end()) {
            for (auto frame = reading; frame != _frames.end(); ++frame) {
                frame->in_cycle = true;
            }
        }

        return known->second;
    }

    const std::string name = decl->func_name();

    // declared and never defined, so the kernel knows it only through what the axioms state
    if (_opaque.contains(decl)) {
        const Proof::function_id_t id = _store->declare_function(name, sort_of(decl->get_return_type(), at));
        std::vector<term_id_t> params;

        for (const VarDeclNode *arg : decl->args) {
            params.push_back(parameter(*arg, fmt::format("{}#{}", arg->name_full(), id)));
        }

        _store->define_function(id, std::move(params), Proof::k_no_term);
        _functions.emplace(decl, id);

        return id;
    }

    if (decl->is_extern() || decl->is_builtin() || decl->intrinsic.has_value()) {
        refuse(fmt::format("'{}', which has no body to read", name), at);
    }

    if (decl->body == nullptr || decl->is_generic() || decl->is_closure) {
        refuse(fmt::format("'{}', which has no body to read", name), at);
    }

    // a struct's constructor writes the fields of a local `$this`, which reads as building the value
    if ((decl->is_constructor() && !decl->get_return_type().is_struct()) || decl->is_destructor() || decl->is_init()) {
        refuse(fmt::format("a constructor of '{}', which builds a value by writing its fields", name), at);
    }

    // a parameter written through is handed back after the result, as one more field of it
    const std::vector<const VarDeclNode *> written = written_params(*decl);
    const ValueType returned = decl->get_return_type();
    std::optional<Proof::datatype_id_t> out;
    Sort result;

    if (written.empty()) {
        result = sort_of(returned, at);
    }
    else {
        Proof::Constructor fields { fmt::format("{}$out", name), {}, {} };

        if (!returned.is_void()) {
            fields.fields.push_back(sort_of(returned, at));
            fields.field_names.push_back("result");
        }

        for (const VarDeclNode *param : written) {
            fields.fields.push_back(sort_of(param->type(), param));
            fields.field_names.push_back(param->name_full());
        }

        out = _store->add_datatype({ fmt::format("{}$out", name), { std::move(fields) } });
        result = Sort::data(*out);
    }

    const Proof::function_id_t id = _store->declare_function(name, result);
    _functions.emplace(decl, id);

    // what keeps the body defined is said over its own parameters, from its entry
    std::vector<DefinednessCondition> &conditions = _conditions[decl];
    Frame opened { decl, id, {}, {}, {}, std::move(_path), _sink };
    opened.result = result;
    opened.answer = result;
    opened.written = written;
    opened.out = out;
    _frames.push_back(std::move(opened));
    _path.clear();
    _sink = &conditions;

    try {
        Bindings env;

        for (const VarDeclNode *arg : decl->args) {
            // a borrow it writes through is a value going in and another coming out
            const term_id_t param = _store->var(fmt::format("{}#{}", arg->name_full(), id), sort_of(arg->type(), arg));
            _frames.back().params.push_back(param);
            env.emplace(arg, param);
        }

        const term_id_t body = sequence(decl->body->children, 0, nullptr, env);
        close_frame(_frames.back(), body, conditions);
    }
    catch (Refused &refused) {
        // a function of this cycle already read calls this one, so it goes too
        for (const FunctionDeclNode *member : _frames.back().cycle_read) {
            _functions.erase(member);
            _conditions.erase(member);
            _refused.emplace(member, refused.refusal);
        }

        _path = std::move(_frames.back().saved_path);
        _sink = _frames.back().saved_sink;
        _frames.pop_back();
        _conditions.erase(decl);
        _functions.erase(decl);
        _refused.emplace(decl, refused.refusal);
        throw;
    }

    _path = std::move(_frames.back().saved_path);
    _sink = _frames.back().saved_sink;

    // only a caller in the same cycle depends on this function's being read
    if (_frames.back().in_cycle && _frames.size() > 1 && _frames[_frames.size() - 2].in_cycle) {
        std::vector<const FunctionDeclNode *> &outer = _frames[_frames.size() - 2].cycle_read;
        outer.push_back(decl);
        outer.insert(outer.end(), _frames.back().cycle_read.begin(), _frames.back().cycle_read.end());
    }

    _frames.pop_back();

    return id;
}

void AST::LawTranslator::close_frame(
    AST::LawTranslator::Frame &frame,
    Proof::term_id_t body,
    std::vector<AST::DefinednessCondition> &conditions
)
{
    // a function that descends into one parameter at every call it makes to itself is unfolded by
    // the search where that parameter is a constructor; any other recursion only on values. it
    // need not terminate: a call that never returns has no value, which a proof has to rule out
    uint32_t structural = Proof::k_no_structural;

    for (size_t index = 0; index < frame.params.size() && !frame.self_calls.empty(); index++) {
        const bool descends = std::all_of(frame.self_calls.begin(), frame.self_calls.end(), [&](const auto &args) {
            return index < args.size() && _store->descends_into(args[index], frame.params[index]);
        });

        if (descends) {
            structural = static_cast<uint32_t>(index);
            break;
        }
    }

    // a function of a cycle descends on nothing the search could follow, so it unfolds on values alone
    const bool recursive = !frame.self_calls.empty() || frame.in_cycle;
    _store->define_function(frame.id, frame.params, body, recursive, frame.in_cycle ? Proof::k_no_structural : structural);

    // a recursive function is defined where every call it makes, to any depth, is: a predicate
    // that recurses as the function does
    if (frame.self_calls.empty() || conditions.empty()) {
        return;
    }

    const Proof::function_id_t defined = _store->declare_function(fmt::format("defined${}", _store->function(frame.id).name), Sort::boolean());
    term_id_t all = _store->true_term();

    for (const DefinednessCondition &condition : conditions) {
        all = _store->op(Op::t_and, Sort::boolean(), { all, condition.holds });
    }

    for (size_t i = 0; i < frame.self_calls.size(); i++) {
        const term_id_t deeper = _store->app(defined, frame.self_calls[i]);
        all = _store->op(Op::t_and, Sort::boolean(), {
            all, _store->op(Op::t_or, Sort::boolean(), { _store->negate(frame.self_paths[i]), deeper }) });
    }

    _store->define_function(defined, frame.params, all, true, structural);

    DefinednessCondition whole = conditions.front();
    whole.holds = _store->app(defined, frame.params);
    conditions.clear();
    conditions.push_back(std::move(whole));
}

const std::vector<const AST::VarDeclNode *> &AST::LawTranslator::written_params(const AST::FunctionDeclNode &decl)
{
    if (const auto known = _written.find(&decl); known != _written.end()) {
        return known->second;
    }

    // empty while the body is scanned: a call to itself writes nothing the rest of the body does not
    std::vector<const VarDeclNode *> &written = _written[&decl];

    if (decl.body == nullptr) {
        return written;
    }

    const std::unordered_set<const VarDeclNode *> found = writes_in(*decl.body);
    std::vector<const VarDeclNode *> params;

    for (const VarDeclNode *arg : decl.args) {
        if (arg != nullptr && writes_through(arg->type()) && found.contains(arg)) {
            params.push_back(arg);
        }
    }

    written = std::move(params);

    return written;
}

Proof::term_id_t AST::LawTranslator::pass_up(Proof::term_id_t answer)
{
    Loop *loop = _frames.empty() ? nullptr : _frames.back().loop;

    if (loop == nullptr) {
        return answer;
    }

    loop->returned_when.push_back(_store->op(Op::t_and, Sort::boolean(), { path_term(), _store->eq(loop->answered, answer) }));

    // the carried locals are not read past a `return`: the values the round began with stand in
    const std::vector<term_id_t> carried(loop->params.begin() + static_cast<std::ptrdiff_t>(loop->reads.size()), loop->params.end());

    return exit_of(*loop, Loop::k_returned, carried, answer);
}

Proof::term_id_t AST::LawTranslator::give_back(Proof::term_id_t result, const AST::LawTranslator::Bindings &env, const AST::Node *at)
{
    if (_frames.empty()) {
        return result;
    }

    const Frame &frame = _frames.back();

    if (!frame.out.has_value()) {
        return pass_up(result);
    }

    std::vector<term_id_t> fields;

    if (result != Proof::k_no_term) {
        fields.push_back(result);
    }

    for (const VarDeclNode *param : frame.written) {
        const auto bound = env.find(param);

        if (bound == env.end()) {
            refuse(fmt::format("a return that does not see '{}'", param->name_full()), at);
        }

        fields.push_back(bound->second);
    }

    return pass_up(_store->ctor(*frame.out, 0, std::move(fields)));
}

Proof::term_id_t AST::LawTranslator::resume(
    const AST::LawTranslator::Continuation *rest,
    const AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    if (rest == nullptr) {
        // a function that answers nothing ends where its statements do, and hands back what it wrote
        if (!_frames.empty() && _frames.back().loop == nullptr && _frames.back().out.has_value()
            && _frames.back().decl->get_return_type().is_void()) {
            return give_back(Proof::k_no_term, env, at);
        }

        refuse("a path that ends without returning a value", at);
    }

    if (rest->finish != nullptr) {
        Bindings state = env;
        return (*rest->finish)(state);
    }

    return sequence(*rest->list, rest->index, rest->next, env);
}

Proof::term_id_t AST::LawTranslator::arrive(Proof::term_id_t term, const AST::ValueType &destination, const AST::Node *at)
{
    const Sort from = _store->at(term).sort;
    const ValueType type = destination.is_pointer() ? destination.pointee() : destination;

    // a value arriving where it may be absent is the second case of that `T?`
    if (type.is_wrapped_optional()) {
        const Sort optional = sort_of(type, at);

        if (from == optional) {
            return term;
        }

        return _store->ctor(optional.datatype, 1, { arrive(term, type.optional_payload(), at) });
    }

    if (!from.is_int() || !type.is_integer_type()) {
        return term;
    }

    const Sort to = sort_of(type, at);

    return from == to ? term : _store->op(Op::t_cast, to, { term });
}

Proof::term_id_t AST::LawTranslator::path_term() const
{
    term_id_t all = _store->true_term();

    for (term_id_t condition : _path) {
        all = all == _store->true_term() ? condition : _store->op(Op::t_and, Sort::boolean(), { all, condition });
    }

    return all;
}

void AST::LawTranslator::require(Proof::term_id_t guard, const AST::Node *at, const std::string &what)
{
    DefinednessCondition condition;
    condition.holds = guard;
    condition.what = what;

    if (at != nullptr) {
        if (const TokenReference *token = AST::source_token_of(*at)) {
            condition.at.emplace(*token);
        }
    }

    if (!_frames.empty()) {
        condition.function = _frames.back().decl->func_name();
    }

    require(std::move(condition));
}

void AST::LawTranslator::require(AST::DefinednessCondition condition)
{
    if (condition.holds == _store->true_term() || _sink == nullptr) {
        return;
    }

    if (!_path.empty()) {
        condition.holds = _store->op(Op::t_or, Sort::boolean(), { _store->negate(path_term()), condition.holds });
    }

    condition.premises = _premises_in_force;
    _sink->push_back(std::move(condition));
}

void AST::LawTranslator::require_defined(Proof::Op op, Proof::term_id_t left, Proof::term_id_t right, const AST::Node *at)
{
    const Sort sort = _store->at(left).sort;
    const Sort truth = Sort::boolean();
    const bool left_known = _store->is_constant(left);
    const bool right_known = _store->is_constant(right);
    const uint64_t left_value = _store->at(left).value;
    const uint64_t right_value = _store->at(right).value;

    if (op == Op::t_shl || op == Op::t_shr) {
        const Sort count = _store->at(right).sort;
        const uint64_t top = uint64_t(1) << (count.bits - 1);
        const bool negative = count.is_signed && (right_value & top) != 0;

        if (right_known) {
            if (negative || right_value >= sort.bits) {
                require(_store->false_term(), at, "a shift by the width of the value or more");
            }

            return;
        }

        term_id_t guard = _store->op(Op::t_lt, truth, { right, _store->integer(sort.bits, count) });

        if (count.is_signed) {
            guard = _store->op(Op::t_and, truth, { _store->op(Op::t_le, truth, { _store->integer(0, count), right }), guard });
        }

        require(guard, at, "a shift by the width of the value or more");
        return;
    }

    if (right_known && right_value == 0) {
        require(_store->false_term(), at, "a division by zero");
        return;
    }

    if (!right_known) {
        require(_store->negate(_store->eq(right, _store->integer(0, sort))), at, "a division by zero");
    }

    // the lowest value over -1 is one past the highest
    if (sort.is_signed) {
        const uint64_t lowest = uint64_t(1) << (sort.bits - 1);
        const bool not_minus_one = right_known && right_value != sort.mask();
        const bool not_lowest = left_known && left_value != lowest;

        if (!not_minus_one && !not_lowest) {
            const term_id_t overflows = _store->op(Op::t_and, truth, {
                _store->eq(left, _store->integer(lowest, sort)), _store->eq(right, _store->integer(sort.mask(), sort)) });

            require(_store->negate(overflows), at, "the lowest value divided by -1");
        }
    }
}

Proof::term_id_t AST::LawTranslator::unreachable(const Proof::Sort &sort)
{
    for (const auto &[known, function] : _unreachable) {
        if (known == sort) {
            return _store->app(function, {});
        }
    }

    const Proof::function_id_t function = _store->declare_function("unreachable", sort, true);
    _unreachable.emplace_back(sort, function);

    return _store->app(function, {});
}

Proof::term_id_t AST::LawTranslator::zero_of(const Proof::Sort &sort, const AST::Node *at)
{
    if (sort.is_bool()) {
        return _store->false_term();
    }

    if (sort.is_int()) {
        return _store->integer(0, sort);
    }

    const Proof::Datatype &datatype = _store->datatype(sort.datatype);

    // zero-filled storage is the first case with a zero payload
    if (datatype.constructors.empty()) {
        refuse(fmt::format("a '{}' with nothing in it", datatype.name), at);
    }

    const std::vector<Sort> fields = datatype.constructors.front().fields;
    std::vector<term_id_t> zeros;

    for (const Sort &field : fields) {
        if (field.is_data() && field.datatype == sort.datatype) {
            refuse(fmt::format("a '{}' with nothing in it, which holds itself", datatype.name), at);
        }

        zeros.push_back(zero_of(field, at));
    }

    return _store->ctor(sort.datatype, 0, std::move(zeros));
}

void AST::LawTranslator::assign(
    AST::ExprNode *target,
    Proof::term_id_t arriving,
    AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    switch (target->get_node_type()) {
        case NodeType::n_varref: {
            auto &read = static_cast<VarRefNode &>(*target);

            if (read.is_var()) {
                const VarDeclNode &decl = read.get_var().decl();
                const Frame *frame = _frames.empty() ? nullptr : &_frames.back();

                // a borrow is written through, which a value can say only of a parameter handed back
                const bool through = frame != nullptr
                    && std::find(frame->written.begin(), frame->written.end(), &decl) != frame->written.end();

                if (env.find(&decl) != env.end() && (!decl.type().is_pointer() || through)) {
                    if (frame != nullptr && frame->loop != nullptr
                        && std::find(frame->loop->reads.begin(), frame->loop->reads.end(), &decl) != frame->loop->reads.end()) {
                        refuse(fmt::format("a write to '{}' that its loop does not hand on", decl.name_full()), at);
                    }

                    env[&decl] = arrive(arriving, decl.type(), at);
                    return;
                }
            }

            break;
        }

        // through a borrow: the value it names, replaced
        case NodeType::n_expr_deref:
            assign(static_cast<DerefExprNode &>(*target).operand, arriving, env, at);
            return;

        // a field of a value is the value rebuilt with that one field replaced
        case NodeType::n_member_access: {
            auto &access = static_cast<MemberAccessNode &>(*target);
            const NodeReference &base = access.get_base_node();

            if (!base.is_expression_node()) {
                break;
            }

            auto *base_expr = static_cast<ExprNode *>(base.node());
            const ValueType base_type = AST::value_type_of(base_expr->result_type());

            if (!base_type.is_struct()) {
                break;
            }

            if (container_model_of(base_type.get_complex_type()) != ContainerModel::t_none) {
                refuse(fmt::format("a field of '{}', which a law reads only through its operations", base_type.get_type_desciption()), at);
            }

            const auto *property = base_type.get_complex_type()->find_property(access.get_member_name().value());
            const term_id_t whole = value(base_expr, env);
            const Sort sort = _store->at(whole).sort;

            if (property == nullptr || !sort.is_data()) {
                break;
            }

            const size_t fields = _store->datatype(sort.datatype).constructors.front().fields.size();
            std::vector<term_id_t> rebuilt;

            // a value already built from its fields keeps them, rather than one projection deeper per write
            const Proof::Term built = _store->at(whole);
            const bool direct = built.kind == Proof::TermKind::t_ctor && built.args.size() == fields;

            for (size_t i = 0; i < fields; i++) {
                rebuilt.push_back(i == property->index
                    ? arrive(arriving, base_type.get_complex_type()->get_property_type(i), at)
                    : direct ? built.args[i] : _store->proj(whole, 0, static_cast<uint32_t>(i)));
            }

            assign(base_expr, _store->ctor(sort.datatype, 0, std::move(rebuilt)), env, at);
            return;
        }

        case NodeType::n_expr_index: {
            auto &index = static_cast<IndexExprNode &>(*target);

            if (index.element_call != nullptr && model_operation_of(index.element_call->decl) == ModelOperation::t_get) {
                assign_element(*index.element_call, arriving, env, at);
                return;
            }

            break;
        }

        default:
            break;
    }

    refuse("an assignment to something other than a local value, one of its fields or one of its elements", at);
}

Proof::term_id_t AST::LawTranslator::sequence(
    const AST::NodeReferenceList &list,
    size_t index,
    const AST::LawTranslator::Continuation *rest,
    AST::LawTranslator::Bindings env
)
{
    const Node *last = nullptr;

    for (; index < list.size(); index++) {
        if (!list[index].has()) {
            continue;
        }

        Node *node = list[index].node();
        last = node;

        // only the calls the statement arm reads keep a loop's leading invariants open
        if (!_frames.empty() && _frames.back().loop != nullptr && node->get_node_type() != NodeType::n_expr_call
            && node->get_node_type() != NodeType::n_release) {
            _frames.back().loop->leading = false;
        }

        switch (node->get_node_type()) {
            case NodeType::n_func_return: {
                auto &returned = static_cast<ReturnNode &>(*node);

                if (returned.expr == nullptr) {
                    if (!_frames.empty() && _frames.back().out.has_value() && _frames.back().decl->get_return_type().is_void()) {
                        return give_back(Proof::k_no_term, env, node);
                    }

                    refuse("a return with no value", node);
                }

                FunctionCallExprNode *changes = effect_call(returned.expr);
                const term_id_t result = changes != nullptr ? effect(*changes, env) : value(returned.expr, env);

                return _frames.empty() ? result : give_back(arrive(result, _frames.back().decl->get_return_type(), node), env, node);
            }

            case NodeType::n_vardecl: {
                auto &local = static_cast<VarDeclNode &>(*node);

                // a struct is zero-filled, a scalar holds nothing a read could use
                if (local.init_expr == nullptr) {
                    if (local.type().is_struct()) {
                        env[&local] = zero_of(sort_of(local.type(), node), node);
                    }

                    continue;
                }

                FunctionCallExprNode *changes = effect_call(local.init_expr);
                const term_id_t initial = changes != nullptr ? effect(*changes, env) : value(local.init_expr, env);
                env[&local] = arrive(initial, local.type(), node);
                continue;
            }

            case NodeType::n_if_statement: {
                auto &branch = static_cast<IfStatementNode &>(*node);
                const Continuation after { &list, index + 1, rest };
                const term_id_t condition = value(branch.condition, env);

                _path.push_back(condition);
                const term_id_t then_term = sequence(branch.if_scope->children, 0, &after, env);
                _path.back() = _store->negate(condition);
                const term_id_t else_term = branch.else_scope != nullptr
                    ? sequence(branch.else_scope->children, 0, &after, env)
                    : resume(&after, env, node);
                _path.pop_back();

                return _store->ite(condition, then_term, else_term);
            }

            case NodeType::n_scope: {
                const Continuation after { &list, index + 1, rest };
                return sequence(static_cast<ScopeNode &>(*node).children, 0, &after, env);
            }

            // over a `T?`: the else arm where it is absent, and the rest with the payload bound where not
            case NodeType::n_guard: {
                auto &guard = static_cast<GuardNode &>(*node);
                ExprNode *tested = guard.tested();

                if (guard.presence_test != nullptr || guard.failure != nullptr || tested == nullptr
                    || !AST::value_type_of(tested->result_type()).is_wrapped_optional() || guard.else_scope == nullptr) {
                    refuse("a guard over something other than a value that may be absent", node);
                }

                const Continuation after { &list, index + 1, rest };
                const term_id_t subject = value(tested, env);
                const term_id_t present = _store->match(subject, { _store->false_term(), _store->true_term() }, Sort::boolean());

                _path.push_back(_store->negate(present));
                const term_id_t absent = sequence(guard.else_scope->children, 0, &after, env);
                _path.back() = present;

                Bindings bound = env;

                if (guard.decl != nullptr) {
                    bound[guard.decl] = arrive(_store->proj(subject, 1, 0), guard.decl->type(), node);
                }

                const term_id_t held = resume(&after, bound, node);
                _path.pop_back();

                return _store->ite(present, held, absent);
            }

            case NodeType::n_expr_call: {
                auto &call = static_cast<FunctionCallExprNode &>(*node);
                const FunctionDeclNode *callee = call.decl;

                if (is_planted_teardown(callee)) {
                    continue;
                }

                const std::optional<BuiltinKind> builtin = builtin_kind_of(callee);

                if (builtin == BuiltinKind::t_assert || builtin == BuiltinKind::t_law_invariant) {
                    return assertion(call, list, index, rest, env);
                }

                // what a loop's induction is on, where it is the first thing the loop does
                if (builtin == BuiltinKind::t_law_decreases) {
                    Loop *loop = _frames.empty() ? nullptr : _frames.back().loop;

                    if (loop == nullptr || !loop->leading || call.arguments.empty()) {
                        refuse("a measure that is not at the top of a loop", node);
                    }

                    loop->measures = { value(call.arguments[0], env) };
                    continue;
                }

                if (!_frames.empty() && _frames.back().loop != nullptr) {
                    _frames.back().loop->leading = false;
                }

                // a call that writes through an argument, for that alone
                if (callee != nullptr && model_operation_of(callee) == ModelOperation::t_none && !written_params(*callee).empty()) {
                    value(&call, env);
                    continue;
                }

                // a container changed in place is the local holding it, holding the changed value
                if (FunctionCallExprNode *changes = effect_call(static_cast<ExprNode *>(node))) {
                    effect(*changes, env);
                    continue;
                }

                if (callee != nullptr) {
                    refuse_unmodelled(*callee, node);
                }

                // a path that stops the program is one the law has to show is never taken
                if (builtin.has_value() && builtin_never_returns(builtin.value()) && !_frames.empty()) {
                    require(_store->false_term(), node, "a call that stops the program");
                    return unreachable(_frames.back().result);
                }

                refuse("a call whose result is not used, which can only be there for an effect", node);
            }

            case NodeType::n_release:
                continue;

            case NodeType::n_assign: {
                auto &assignment = static_cast<AssignNode &>(*node);
                FunctionCallExprNode *changes = effect_call(assignment.value_expr);
                const term_id_t arriving = changes != nullptr ? effect(*changes, env) : value(assignment.value_expr, env);
                assign(assignment.target, arriving, env, node);
                continue;
            }

            case NodeType::n_while_statement:
            case NodeType::n_for_statement:
                return loop(*node, list, index, rest, env);

            case NodeType::n_loop_control:
                return leave(*node, env);

            case NodeType::n_foreach:
                refuse("a loop", node);

            case NodeType::n_void:
            case NodeType::n_null:
            case NodeType::n_operator:
            case NodeType::n_literal:
            case NodeType::n_literal_float:
            case NodeType::n_literal_int:
            case NodeType::n_literal_bool:
            case NodeType::n_literal_string:
            case NodeType::n_string_interpolation:
            case NodeType::n_expr_static_property:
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
            case NodeType::n_expr_array_literal:
            case NodeType::n_expr_map_literal:
            case NodeType::n_expr_void:
            case NodeType::n_expr_class_alloc:
            case NodeType::n_expr_retain:
            case NodeType::n_expr_strong:
            case NodeType::n_expr_null_coalesce:
            case NodeType::n_expr_optional_chain:
            case NodeType::n_expr_chain_base:
            case NodeType::n_expr_closure:
            case NodeType::n_expr_indirect_call:
            case NodeType::n_expr_function_ref:
            case NodeType::n_expr_instanceof:
            case NodeType::n_expr_temp_bind:
            case NodeType::n_expr_match:
            case NodeType::n_expr_const_ref:
            case NodeType::n_expr_generic_value:
            case NodeType::n_expr_const:
            case NodeType::n_expr_constant_data:
            case NodeType::n_func_decl:
            case NodeType::n_const_if:
            case NodeType::n_namespace_decl:
            case NodeType::n_use_decl:
            case NodeType::n_type_alias:
            case NodeType::n_namespace:
            case NodeType::n_attribute:
            case NodeType::n_type_decl:
            case NodeType::n_member_access:
                refuse("a statement that is not a declaration, a branch or a return", node);
        }
    }

    return resume(rest, env, last);
}



std::optional<AST::LawTerms> AST::LawTranslator::translate(const AST::FunctionDeclNode &law)
{
    _refusal.reset();
    _conditional = 0;
    _frames.clear();
    _path.clear();

    try {
        Bindings env;
        LawTerms terms;
        _sink = &terms.conditions;

        for (const VarDeclNode *arg : law.args) {
            terms.parameters.push_back(parameter(*arg, arg->name_full()));
            env.emplace(arg, terms.parameters.back());

            // a slice the law is given is one some sequence lent it
            for (const term_id_t holds : window_invariant(terms.parameters.back())) {
                terms.premises.push_back(holds);
            }
        }

        const LawStatement statement = AST::law_statement_of(law);

        // a premise is read where the ones before it hold, the claim where all of them do
        for (ExprNode *premise : statement.premises) {
            _premises_in_force = terms.premises.size();
            terms.premises.push_back(value(premise, env));
        }

        _premises_in_force = terms.premises.size();
        terms.claim = value(statement.claim, env);
        _sink = nullptr;

        return terms;
    }
    catch (Refused &refused) {
        _refusal.emplace(refused.refusal);
        _frames.clear();
        _path.clear();
        _sink = nullptr;
        return std::nullopt;
    }
}

std::optional<Proof::term_id_t> AST::LawTranslator::term_of(AST::ExprNode *expr, AST::LawTranslator::Bindings &env)
{
    _refusal.reset();
    _conditional = 0;
    _frames.clear();
    _path.clear();
    _loose.clear();
    _sink = &_loose;

    try {
        const term_id_t read = value(expr, env);
        _sink = nullptr;
        return read;
    }
    catch (Refused &refused) {
        _refusal.emplace(refused.refusal);
        _frames.clear();
        _path.clear();
        _sink = nullptr;
        return std::nullopt;
    }
}
