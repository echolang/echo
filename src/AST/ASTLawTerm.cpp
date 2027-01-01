#include "AST/ASTLawTerm.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConstFold.h"
#include "AST/ASTEnumMap.h"
#include "AST/ASTFramework.h"
#include "AST/ASTLaw.h"
#include "AST/ASTLawCarrier.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTUnseenCode.h"
#include "AST/ASTValueType.h"
#include "AST/ASTZeroValue.h"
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
#include "AST/StaticPropertyExprNode.h"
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

AST::LawTranslator::LawTranslator(
    Proof::TermStore &store,
    std::unordered_set<const AST::FunctionDeclNode *> opaque,
    AST::Collector &collector
) :
    _store(&store),
    _opaque(std::move(opaque)),
    _models(collector.core_types, collector.type_registry),
    _core(&collector.core_types),
    _registry(&collector.functions),
    _doubts(&collector.storage_doubts),
    _borrows(_models)
{
}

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
        refusal.function = AST::reached_name(*_frames.back().decl);
    }

    throw Refused { std::move(refusal) };
}

AST::LawTranslator::Beginning::Beginning(AST::LawTranslator &of) :
    _of(of), _marks(of.read_marks()), _text(of._text), _first(of._first)
{};

AST::LawTranslator::Beginning::~Beginning()
{
    if (!_finished) {
        _of.forget_since(_marks);
        _of._text = _text;
        _of._first = _first;
    }
}

AST::LawTranslator::ReadMarks AST::LawTranslator::read_marks() const
{
    return {
        _datatypes.mark(),
        _owners.mark(),
        _functions.mark(),
        _conditions.mark(),
        _loops.mark(),
        _loops_minted.mark(),
        _definedness.mark(),
        _domains.mark(),
        _unknown_values.mark(),
        _carrier_answer_of.mark(),
        _carrier_queries.mark(),
        _seats.mark(),
        _loop_lemmas.size(),
        _unreachable.size(),
        _sequences.size(),
        _fixed.size(),
        _windows.size(),
        _cursors.size(),
    };
}

void AST::LawTranslator::forget_since(const AST::LawTranslator::ReadMarks &marks)
{
    const auto cut = [](auto &made, size_t mark) {
        made.erase(made.begin() + static_cast<std::ptrdiff_t>(mark), made.end());
    };

    _datatypes.forget_since(marks[0]);
    _owners.forget_since(marks[1]);
    _functions.forget_since(marks[2]);
    _conditions.forget_since(marks[3]);
    _loops.forget_since(marks[4]);
    _loops_minted.forget_since(marks[5]);
    _definedness.forget_since(marks[6]);
    _domains.forget_since(marks[7]);
    _unknown_values.forget_since(marks[8]);
    _carrier_answer_of.forget_since(marks[9]);
    _carrier_queries.forget_since(marks[10]);
    _seats.forget_since(marks[11]);
    cut(_loop_lemmas, marks[12]);
    cut(_unreachable, marks[13]);
    cut(_sequences, marks[14]);
    cut(_fixed, marks[15]);
    cut(_windows, marks[16]);
    cut(_cursors, marks[17]);
}

AST::LawTerms AST::LawTranslator::whole(AST::LawTerms terms)
{
    std::vector<term_id_t> named = terms.premises;
    named.insert(named.end(), terms.parameters.begin(), terms.parameters.end());
    named.push_back(terms.claim);

    for (const DefinednessCondition &condition : terms.conditions) {
        named.push_back(condition.holds);
    }

    if (const std::optional<std::string> partly = _store->read_in_part(named)) {
        refuse(fmt::format("{}, which was read only in part (an error in the compiler)", *partly), nullptr);
    }

    return terms;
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

AST::LawTranslator::PassedOver AST::LawTranslator::passed_over(const AST::FunctionDeclNode &decl)
{
    if (AST::enum_lut_of(&decl).kind == EnumLutKind::t_closed_from) {
        return PassedOver::t_from;
    }

    if (!decl.is_implicitly_generated) {
        return PassedOver::t_nothing;
    }

    if (RunningCode::is_planted_teardown(&decl)) {
        return PassedOver::t_teardown;
    }

    const ValueType returned = decl.get_return_type();
    const std::string name = decl.func_name();

    if (AST::is_copy_constructor(&decl, returned)) {
        return PassedOver::t_copy;
    }

    if (decl.has_receiver() && name == "value" && !decl.args.empty() && decl.args[0] != nullptr
        && AST::value_type_of(decl.args[0]->type()).is_enum()) {
        return PassedOver::t_discriminant;
    }

    if (returned.is_enum() && decl.is_static_method() && returned.get_complex_type()->find_enum_case(name) != nullptr) {
        return PassedOver::t_case;
    }

    if (decl.is_constructor() && returned.is_struct() && AST::find_init(returned.get_complex_type()) == nullptr) {
        return PassedOver::t_memberwise;
    }

    return PassedOver::t_nothing;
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

    // a carrier stands for every type: values without end, which nothing but its constraint's
    // functions takes apart
    if (type->law_carrier_of != nullptr) {
        const Proof::datatype_id_t id = _store->add_datatype({ name, {} });
        _store->datatype(id).constructors = {
            Proof::Constructor { fmt::format("{}$first", name), {}, {} },
            Proof::Constructor { fmt::format("{}$next", name), { Sort::data(id) }, { "previous" } },
        };
        _datatypes.emplace(type, id);
        _owners.emplace(id, type);
        _carriers.insert(id);

        return id;
    }

    if (type->is_generic() && !type->is_instantiated() && !type->is_optional) {
        refuse(fmt::format("the type '{}'", name), at);
    }

    if (type->is_open_enum()) {
        refuse(fmt::format("the open enum '{}', which has values no case names", name), at);
    }

    // a `match` outside the framework owes it an `else` for the same reason
    if (AST::is_resilient_enum(*type) && AST::is_unseen_type(*type)) {
        refuse(fmt::format("the enum '{}', to which a later version of its framework may add a case", name), at);
    }

    if (AST::find_destructor(type) != nullptr) {
        refuse(fmt::format("the type '{}', whose destructor runs code a value does not show", name), at);
    }

    if (const FunctionDeclNode *copy = AST::find_copy_constructor(type); copy != nullptr && !copy->is_implicitly_generated) {
        refuse(fmt::format("the type '{}', whose copy constructor runs code a value does not show", name), at);
    }

    Beginning beginning(*this);

    struct Begun
    {
        size_t &count;

        explicit Begun(size_t &of) : count(of) { count++; }
        ~Begun() { count--; }
    } begun(_types_begun);

    // entered before its fields are read, so a type that holds itself finds itself
    const Proof::datatype_id_t id = _store->add_datatype({ name, {} });
    _datatypes.emplace(type, id);
    _owners.emplace(id, type);

    // a law over a type that has no value holds of nothing. asked once the outermost type is read whole
    const auto refuse_without_value = [&]() {
        if (_types_begun == 1) {
            if (const std::optional<Proof::datatype_id_t> none = _store->without_value(id)) {
                const std::string why = fmt::format("the type '{}', of which no value can exist", _store->datatype(*none).name);

                _refused_types.emplace(type, why);
                refuse(why, at);
            }
        }
    };

    // `null`, then the payload: the two states a `T?` has, in the order its `__has` is false then true
    if (type->is_optional) {
        const Proof::Sort payload = sort_of(type->get_property_type(k_optional_value_index), at);
        _store->datatype(id).constructors = {
            Proof::Constructor { "null", {}, {} },
            Proof::Constructor { "some", { payload }, { "value" } },
        };
        refuse_without_value();
        beginning.finish();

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
        // what a library type is made of is not its user's to fix
        const bool supplied = type->declared_in.module != nullptr && type->declared_in.module->compiler_supplied;

        const std::string why = supplied
            ? fmt::format("the type '{}'", name)
            : fmt::format("the type '{}', whose field '{}' is {}", name, field, inner.refusal.what);

        _refused_types.emplace(type, why);
        refuse(why, at);
    }

    _store->datatype(id).constructors = std::move(constructors);

    refuse_without_value();
    beginning.finish();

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

        // a static seated while its own initializer runs has no value a law could name
        if (reading != _frames.end() && _seats.contains(decl)) {
            refuse(fmt::format("the static property '{}', whose initializer reads itself", _seats.at(decl)->decl->name_full()), at);
        }

        if (reading != _frames.end() && reading + 1 != _frames.end()) {
            for (auto frame = reading; frame != _frames.end(); ++frame) {
                frame->in_cycle = true;
            }
        }

        return known->second;
    }

    const std::string name = AST::reached_name(*decl);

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

    // what answers a requirement in the parameter's place: known only through the constraint's laws.
    // a borrow it may write through comes back beside its answer, as from a body that writes it
    if (decl->answers_for_carrier) {
        const std::vector<const VarDeclNode *> written = _borrows.written_params(*decl);
        const bool answers = !decl->get_return_type().is_void();

        if (!answers && written.empty()) {
            refuse(fmt::format("'{}', which answers nothing and writes nothing", name), at);
        }

        Sort result = answers ? sort_of(decl->get_return_type(), at) : Sort::boolean();

        if (!written.empty()) {
            Proof::Constructor fields { fmt::format("{}$out", name), {}, {} };

            if (answers) {
                fields.fields.push_back(result);
                fields.field_names.push_back("result");
            }

            for (const VarDeclNode *param : written) {
                fields.fields.push_back(sort_of(param->type(), param));
                fields.field_names.push_back(param->name_full());
            }

            result = Sort::data(_store->add_datatype({ fmt::format("{}$out", name), { std::move(fields) } }));
        }

        const Proof::function_id_t id = _store->declare_function(name, result);
        std::vector<term_id_t> params;

        for (const VarDeclNode *arg : decl->args) {
            params.push_back(_store->var(fmt::format("{}#{}", arg->name_full(), id), sort_of(arg->type(), arg)));
        }

        // answered only where a predicate its constraint's domain law alone speaks of holds
        if (decl->answered_requirement != nullptr && requirement_domain(*decl->answered_requirement) != nullptr) {
            const Proof::function_id_t domain = _store->declare_function(fmt::format("{}$defined", name), Sort::boolean());
            const Proof::function_id_t answered = _store->declare_function(fmt::format("{}$answer", name), result);
            std::vector<term_id_t> domain_params;
            std::vector<term_id_t> answered_params;

            for (const VarDeclNode *arg : decl->args) {
                domain_params.push_back(_store->var(fmt::format("{}#{}", arg->name_full(), domain), sort_of(arg->type(), arg)));
                answered_params.push_back(_store->var(fmt::format("{}#{}", arg->name_full(), answered), sort_of(arg->type(), arg)));
            }

            _store->define_function(domain, std::move(domain_params), Proof::k_no_term);
            _store->define_function(answered, std::move(answered_params), Proof::k_no_term);

            const term_id_t holds = _store->app(domain, params);
            const term_id_t body = _store->ite(holds, _store->app(answered, params), unreachable(result));

            _store->define_function(id, params, body);
            _functions.emplace(decl, id);
            _domains.emplace(decl, domain);
            _carrier_answer_of.emplace(id, decl);

            std::vector<DefinednessCondition> owed;
            owed.push_back(DefinednessCondition {
                holds,
                decl->answered_requirement->name_token,
                fmt::format("a call of '{}' at arguments its constraint does not say it answers", name),
            });
            _conditions.emplace(decl, std::move(owed));

            return id;
        }

        _store->define_function(id, std::move(params), Proof::k_no_term);
        _functions.emplace(decl, id);
        _carrier_answer_of.emplace(id, decl);

        return id;
    }

    if (decl->is_extern() || decl->is_builtin() || decl->intrinsic.has_value()) {
        refuse(fmt::format("'{}', which has no body to read", name), at);
    }

    if (decl->body_unseen) {
        const Module &home = *decl->declared_in.module;
        refuse(fmt::format("'{}', whose body is in the image of the framework '{}'", name, home.framework), at);
    }

    if (decl->body == nullptr || decl->is_generic() || decl->is_closure) {
        refuse(fmt::format("'{}', which has no body to read", name), at);
    }

    // a body instantiated over a law's carrier is read for every type only where it reads the same at each
    if (decl->template_ref != nullptr && AST::is_over_law_carrier(*decl)) {
        refuse_type_question(*decl, at);
    }

    // a struct's constructor writes the fields of a local `$this`, which reads as building the value
    if ((decl->is_constructor() && !decl->get_return_type().is_struct()) || decl->is_destructor()) {
        refuse(fmt::format("a constructor of '{}', which builds a value by writing its fields", name), at);
    }

    // a parameter written through is handed back after the result, as one more field of it
    const std::vector<const VarDeclNode *> written = _borrows.written_params(*decl);
    const auto seat = _seats.find(decl);
    const StaticPropertyExprNode *seats = seat != _seats.end() ? seat->second : nullptr;
    const ValueType returned = seats != nullptr ? seats->result_type() : decl->get_return_type();
    std::optional<Proof::datatype_id_t> out;
    Sort result;

    // a function that answers nothing and writes nothing answers `true` where it returns at all
    if (written.empty() && returned.is_void()) {
        result = Sort::boolean();
    }
    else if (written.empty()) {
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

    Beginning beginning(*this);
    const Proof::function_id_t id = _store->declare_function(name, result);
    _functions.emplace(decl, id);

    // what keeps the body defined is said over its own parameters, from its entry
    std::vector<DefinednessCondition> &conditions = _conditions[decl];
    Frame opened { decl, id, {}, {}, {}, std::move(_path), _sink };
    opened.result = result;
    opened.answer = result;
    opened.written = written;
    opened.out = out;
    opened.seats = seats;
    opened.saved_reading = std::exchange(_reading, {});
    opened.saved_established = std::exchange(_established, {});
    _frames.push_back(std::move(opened));
    _path.clear();
    _sink = &conditions;

    try {
        refuse_stale_borrows(*decl);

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
        _path = std::move(_frames.back().saved_path);
        _sink = _frames.back().saved_sink;
        _reading = std::move(_frames.back().saved_reading);
        _established = std::move(_frames.back().saved_established);
        _frames.pop_back();
        _refused.emplace(decl, refused.refusal);
        throw;
    }

    _path = std::move(_frames.back().saved_path);
    _sink = _frames.back().saved_sink;
    _reading = std::move(_frames.back().saved_reading);
    _established = std::move(_frames.back().saved_established);
    _frames.pop_back();
    beginning.finish();

    return id;
}

Proof::term_id_t AST::LawTranslator::constant_static(AST::StaticPropertyExprNode &node)
{
    if (const std::optional<std::string> refusal = AST::static_constant_refusal(node)) {
        refuse(*refusal, &node);
    }

    // seated by nothing, it holds the zero its storage starts as
    if (node.init == nullptr) {
        return zero_of(sort_of(node.result_type(), &node), &node);
    }

    _seats.emplace(node.init, &node);

    const Proof::function_id_t id = function_of(node.init, &node);

    if (const auto owed = _conditions.find(node.init); owed != _conditions.end()) {
        for (const DefinednessCondition &condition : owed->second) {
            require(condition);
        }
    }

    return _store->app(id, {});
}

std::optional<Proof::function_id_t> AST::LawTranslator::read_if_readable(AST::FunctionDeclNode *decl)
{
    try {
        return function_of(decl, decl);
    }
    catch (Refused &) {
        return std::nullopt;
    }
}

void AST::LawTranslator::close_frame(
    AST::LawTranslator::Frame &frame,
    Proof::term_id_t body,
    std::vector<AST::DefinednessCondition> &conditions
)
{
    refuse_dropped(frame, body);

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

    // a condition reading what a call to itself answers is asked ahead of that call's own conditions, so it may
    // have no value where one of those fails
    const bool only_stops = std::all_of(conditions.begin(), conditions.end(), [](const DefinednessCondition &each) {
        return each.every_build;
    });

    const bool unsaid = frame.in_cycle || lacks_unsaid(body)
        || std::any_of(conditions.begin(), conditions.end(), [&](const DefinednessCondition &each) {
            const bool own = !only_stops && std::any_of(frame.self_calls.begin(), frame.self_calls.end(), [&](const auto &args) {
                return _store->contains(each.holds, _store->app(frame.id, args));
            });

            return own || lacks_unsaid(each.holds);
        });

    if (unsaid) {
        _unsaid.insert(frame.id);
    }

    // one that recurses on a shorter sequence it did not take apart, `$s->sub(1, ...)`, returns by induction
    // on a sequence's length: the lemma a loop gets, stating only that a call has a value. so does one that
    // takes a value apart and reads another sequence, whose operations have a value only where it fits
    const bool reads_another = structural != Proof::k_no_structural && !conditions.empty()
        && std::any_of(frame.params.begin(), frame.params.end(), [&](term_id_t param) {
            return param != frame.params[structural] && !window_invariant(param).empty();
        });

    if (!frame.self_calls.empty() && !frame.in_cycle && frame.loop == nullptr && (structural == Proof::k_no_structural || reads_another)) {
        std::vector<term_id_t> measures;
        std::vector<term_id_t> premises;
        std::vector<term_id_t> lengths;

        for (size_t index = 0; index < frame.params.size(); index++) {
            const term_id_t param = frame.params[index];

            // a sequence every call hands on as it came shrinks at none of them
            const bool handed_on = std::all_of(frame.self_calls.begin(), frame.self_calls.end(), [&](const auto &args) {
                return index < args.size() && args[index] == param;
            });

            for (const SequenceModel &known : _sequences) {
                if (_store->at(param).sort.is_data() && known.datatype == _store->at(param).sort.datatype) {
                    lengths.push_back(_store->app(known.count, { param }));

                    if (!handed_on) {
                        measures.push_back(lengths.back());
                    }
                }
            }

            for (const term_id_t holds : window_invariant(param)) {
                premises.push_back(holds);
            }
        }

        // where the sequences are handed on as they came, what shrinks is an index every call counts or divides
        // down, or what is left of a sequence past one it counts up
        const auto every_call = [&](size_t index, auto moves) {
            return std::all_of(frame.self_calls.begin(), frame.self_calls.end(), [&](const auto &args) {
                return index < args.size() && moves(args[index], frame.params[index]);
            });
        };

        for (size_t index = 0; index < frame.params.size() && !lengths.empty(); index++) {
            const term_id_t param = frame.params[index];

            if (every_call(index, [&](term_id_t to, term_id_t from) { return _store->counts_down(to, from) || _store->divides_down(to, from); })) {
                measures.insert(measures.begin(), param);
                break;
            }

            if (every_call(index, [&](term_id_t to, term_id_t from) { return _store->counts_up(to, from); })) {
                for (const term_id_t length : lengths) {
                    if (_store->at(length).sort == _store->at(param).sort) {
                        measures.push_back(_store->op(Op::t_sub, _store->at(param).sort, { length, param }));
                    }
                }

                break;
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

    if (unsaid) {
        _unsaid.insert(defined);
    }

    // a loop with invariants is defined through its lemma, so a failure is a round's: which invariant or
    // operation the round may not keep is worked out only once one is reported
    std::shared_ptr<LoopRound> round;

    if (frame.loop != nullptr && !frame.loop->invariants.empty()) {
        round = std::make_shared<LoopRound>();
        round->function = frame.id;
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
        each_round.function = AST::reached_name(*frame.decl);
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
    whole.every_build = round == nullptr && only_stops;
    conditions.clear();
    conditions.push_back(std::move(whole));
}

Proof::term_id_t AST::LawTranslator::pass_up(Proof::term_id_t answer)
{
    Loop *loop = _frames.empty() ? nullptr : _frames.back().loop;

    if (loop == nullptr) {
        return answer;
    }

    loop->returned_when.emplace_back(path_term(), answer);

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
        condition.function = AST::reached_name(*_frames.back().decl);
    }

    require(std::move(condition));
}

void AST::LawTranslator::require_stop(const AST::Node *at)
{
    DefinednessCondition condition;
    condition.holds = _store->false_term();
    condition.what = "a call that stops the program";
    condition.every_build = true;

    if (at != nullptr) {
        if (const TokenReference *token = AST::source_token_of(*at)) {
            condition.at.emplace(*token);
        }
    }

    if (!_frames.empty()) {
        condition.function = AST::reached_name(*_frames.back().decl);
    }

    require(std::move(condition));
}

Proof::term_id_t AST::LawTranslator::stop(AST::FunctionCallExprNode &call, AST::LawTranslator::Bindings env, const Proof::Sort &answer)
{
    require_stop(&call);

    std::vector<Frame::Made> *made = _frames.empty() ? nullptr : &_frames.back().made;
    const size_t owed = _sink != nullptr ? _sink->size() : 0;
    const size_t made_before = made != nullptr ? made->size() : 0;

    for (ExprNode *argument : call.arguments) {
        worked_out(argument, env);
    }

    // whatever keeps them defined, the path is one that is never taken
    while (_sink != nullptr && _sink->size() > owed) {
        _sink->pop_back();
    }

    while (made != nullptr && made->size() > made_before) {
        made->pop_back();
    }

    return unreachable(answer);
}

void AST::LawTranslator::worked_out(AST::ExprNode *expr, AST::LawTranslator::Bindings &env)
{
    ExprNode *written = AST::strip_implicit_casts(expr);

    if (written == nullptr || written->get_node_type() == NodeType::n_literal_string) {
        return;
    }

    // the text an interpolation is put together in, which nothing but it names
    const VarDeclNode *root = AST::is_place_expression(*written) || written->get_node_type() == NodeType::n_expr_addrof
        ? AST::place_root_of(written)
        : nullptr;

    if (root != nullptr && std::ranges::find(_reading.own, root) != _reading.own.end() && !env.contains(root)) {
        return;
    }

    if (written->get_node_type() == NodeType::n_expr_temp_bind) {
        auto &bind = static_cast<TemporaryBindExprNode &>(*written);
        const size_t own = _reading.own.size();

        for (const VarDeclNode *temporary : bind.temporaries) {
            worked_out(temporary->init_expr, env);
            env.erase(temporary);
            _reading.own.push_back(temporary);
        }

        for (const NodeReference &statement : bind.statements) {
            if (!statement.is_expression_node()) {
                refuse("a statement inside what a stop is handed", &bind);
            }

            worked_out(static_cast<ExprNode *>(statement.node()), env);
        }

        worked_out(bind.body, env);
        _reading.own.resize(own);
        return;
    }

    if (written->get_node_type() == NodeType::n_expr_call) {
        auto &call = static_cast<FunctionCallExprNode &>(*written);

        if (call.decl != nullptr && AST::reads_only_its_arguments(*call.decl)) {
            for (ExprNode *argument : call.arguments) {
                worked_out(argument, env);
            }

            return;
        }
    }

    static_cast<void>(value(expr, env));
}

void AST::LawTranslator::require(AST::DefinednessCondition condition)
{
    if (condition.holds == _store->true_term() || _sink == nullptr) {
        return;
    }

    if (!_path.empty()) {
        condition.holds = _store->op(Op::t_or, Sort::boolean(), { _store->negate(path_term()), condition.holds });
    }

    // a build that leaves the condition around it out does not stop there
    condition.every_build = condition.every_build && !_reading.left_out.has_value();
    condition.premises = _premises_in_force;
    _sink->push_back(std::move(condition));
}

Proof::term_id_t AST::LawTranslator::shift_in_range(Proof::term_id_t count, const Proof::Sort &shifted)
{
    const Proof::Term given = _store->at(count);

    if (_store->is_constant(count)) {
        const bool negative = given.sort.is_signed && (given.value & (uint64_t(1) << (given.sort.bits - 1))) != 0;
        return negative || given.value >= shifted.bits ? _store->false_term() : _store->true_term();
    }

    const Sort truth = Sort::boolean();
    const term_id_t below = _store->op(Op::t_lt, truth, { count, _store->integer(shifted.bits, given.sort) });

    if (!given.sort.is_signed) {
        return below;
    }

    return _store->op(Op::t_and, truth, { _store->op(Op::t_le, truth, { _store->integer(0, given.sort), count }), below });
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
        require(shift_in_range(right, sort), at, k_shift_too_far);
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

bool AST::LawTranslator::function_may_lack_value(Proof::function_id_t function)
{
    if (const auto known = _function_lacks_value.find(function); known != _function_lacks_value.end()) {
        return known->second;
    }

    // one still being read calls itself, through a cycle or its own loop
    for (const Frame &frame : _frames) {
        if (frame.id == function) {
            return true;
        }
    }

    // a call of one being asked descends, and ends: read as total while its own answer is still open
    if (const auto asking = std::find(_lacks_asking.begin(), _lacks_asking.end(), function); asking != _lacks_asking.end()) {
        _lacks_provisional = std::min(_lacks_provisional, static_cast<size_t>(asking - _lacks_asking.begin()));
        return false;
    }

    const Proof::Function &read = _store->function(function);

    // a function with no body is the kernel's opaque one, total, unless it is a stop
    if (read.stops) {
        return _function_lacks_value[function] = true;
    }

    // a carrier's answer has no body, and the answer at a type it stands for may stop
    if (read.body == Proof::k_no_term) {
        return _function_lacks_value[function] = _carrier_answer_of.contains(function);
    }

    // descending on a value something built ends; any other recursion may not
    if (read.recursive && read.structural == Proof::k_no_structural) {
        return _function_lacks_value[function] = true;
    }

    // only what else the body reaches may lack a value
    const size_t depth = _lacks_asking.size();
    const size_t outer = _lacks_provisional;
    _lacks_asking.push_back(function);
    _lacks_provisional = SIZE_MAX;
    const bool lacks = may_lack_value(read.body) || !open_cases(read.body).empty();
    _lacks_asking.pop_back();

    // settled unless it read a provisional answer of one asked further out
    const bool settled = lacks || _lacks_provisional >= depth;
    _lacks_provisional = std::min(outer, settled ? SIZE_MAX : _lacks_provisional);

    if (settled) {
        _function_lacks_value[function] = lacks;
    }

    return lacks;
}

bool AST::LawTranslator::operation_may_lack_value(const Proof::Term &node) const
{
    const auto op = static_cast<Op>(node.value);

    if ((op != Op::t_div && op != Op::t_rem && op != Op::t_shl && op != Op::t_shr) || node.args.size() != 2) {
        return false;
    }

    // a literal shift below the width, or a literal divisor neither 0 nor -1, has a value for every operand
    Proof::Term right = _store->at(node.args[1]);

    // a cast of an unsigned literal, as a count is written (`5 as uint8`): its value, cut to the sort
    while (right.kind == Proof::TermKind::t_op && static_cast<Op>(right.value) == Op::t_cast && right.args.size() == 1
        && _store->at(right.args[0]).kind == Proof::TermKind::t_int && !_store->at(right.args[0]).sort.is_signed) {
        const Proof::Term literal = _store->at(right.args[0]);
        const uint64_t cast = literal.value & literal.sort.mask() & right.sort.mask();
        right = literal;
        right.value = cast;
        right.sort = _store->at(node.args[1]).sort;
    }

    if (right.kind != Proof::TermKind::t_int) {
        return true;
    }

    const uint64_t count = right.value & right.sort.mask();

    if (op == Op::t_shl || op == Op::t_shr) {
        return count >= _store->at(node.args[0]).sort.bits;
    }

    return count == 0 || count == right.sort.mask();
}

bool AST::LawTranslator::may_lack_value(Proof::term_id_t term)
{
    if (const auto known = _lacks_value.find(term); known != _lacks_value.end()) {
        return known->second;
    }

    const Proof::Term node = _store->at(term);
    bool lacks = false;
    const size_t outer = _lacks_provisional;
    _lacks_provisional = SIZE_MAX;

    if (node.kind == Proof::TermKind::t_app) {
        lacks = function_may_lack_value(static_cast<Proof::function_id_t>(node.value));
    }

    // an operation defined only for some operands
    if (node.kind == Proof::TermKind::t_op) {
        lacks = operation_may_lack_value(node);
    }

    for (size_t i = 0; i < node.args.size() && !lacks; i++) {
        lacks = may_lack_value(node.args[i]);
    }

    // kept only where it rests on no provisional answer
    if (lacks || _lacks_provisional == SIZE_MAX) {
        _lacks_value[term] = lacks;
    }

    _lacks_provisional = std::min(outer, lacks ? SIZE_MAX : _lacks_provisional);
    return lacks;
}

bool AST::LawTranslator::lacks_unsaid(Proof::term_id_t term) const
{
    if (_unsaid.empty()) {
        return false;
    }

    std::unordered_set<term_id_t> seen;
    std::vector<term_id_t> pending { term };

    while (!pending.empty()) {
        const term_id_t current = pending.back();
        pending.pop_back();

        if (current == Proof::k_no_term || !seen.insert(current).second) {
            continue;
        }

        const Proof::Term &node = _store->at(current);

        if (node.kind == Proof::TermKind::t_app && _unsaid.contains(static_cast<Proof::function_id_t>(node.value))) {
            return true;
        }

        pending.insert(pending.end(), node.args.begin(), node.args.end());
    }

    return false;
}

std::optional<AST::LawTranslator::Case> AST::LawTranslator::case_of(Proof::term_id_t condition, bool holds) const
{
    const Proof::Term &node = _store->at(condition);

    if (node.kind == Proof::TermKind::t_op && static_cast<Op>(node.value) == Op::t_not) {
        return case_of(node.args[0], !holds);
    }

    if (node.kind != Proof::TermKind::t_match) {
        return std::nullopt;
    }

    std::optional<Case> found;
    const term_id_t never = holds ? _store->false_term() : _store->true_term();

    for (size_t arm = 1; arm < node.args.size(); arm++) {
        if (node.args[arm] == never) {
            continue;
        }

        if (found.has_value()) {
            return std::nullopt;
        }

        found = Case { node.args[0], arm - 1 };
    }

    return found;
}

const std::set<AST::LawTranslator::Case> &AST::LawTranslator::open_cases(Proof::term_id_t term)
{
    if (const auto known = _open_cases.find(term); known != _open_cases.end()) {
        return known->second;
    }

    const Proof::Term node = _store->at(term);
    std::set<Case> open;

    const auto add = [&](term_id_t arg, std::optional<Case> found) {
        for (const Case &one : open_cases(arg)) {
            if (one != found) {
                open.insert(one);
            }
        }
    };

    for (size_t i = 0; i < node.args.size(); i++) {
        std::optional<Case> found;

        if (node.kind == Proof::TermKind::t_match && i > 0) {
            found = Case { node.args[0], i - 1 };
        }
        else if (node.kind == Proof::TermKind::t_ite && i > 0) {
            found = case_of(node.args[0], i == 1);
        }
        else if (node.kind == Proof::TermKind::t_op && i == 1
            && (static_cast<Op>(node.value) == Op::t_and || static_cast<Op>(node.value) == Op::t_or)) {
            found = case_of(node.args[0], static_cast<Op>(node.value) == Op::t_and);
        }

        add(node.args[i], found);
    }

    if (node.kind == Proof::TermKind::t_proj) {
        const Proof::Term subject = _store->at(node.args[0]);
        const bool built = subject.kind == Proof::TermKind::t_ctor && subject.value == node.aux;

        if (!built && _store->datatype(subject.sort.datatype).constructors.size() != 1) {
            open.insert(Case { node.args[0], node.aux });
        }
    }

    return _open_cases[term] = std::move(open);
}

std::vector<Proof::term_id_t> AST::LawTranslator::valued_with(Proof::term_id_t term)
{
    const Proof::Term node = _store->at(term);

    if (node.kind != Proof::TermKind::t_proj) {
        return { term };
    }

    const size_t fields = _store->datatype(_store->at(node.args[0]).sort.datatype).constructors[node.aux].fields.size();
    std::vector<term_id_t> all;

    for (size_t i = 0; i < fields; i++) {
        all.push_back(_store->proj(node.args[0], node.aux, static_cast<uint32_t>(i)));
    }

    return all;
}

bool AST::LawTranslator::reads_open_case(Proof::term_id_t term, const std::vector<Proof::term_id_t> &path)
{
    std::set<Case> open = open_cases(term);

    for (const term_id_t condition : path) {
        if (open.empty()) {
            return false;
        }

        if (const std::optional<Case> found = case_of(condition)) {
            open.erase(*found);
        }
    }

    return !open.empty();
}

Proof::term_id_t AST::LawTranslator::owing(Proof::term_id_t evaluated, Proof::term_id_t rest)
{
    if (evaluated == Proof::k_no_term || (!may_lack_value(evaluated) && !reads_open_case(evaluated, _path))) {
        return rest;
    }

    // does every evaluation of `in` evaluate `wanted`
    const auto always = [this](term_id_t in, term_id_t wanted) {
        std::unordered_map<term_id_t, bool> memo;
        std::function<bool(term_id_t)> walk = [&](term_id_t at) -> bool {
            if (at == wanted) {
                return true;
            }

            if (const auto known = memo.find(at); known != memo.end()) {
                return known->second;
            }

            const Proof::Term node = _store->at(at);
            size_t strict = node.args.size();
            bool found = false;

            if (node.kind == Proof::TermKind::t_ite) {
                found = walk(node.args[1]) && walk(node.args[2]);
                strict = 1;
            }
            else if (node.kind == Proof::TermKind::t_match) {
                strict = 1;
            }
            else if (node.kind == Proof::TermKind::t_op
                && (static_cast<Op>(node.value) == Op::t_and || static_cast<Op>(node.value) == Op::t_or)) {
                strict = 1;
            }

            for (size_t i = 0; i < strict && i < node.args.size() && !found; i++) {
                found = walk(node.args[i]);
            }

            return memo[at] = found;
        };

        return walk(in);
    };

    // a field of a value of one constructor, a cast and a constructor have a value where what they read does
    const std::function<bool(term_id_t)> demanded = [&](term_id_t value) -> bool {
        if ((!may_lack_value(value) && !reads_open_case(value, _path)) || std::find(_established.begin(), _established.end(), value) != _established.end()
            || std::ranges::any_of(valued_with(value), [&](term_id_t one) { return always(rest, one); })) {
            return true;
        }

        // a value made of demanded ones by a step that cannot fail
        const Proof::Term node = _store->at(value);
        bool partial = false;

        if (node.kind == Proof::TermKind::t_app) {
            partial = function_may_lack_value(static_cast<Proof::function_id_t>(node.value));
        }
        else if (node.kind == Proof::TermKind::t_op) {
            partial = operation_may_lack_value(node);
        }
        else if (node.kind == Proof::TermKind::t_proj && !node.args.empty()) {
            partial = reads_open_case(value, _path);
        }
        else if (node.kind == Proof::TermKind::t_match || node.kind == Proof::TermKind::t_ite) {
            partial = true;
        }

        return !partial && std::all_of(node.args.begin(), node.args.end(), demanded);
    };

    if (demanded(evaluated)) {
        return rest;
    }

    return _store->ite(_store->eq(evaluated, evaluated), rest, unreachable(_store->at(rest).sort));
}

Proof::term_id_t AST::LawTranslator::owing_all(const std::vector<Proof::term_id_t> &evaluated, Proof::term_id_t result)
{
    for (auto it = evaluated.rbegin(); it != evaluated.rend(); ++it) {
        result = owing(*it, result);
    }

    return result;
}

Proof::term_id_t AST::LawTranslator::made_here(Proof::term_id_t term, const AST::Node *at)
{
    if (!_frames.empty() && term != Proof::k_no_term) {
        _frames.back().made.push_back({ term, at, _path });
    }

    return term;
}

bool AST::LawTranslator::worked_out_after(
    Proof::term_id_t in,
    Proof::term_id_t wanted,
    const std::vector<Proof::term_id_t> &path
)
{
    const auto on_path = [&](term_id_t condition) {
        return std::ranges::find(path, condition) != path.end();
    };

    // the arm of a match the path is inside, which it says as that match answering true there alone
    const auto taken = [&](term_id_t subject) -> std::optional<size_t> {
        for (const term_id_t condition : path) {
            if (const std::optional<Case> found = case_of(condition); found.has_value() && found->first == subject) {
                return found->second + 1;
            }
        }

        return std::nullopt;
    };

    std::unordered_map<term_id_t, bool> known;
    const std::function<bool(term_id_t)> walk = [&](term_id_t at) -> bool {
        if (at == wanted) {
            return true;
        }

        if (at == Proof::k_no_term) {
            return false;
        }

        if (const auto was = known.find(at); was != known.end()) {
            return was->second;
        }

        const Proof::Term node = _store->at(at);
        bool found = false;

        // what is worked out first, then what is worked out on the arms the path leaves open
        const auto any_of = [&](size_t count) {
            return std::any_of(node.args.begin(), node.args.begin() + static_cast<std::ptrdiff_t>(std::min(count, node.args.size())), walk);
        };

        if (node.kind == Proof::TermKind::t_app && _store->function(static_cast<Proof::function_id_t>(node.value)).stops) {
            found = true;
        }
        else if (node.kind == Proof::TermKind::t_ite) {
            found = any_of(1);

            if (!found && on_path(node.args[0])) {
                found = walk(node.args[1]);
            }
            else if (!found && on_path(_store->negate(node.args[0]))) {
                found = walk(node.args[2]);
            }
            else if (!found) {
                found = walk(node.args[1]) && walk(node.args[2]);
            }
        }
        else if (node.kind == Proof::TermKind::t_match) {
            found = any_of(1);

            if (const std::optional<size_t> arm = found ? std::nullopt : taken(node.args[0])) {
                found = walk(node.args[*arm]);
            }
            else if (!found) {
                found = node.args.size() > 1 && std::all_of(node.args.begin() + 1, node.args.end(), walk);
            }
        }
        else if (node.kind == Proof::TermKind::t_op
            && (static_cast<Op>(node.value) == Op::t_and || static_cast<Op>(node.value) == Op::t_or)) {
            const term_id_t reached = static_cast<Op>(node.value) == Op::t_and ? node.args[0] : _store->negate(node.args[0]);
            found = any_of(1) || (on_path(reached) && walk(node.args[1]));
        }
        else {
            found = any_of(node.args.size());
        }

        return known[at] = found;
    };

    return walk(in);
}

void AST::LawTranslator::refuse_dropped(const AST::LawTranslator::Frame &frame, Proof::term_id_t body)
{
    for (const Frame::Made &made : frame.made) {
        // a term whose own step always has a value is worked out where each of its parts is
        const std::function<bool(term_id_t)> owed = [&](term_id_t term) {
            if (!may_lack_value(term) && !reads_open_case(term, made.path)) {
                return true;
            }

            if (std::ranges::any_of(valued_with(term), [&](term_id_t one) { return worked_out_after(body, one, made.path); })) {
                return true;
            }

            const Proof::Term node = _store->at(term);

            const bool total = node.kind == Proof::TermKind::t_ctor
                || (node.kind == Proof::TermKind::t_proj && !reads_open_case(term, made.path))
                || (node.kind == Proof::TermKind::t_op && !operation_may_lack_value(node))
                || (node.kind == Proof::TermKind::t_app && !function_may_lack_value(static_cast<Proof::function_id_t>(node.value)));

            return total && std::ranges::all_of(node.args, owed);
        };

        if (!owed(made.term)) {
            refuse("a value worked out and used by nothing on some path, which may stop or never end", made.at);
        }
    }
}

std::vector<Proof::term_id_t> AST::LawTranslator::changed_bindings(
    const AST::LawTranslator::Bindings &before,
    const AST::LawTranslator::Bindings &after
) const
{
    std::vector<term_id_t> changed;

    for (const auto &[decl, term] : after) {
        const auto was = before.find(decl);

        if (was == before.end() || was->second != term) {
            changed.push_back(term);
        }
    }

    // by id, so the term is the same on every run
    std::sort(changed.begin(), changed.end());
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());

    return changed;
}

Proof::term_id_t AST::LawTranslator::owing_values(
    const std::vector<Proof::term_id_t> &evaluated,
    const std::function<Proof::term_id_t()> &rest
)
{
    // what follows them is read with them evaluated: whatever it holds of them owes nothing more
    const size_t mark = _established.size();
    _established.insert(_established.end(), evaluated.begin(), evaluated.end());

    term_id_t after = Proof::k_no_term;

    try {
        after = rest();
    }
    catch (...) {
        _established.resize(mark);
        throw;
    }

    _established.resize(mark);

    return owing_all(evaluated, after);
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

Proof::term_id_t AST::LawTranslator::left_after(Proof::term_id_t count, Proof::term_id_t from)
{
    if (_store->is_constant(from) && _store->at(from).value == 0) {
        return count;
    }

    return _store->op(Proof::Op::t_sub, _store->at(count).sort, { count, from });
}

Proof::term_id_t AST::LawTranslator::guarded(
    Proof::term_id_t holds,
    Proof::term_id_t value,
    const AST::Node *at,
    const std::string &what
)
{
    // `x <= x`, the end of a window that runs to the end, holds wherever x has a value
    const Proof::Term &bound = _store->at(holds);
    const bool binary_le = bound.kind == Proof::TermKind::t_op && bound.args.size() == 2
        && (bound.value == static_cast<uint64_t>(Op::t_le) || bound.value == static_cast<uint64_t>(Op::t_eq));
    const bool reflexive = binary_le && bound.args[0] == bound.args[1];

    // and so does `0 <= x` over an unsigned x
    const bool from_zero = binary_le && bound.value == static_cast<uint64_t>(Op::t_le) && _store->is_constant(bound.args[0])
        && _store->at(bound.args[0]).value == 0 && !_store->at(bound.args[0]).sort.is_signed;

    if (holds == _store->true_term() || reflexive || from_zero) {
        return value;
    }

    require(holds, at, what);

    return made_here(_store->ite(holds, value, unreachable(_store->at(value).sort)), at);
}

Proof::term_id_t AST::LawTranslator::unknown_value(const Proof::Sort &sort)
{
    if (const auto known = _unknown_values.find(sort.datatype); known != _unknown_values.end()) {
        return _store->app(known->second, {});
    }

    const Proof::function_id_t value = _store->declare_function(fmt::format("{}$zero", _store->datatype(sort.datatype).name), sort);
    _store->define_function(value, {}, Proof::k_no_term);
    _unknown_values.emplace(sort.datatype, value);

    return _store->app(value, {});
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

    // a carrier's zero bits depend on the type in its place: a value nothing is known of
    if (_carriers.contains(sort.datatype)) {
        return unknown_value(sort);
    }

    if (datatype.constructors.empty()) {
        refuse(fmt::format("a '{}' with nothing in it", datatype.name), at);
    }

    // zero-filled storage holds `__tag == 0`: the case whose discriminant is 0, and no value a law reads
    // where none is, an enum backed by integers from 1 say. a struct and an optional's `null` are constructor 0
    uint32_t ctor = 0;

    if (const auto owner = _owners.find(sort.datatype); owner != _owners.end() && owner->second->kind == ComplexTypeKind::t_enum) {
        const std::vector<ComplexType::EnumCase> &cases = owner->second->enum_cases();
        const auto zero = std::find_if(cases.begin(), cases.end(), [](const ComplexType::EnumCase &entry) {
            return entry.discriminant == 0;
        });

        // no value of the type is zero, and the type checker refused every read of one nobody assigned
        if (zero == cases.end() || zero->ordinal >= datatype.constructors.size()
            || (zero->is_indirect && zero->payload_field_count > 0)) {
            return unknown_value(sort);
        }

        ctor = static_cast<uint32_t>(zero->ordinal);
    }

    const std::vector<Sort> fields = datatype.constructors[ctor].fields;
    std::vector<term_id_t> zeros;

    for (const Sort &field : fields) {
        if (field.is_data() && field.datatype == sort.datatype) {
            refuse(fmt::format("a '{}' with nothing in it, which holds itself", datatype.name), at);
        }

        zeros.push_back(zero_of(field, at));
    }

    return _store->ctor(sort.datatype, ctor, std::move(zeros));
}

std::optional<Proof::Sort> AST::LawTranslator::sort_for(const AST::ValueType &type)
{
    try {
        return sort_of(type, nullptr);
    }
    catch (Refused &) {
        return std::nullopt;
    }
}

std::optional<std::string> AST::LawTranslator::type_refusal(const AST::ValueType &type)
{
    try {
        sort_of(type, nullptr);
        return std::nullopt;
    }
    catch (Refused &refused) {
        return refused.refusal.what;
    }
}

std::optional<std::string> AST::LawTranslator::zero_refusal(const AST::ValueType &type)
{
    if (std::optional<std::string> refused = AST::zero_value_refusal(type)) {
        return refused;
    }

    try {
        static_cast<void>(zero_of(sort_of(type, nullptr), nullptr));
        return std::nullopt;
    }
    catch (Refused &refused) {
        return refused.refusal.what;
    }
}

AST::LawTranslator::CarrierReach AST::LawTranslator::carrier_reach(const AST::LawTerms &terms)
{
    CarrierReach reach;
    std::unordered_set<term_id_t> seen;
    std::unordered_set<Proof::function_id_t> read;
    std::vector<term_id_t> pending;

    for (const term_id_t premise : terms.premises) {
        pending.push_back(premise);
    }

    for (const DefinednessCondition &condition : terms.conditions) {
        pending.push_back(condition.holds);
    }

    pending.push_back(terms.claim);

    while (!pending.empty()) {
        const term_id_t term = pending.back();
        pending.pop_back();

        if (term == Proof::k_no_term || !seen.insert(term).second) {
            continue;
        }

        const Proof::Term node = _store->at(term);

        if (node.kind == Proof::TermKind::t_app) {
            const auto function = static_cast<Proof::function_id_t>(node.value);

            if (read.insert(function).second) {
                if (const auto answer = _carrier_answer_of.find(function); answer != _carrier_answer_of.end()) {
                    reach.answers.push_back(answer->second);
                }

                for (const auto &[datatype, zero] : _unknown_values) {
                    reach.zero = reach.zero || zero == function;
                }

                pending.push_back(_store->function(function).body);
            }
        }

        for (const term_id_t arg : node.args) {
            pending.push_back(arg);
        }
    }

    return reach;
}

AST::LawTerms AST::LawTranslator::totality(const AST::FunctionDeclNode &law)
{
    FunctionDeclNode &answer = *law.owed_total;

    LawTerms terms;
    _sink = &terms.conditions;
    _assumed = &terms.assumed;

    std::vector<term_id_t> args;

    for (const VarDeclNode *arg : answer.args) {
        const ValueType type = arg->type();

        // a receiver it writes through is the value it starts from
        const term_id_t param = BorrowQuestions::writes_through(type)
            ? _store->var(arg->name_full(), sort_of(type.pointee(), arg))
            : parameter(*arg, arg->name_full());

        terms.parameters.push_back(param);
        args.push_back(param);

        for (const term_id_t holds : window_invariant(param)) {
            terms.premises.push_back(holds);
        }
    }

    terms.handed = terms.premises.size();
    _assumed = nullptr;

    const Proof::function_id_t id = function_of(&answer, &answer);

    // what keeps it defined is owed at its parameters, as at any call
    if (const auto owed = _conditions.find(&answer); owed != _conditions.end()) {
        Proof::Substitution replace;
        const std::vector<term_id_t> &params = _store->function(id).params;

        for (size_t i = 0; i < params.size() && i < args.size(); i++) {
            replace.emplace(params[i], args[i]);
        }

        for (DefinednessCondition condition : owed->second) {
            condition.holds = _store->substitute(condition.holds, replace);
            require(std::move(condition));
        }
    }

    const term_id_t applied = _store->app(id, std::move(args));
    _premises_in_force = terms.premises.size();
    terms.claim = _store->eq(applied, applied);
    _sink = nullptr;

    return terms;
}

std::optional<std::string> AST::LawTranslator::function_refusal(AST::FunctionDeclNode &decl)
{
    _frames.clear();
    _established.clear();
    _path.clear();

    try {
        function_of(&decl, nullptr);
        return std::nullopt;
    }
    catch (Refused &refused) {
        _frames.clear();
        _established.clear();
        _path.clear();
        return refused.refusal.what;
    }
}

std::optional<AST::LawTerms> AST::LawTranslator::translate(const AST::FunctionDeclNode &law)
{
    _refusal.reset();
    _reading = {};
    _frames.clear();
    _established.clear();
    _path.clear();

    try {
        // minted by the prover, with no body: what its producer owes its type's invariant
        if (law.owed_invariant != nullptr) {
            return whole(obligation(law));
        }

        // minted by the prover, with no body: a type's answer has a value wherever it is handed one
        if (law.owed_total != nullptr) {
            return whole(totality(law));
        }

        Bindings env;
        LawTerms terms;
        _sink = &terms.conditions;
        _assumed = &terms.assumed;

        for (const VarDeclNode *arg : law.args) {
            terms.parameters.push_back(parameter(*arg, arg->name_full()));
            env.emplace(arg, terms.parameters.back());

            // a slice the law is given is one some sequence lent it
            for (const term_id_t holds : window_invariant(terms.parameters.back())) {
                terms.premises.push_back(holds);
            }
        }

        terms.handed = terms.premises.size();

        // the planted body, read as any body is: a collection literal in a premise or the claim is built
        // by statements ahead of it. a premise is read where the ones before it hold, the claim where all
        // of them do
        _assumed = nullptr;
        _law_premises = &terms.premises;
        refuse_stale_borrows(law);
        terms.claim = sequence(law.body->children, 0, nullptr, env);
        _law_premises = nullptr;
        _sink = nullptr;

        return whole(std::move(terms));
    }
    catch (Refused &refused) {
        _refusal.emplace(refused.refusal);
        _frames.clear();
        _established.clear();
        _path.clear();
        _sink = nullptr;
        _law_premises = nullptr;
        _assumed = nullptr;
        return std::nullopt;
    }
}

std::optional<AST::LawTranslator::Handed> AST::LawTranslator::handed(const AST::FunctionDeclNode &producer)
{
    const std::optional<Proof::function_id_t> id = function_id(&producer);

    if (!id.has_value() || _store->function(*id).params.size() != producer.args.size()) {
        return std::nullopt;
    }

    _refusal.reset();
    _frames.clear();
    _established.clear();
    _path.clear();

    // nothing here is owed or rests on an invariant: each line is an implication the kernel proves
    std::vector<DefinednessCondition> owed;
    _sink = &owed;
    _assumed = nullptr;

    try {
        Handed out;

        for (const VarDeclNode *arg : producer.args) {
            const ValueType type = arg->type();

            // a parameter it writes through is the value it starts from
            out.parameters.push_back(BorrowQuestions::writes_through(type)
                ? _store->var(arg->name_full(), sort_of(type.pointee(), arg))
                : parameter(*arg, arg->name_full()));

            for (const term_id_t holds : window_invariant(out.parameters.back())) {
                out.premises.push_back(holds);
            }
        }

        const term_id_t made = _store->app(*id, out.parameters);
        out.handed = window_invariant(made);
        out.fitting = window_invariant(made, Held::t_fitting);
        _sink = nullptr;

        if (out.handed.empty()) {
            return std::nullopt;
        }

        return out;
    }
    catch (Refused &) {
        _refusal.reset();
        _frames.clear();
        _established.clear();
        _path.clear();
        _sink = nullptr;
        return std::nullopt;
    }
}

std::optional<AST::LawTranslator::Bounded> AST::LawTranslator::bounded(
    const AST::FunctionDeclNode &target,
    const AST::LawTerms &terms
)
{
    const std::optional<Proof::function_id_t> id = function_id(&target);

    if (!id.has_value() || terms.claim == Proof::k_no_term) {
        return std::nullopt;
    }

    // the call a count reads, when it is one of the target's
    const auto counted_call = [&](term_id_t side) -> std::optional<term_id_t> {
        const Proof::Term &read = _store->at(side);

        if (read.kind != Proof::TermKind::t_app || read.args.size() != 1) {
            return std::nullopt;
        }

        const bool counts = std::any_of(_sequences.begin(), _sequences.end(), [&](const SequenceModel &model) {
            return read.value == model.count;
        });
        // a sequence the answer holds in a field, at any depth, bounds that field
        term_id_t answer = read.args[0];

        while (_store->at(answer).kind == Proof::TermKind::t_proj) {
            answer = _store->at(answer).args[0];
        }

        const Proof::Term &call = _store->at(answer);

        if (!counts || call.kind != Proof::TermKind::t_app || call.value != *id) {
            return std::nullopt;
        }

        return answer;
    };

    const auto calls_target = [&](auto &self, term_id_t term) -> bool {
        const Proof::Term &at = _store->at(term);

        if (at.kind == Proof::TermKind::t_app && at.value == *id) {
            return true;
        }

        return std::any_of(at.args.begin(), at.args.end(), [&](term_id_t arg) { return self(self, arg); });
    };

    const Proof::Term &claim = _store->at(terms.claim);

    if (claim.args.size() != 2 || !(claim.is_op(Op::t_le) || claim.is_op(Op::t_lt) || claim.is_op(Op::t_eq))) {
        return std::nullopt;
    }

    std::optional<term_id_t> call = counted_call(claim.args[0]);
    term_id_t bound = claim.args[1];

    // an equation bounds the count from either side
    if (!call.has_value() && claim.is_op(Op::t_eq)) {
        call = counted_call(claim.args[1]);
        bound = claim.args[0];
    }

    if (!call.has_value() || calls_target(calls_target, bound)) {
        return std::nullopt;
    }

    const Sort length = length_sort();
    const term_id_t half = _store->integer(uint64_t(1) << (length.bits - 1), length);
    Bounded out { terms.premises, {} };

    // a count below the bound is below half wherever the bound is at most half
    out.premises.push_back(_store->op(claim.is_op(Op::t_lt) ? Op::t_le : Op::t_lt, Sort::boolean(), { bound, half }));

    try {
        out.handed = window_invariant(*call);
    }
    catch (Refused &) {
        _refusal.reset();
        return std::nullopt;
    }

    if (out.handed.empty()) {
        return std::nullopt;
    }

    return out;
}

std::optional<Proof::term_id_t> AST::LawTranslator::term_of(AST::ExprNode *expr, AST::LawTranslator::Bindings &env)
{
    std::optional<term_id_t> term;
    const bool is_read = read_loose(*expr, [&]() { term = value(expr, env); });

    return is_read ? term : std::nullopt;
}

bool AST::LawTranslator::bind_step_temporaries(AST::TemporaryBindExprNode &bind, AST::LawTranslator::Bindings &env)
{
    return read_loose(bind, [&]() { seat_temporaries(bind, env); });
}

bool AST::LawTranslator::read_loose(AST::ExprNode &expr, const std::function<void()> &read)
{
    _refusal.reset();
    _reading = {};
    _frames.clear();
    _established.clear();
    _path.clear();
    _loose.clear();
    _sink = &_loose;

    try {
        if (const std::optional<BorrowConflict> conflict = _borrows.live_borrows(BorrowReader::t_law).conflict_in(expr)) {
            refuse(conflict->what, conflict->at);
        }

        read();
        _sink = nullptr;
        return true;
    }
    catch (Refused &refused) {
        _refusal.emplace(refused.refusal);
        _frames.clear();
        _established.clear();
        _path.clear();
        _sink = nullptr;
        return false;
    }
}
