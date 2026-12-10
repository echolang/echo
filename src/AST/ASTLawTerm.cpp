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
    typedef Proof::Op Op;
    typedef Proof::Sort Sort;
    typedef Proof::term_id_t term_id_t;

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

void AST::LawTranslator::refuse_unmodelled(AST::FunctionDeclNode &decl, const AST::Node *at)
{
    const ComplexType *owner = _models.modelled_owner(decl);

    if (owner == nullptr) {
        return;
    }

    // a method that is no operation is read like any function: its body reaches the container only
    // through operations, since a field of one is refused
    try {
        function_of(&decl, at);
    }
    catch (Refused &) {
        refuse_unread(decl, at);
    }
}

void AST::LawTranslator::refuse_unread(const AST::FunctionDeclNode &decl, const AST::Node *at)
{
    if (const ComplexType *owner = _models.modelled_owner(decl)) {
        refuse(fmt::format("'{}' of '{}', which a law does not read", decl.func_name(), owner->namespaced_name()), at);
    }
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
        if (const ContainerModel model = _models.model_of(type.get_complex_type()); model != ContainerModel::t_none) {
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

    // one that recurses on a shorter sequence it did not take apart, `$s->sub(1, ...)`, returns by induction
    // on a sequence's length: the lemma a loop gets, stating only that a call has a value
    if (!frame.self_calls.empty() && !frame.in_cycle && frame.loop == nullptr && structural == Proof::k_no_structural) {
        std::vector<term_id_t> measures;
        std::vector<term_id_t> premises;

        for (const term_id_t param : frame.params) {
            for (const SequenceModel &known : _sequences) {
                if (_store->at(param).sort.is_data() && known.datatype == _store->at(param).sort.datatype) {
                    measures.push_back(_store->app(known.count, { param }));
                }
            }

            for (const term_id_t holds : window_invariant(param)) {
                premises.push_back(holds);
            }
        }

        if (!measures.empty()) {
            const term_id_t call = _store->app(frame.id, frame.params);
            _loop_lemmas.push_back(LoopLemma { frame.id, std::move(premises), _store->eq(call, call), std::move(measures) });
        }
    }

    // what each invariant owes on the first round, which its loop requires again where it starts
    if (frame.loop != nullptr) {
        for (const DefinednessCondition &condition : conditions) {
            if (condition.kind == DefinednessKind::t_invariant) {
                frame.loop->at_start.push_back(condition);
            }
        }
    }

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
        all = _store->op(
            Op::t_and,
            Sort::boolean(),
            { all, _store->op(Op::t_or, Sort::boolean(), { _store->negate(frame.self_paths[i]), deeper }) }
        );
    }

    _store->define_function(defined, frame.params, all, true, structural);
    _definedness.emplace(defined, frame.id);

    // a loop with invariants is defined through its lemma, so a failure is a round's: which invariant or
    // operation the round may not keep is worked out only once one is reported
    std::shared_ptr<LoopRound> round;

    if (frame.loop != nullptr && !frame.loop->invariants.empty()) {
        round = std::make_shared<LoopRound>();
        round->params = frame.params;
        round->invariants = frame.loop->invariants;
        round->stated = frame.loop->stated;
        round->paths = frame.self_paths;
        round->next = frame.self_calls;

        for (const auto *group : { &frame.loop->reads, &frame.loop->carried }) {
            for (const VarDeclNode *local : *group) {
                round->names.push_back(local->name_full());
            }
        }

        for (const DefinednessCondition &condition : conditions) {
            if (condition.kind != DefinednessKind::t_invariant) {
                round->body.push_back(condition);
            }
        }

        frame.loop->round = round;
    }

    const auto folded = [&]() -> DefinednessCondition {
        if (round == nullptr) {
            return conditions.front();
        }

        DefinednessCondition each_round;
        each_round.what = "a loop";
        each_round.function = frame.decl->func_name();
        each_round.premises = conditions.front().premises;
        each_round.kind = DefinednessKind::t_loop_round;
        each_round.round = round;

        if (frame.loop->at.has_value()) {
            each_round.at.emplace(*frame.loop->at);
        }

        return each_round;
    };

    DefinednessCondition whole = folded();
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

void AST::LawTranslator::require(
    Proof::term_id_t guard,
    const AST::Node *at,
    const std::string &what,
    AST::DefinednessKind kind,
    std::optional<TokenSpan> stated
)
{
    DefinednessCondition condition;
    condition.holds = guard;
    condition.what = what;
    condition.kind = kind;
    condition.stated = stated;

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
            const term_id_t overflows = _store->op(
                Op::t_and,
                truth,
                {
                    _store->eq(left, _store->integer(lowest, sort)),
                    _store->eq(right, _store->integer(sort.mask(), sort))
                }
            );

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
