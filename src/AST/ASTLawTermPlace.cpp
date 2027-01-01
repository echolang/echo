#include "AST/ASTLawTerm.h"

#include "AST/ASTLawModel.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/OperatorNode.h"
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

    // the place a lent argument is the address of
    AST::ExprNode *place_of(AST::ExprNode *argument)
    {
        while (argument != nullptr && argument->get_node_type() == AST::NodeType::n_expr_addrof) {
            argument = static_cast<AST::AddrOfExprNode *>(argument)->operand;
        }

        return argument;
    }

    // what a step through an address, or a cast that only adds `const`, leads to: the same storage
    AST::ExprNode *same_storage(AST::ExprNode *expr)
    {
        switch (expr->get_node_type()) {
            case AST::NodeType::n_expr_deref:
                return static_cast<AST::DerefExprNode *>(expr)->operand;

            case AST::NodeType::n_expr_addrof:
                return static_cast<AST::AddrOfExprNode *>(expr)->operand;

            case AST::NodeType::n_expr_peel:
                return static_cast<AST::PointerValueNode *>(expr)->operand;

            case AST::NodeType::n_type_cast: {
                auto *cast = static_cast<AST::TypeCastNode *>(expr);
                return cast->is_implcit && cast->cast_to.is_pointer() && cast->expr->result_type().is_pointer() ? cast->expr : nullptr;
            }

            default:
                return nullptr;
        }
    }

    constexpr const char *k_not_a_place = "an assignment to something other than a local value, one of its fields or one of its elements";
};

bool AST::LawTranslator::names_place(AST::ExprNode *expr) const
{
    while (expr != nullptr) {
        if (ExprNode *through = same_storage(expr)) {
            expr = through;
            continue;
        }

        if (expr->get_node_type() == NodeType::n_varref) {
            return static_cast<VarRefNode *>(expr)->is_var();
        }

        if (expr->get_node_type() == NodeType::n_member_access) {
            auto &access = static_cast<MemberAccessNode &>(*expr);
            ExprNode *base = access.base_expr();
            const ValueType whole = base != nullptr ? AST::value_type_of(base->result_type()) : ValueType();

            if (!whole.is_struct() || whole.is_wrapped_optional()
                || _models.model_of(whole.get_complex_type()) != ContainerModel::t_none
                || whole.get_complex_type()->find_property(access.get_member_name().value()) == nullptr) {
                return false;
            }

            expr = base;
            continue;
        }

        if (expr->get_node_type() != NodeType::n_expr_index) {
            return false;
        }

        const FunctionCallExprNode *element = static_cast<IndexExprNode *>(expr)->element_call;

        if (element == nullptr || element->decl == nullptr || element->arguments.size() != 2
            || _models.operation_of(element->decl) != ModelOperation::t_get) {
            return false;
        }

        expr = element->arguments[0];
    }

    return false;
}

void AST::LawTranslator::refuse_unstable_element(AST::FunctionCallExprNode &element, const AST::Node *at)
{
    refuse_unstable_operation(*element.decl, at);
    refuse_unstable_call(element, at);
}

AST::LawTranslator::Place AST::LawTranslator::resolve(
    AST::ExprNode *expr,
    AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    if (expr == nullptr) {
        refuse(k_not_a_place, at);
    }

    if (ExprNode *through = same_storage(expr)) {
        Place place = resolve(through, env, at);
        place.written = expr;
        return place;
    }

    switch (expr->get_node_type()) {
        case NodeType::n_varref: {
            auto &named = static_cast<VarRefNode &>(*expr);

            if (!named.is_var() || !env.contains(&named.get_var().decl())) {
                break;
            }

            Place place(*expr);
            place.root = &named.get_var().decl();
            return place;
        }

        case NodeType::n_member_access: {
            auto &access = static_cast<MemberAccessNode &>(*expr);
            ExprNode *base = access.base_expr();

            if (base == nullptr) {
                break;
            }

            const ValueType whole = AST::value_type_of(base->result_type());

            if (!whole.is_struct() || whole.is_wrapped_optional()) {
                break;
            }

            if (_models.model_of(whole.get_complex_type()) != ContainerModel::t_none) {
                refuse(fmt::format("a field of '{}', which a law reads only through its operations", whole.get_type_desciption()), at);
            }

            const auto *property = whole.get_complex_type()->find_property(access.get_member_name().value());

            if (property == nullptr) {
                break;
            }

            Place place = resolve(base, env, at);
            Place::Step step;
            step.whole = whole;
            step.field = property->index;
            place.steps.push_back(std::move(step));
            place.written = expr;
            return place;
        }

        case NodeType::n_expr_index: {
            FunctionCallExprNode *element = static_cast<IndexExprNode &>(*expr).element_call;

            if (element == nullptr || _models.operation_of(element->decl) != ModelOperation::t_get) {
                break;
            }

            if (element->arguments.size() != 2 || element->decl->args.size() != 2) {
                refuse("an element written at something other than one index", at);
            }

            refuse_unstable_element(*element, at);

            // the container's address first, then the index
            Place place = resolve(element->arguments[0], env, at);
            static_cast<void>(read(place, env, element));

            Place::Step step;
            step.whole = AST::value_type_of(element->decl->args[0]->type());
            step.element = element;
            step.index = arrive(value(element->arguments[1], env), element->decl->args[1]->type(), element);
            place.steps.push_back(std::move(step));
            place.written = expr;
            return place;
        }

        default:
            break;
    }

    refuse(k_not_a_place, at);
}

Proof::term_id_t AST::LawTranslator::read(AST::LawTranslator::Place &place, const AST::LawTranslator::Bindings &env, const AST::Node *at)
{
    return read(place, place.steps.size(), env, at);
}

Proof::term_id_t AST::LawTranslator::read(
    AST::LawTranslator::Place &place,
    size_t depth,
    const AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    const term_id_t held = env.at(place.root);

    if (depth == 0) {
        return held;
    }

    Place::Step &step = place.steps[depth - 1];

    if (step.held == held) {
        return step.read;
    }

    const term_id_t whole = read(place, depth - 1, env, at);

    if (step.element == nullptr) {
        if (!_store->at(whole).sort.is_data()) {
            refuse("a member that is not a field", at);
        }

        step.read = _store->proj(whole, 0, static_cast<uint32_t>(step.field));
    }
    else {
        // an operation may answer without its container: a fixed array's count
        std::vector<term_id_t> args { whole, step.index };
        const std::vector<term_id_t> evaluated = args;
        step.read = made_here(owing_all(evaluated, model_call(*step.element, ModelOperation::t_get, args)), step.element);
    }

    step.held = held;
    return step.read;
}

std::optional<std::string> AST::LawTranslator::unwritable(const AST::VarDeclNode &root) const
{
    if (std::ranges::find(_reading.own, &root) != _reading.own.end()) {
        return std::nullopt;
    }

    if (_reading.left_out.has_value()) {
        return *_reading.left_out;
    }

    return _reading.conditional ? std::optional<std::string>("where it may not run") : std::nullopt;
}

void AST::LawTranslator::write(
    AST::LawTranslator::Place &place,
    Proof::term_id_t arriving,
    AST::LawTranslator::Bindings &env,
    const AST::Node *at,
    bool lent
)
{
    if (ExprNode *held = AST::held_address_in(place.written, lent)) {
        refuse(LiveBorrows::held_write(*held), at);
    }

    write(place, place.steps.size(), arriving, env, at);
}

void AST::LawTranslator::write(
    AST::LawTranslator::Place &place,
    size_t depth,
    Proof::term_id_t arriving,
    AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    if (depth == 0) {
        const VarDeclNode &decl = *place.root;
        const Frame *frame = _frames.empty() ? nullptr : &_frames.back();

        // a borrow is written through, which a value can say only of a parameter handed back
        const bool through = frame != nullptr && std::ranges::find(frame->written, &decl) != frame->written.end();

        if (decl.type().is_pointer() && !through) {
            refuse(k_not_a_place, at);
        }

        if (const std::optional<std::string> why = unwritable(decl)) {
            refuse(fmt::format("a write to '{}', {}", decl.name_full(), *why), at);
        }

        if (frame != nullptr && frame->loop != nullptr
            && std::ranges::find(frame->loop->reads, &decl) != frame->loop->reads.end()) {
            refuse(fmt::format("a write to '{}' that its loop does not hand on", decl.name_full()), at);
        }

        env[&decl] = arrive(arriving, decl.type(), at);
        return;
    }

    const term_id_t whole = read(place, depth - 1, env, at);
    const Place::Step &step = place.steps[depth - 1];

    if (step.element != nullptr) {
        write(place, depth - 1, made_here(element_replaced(step, whole, arriving, at), at), env, at);
        return;
    }

    // a field of a value is the value rebuilt with that one field replaced
    const Sort sort = _store->at(whole).sort;

    if (!sort.is_data()) {
        refuse(k_not_a_place, at);
    }

    const size_t fields = _store->datatype(sort.datatype).constructors.front().fields.size();
    std::vector<term_id_t> rebuilt;

    // a value already built from its fields keeps them, rather than one projection deeper per write
    const Proof::Term built = _store->at(whole);
    const bool direct = built.kind == Proof::TermKind::t_ctor && built.args.size() == fields;

    for (size_t i = 0; i < fields; i++) {
        rebuilt.push_back(i == step.field
            ? arrive(arriving, step.whole.get_complex_type()->get_property_type(i), at)
            : direct ? built.args[i] : _store->proj(whole, 0, static_cast<uint32_t>(i)));
    }

    write(place, depth - 1, _store->ctor(sort.datatype, 0, std::move(rebuilt)), env, at);
}

Proof::term_id_t AST::LawTranslator::element_replaced(
    const AST::LawTranslator::Place::Step &step,
    Proof::term_id_t whole,
    Proof::term_id_t arriving,
    const AST::Node *at
)
{
    if (_models.model_of(step.whole.get_complex_type()) == ContainerModel::t_window) {
        refuse(fmt::format("a write through '{}', into elements another value owns", step.whole.get_type_desciption()), at);
    }

    const Sort sort = _store->at(whole).sort;
    const Sort truth = Sort::boolean();

    for (const FixedModel &known : _fixed) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            const term_id_t placed = arrive(arriving, step.whole.get_complex_type()->instantiation_args[0], at);
            require(_store->op(Op::t_lt, truth, { step.index, _store->integer(known.length, length_sort()) }), at, "an index past the end");
            return _store->app(known.set, { whole, step.index, placed });
        }
    }

    for (const SequenceModel &known : _sequences) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            const term_id_t placed = arrive(arriving, step.whole.get_complex_type()->instantiation_args[0], at);
            require(_store->op(Op::t_lt, truth, { step.index, _store->app(known.count, { whole }) }), at, "an index past the end");
            return _store->app(known.set, { whole, step.index, placed });
        }
    }

    refuse("an element written into something that is not a container", at);
}

AST::LawTranslator::Arguments AST::LawTranslator::arguments_of(
    AST::FunctionCallExprNode &node,
    AST::LawTranslator::Bindings &env
)
{
    const std::vector<VarDeclNode *> &params = node.decl->args;
    Arguments read_in;

    const auto arriving = [&](size_t i, term_id_t argument) {
        return i < params.size() && params[i] != nullptr ? arrive(argument, params[i]->type(), &node) : argument;
    };

    for (size_t i = 0; i < node.arguments.size(); i++) {
        ExprNode *lent = place_of(node.arguments[i]);
        const bool borrows = i < params.size() && params[i] != nullptr && params[i]->type().is_pointer();
        std::optional<Place> place;

        if (borrows && names_place(lent) && env.contains(AST::place_root_of(lent))) {
            place.emplace(resolve(lent, env, &node));
        }

        read_in.values.push_back(arriving(i, place.has_value() ? read(*place, env, &node) : value(node.arguments[i], env)));
        read_in.places.push_back(std::move(place));
    }

    // what an argument after it wrote is what the callee finds there. the first read stands for the address,
    // whose index the program checked
    for (size_t i = 0; i < read_in.values.size(); i++) {
        if (std::optional<Place> &place = read_in.places[i]; place.has_value()) {
            const term_id_t now = arriving(i, read(*place, env, &node));

            if (now != read_in.values[i]) {
                read_in.values[i] = owing(read_in.values[i], now);
            }
        }
    }

    return read_in;
}

Proof::term_id_t AST::LawTranslator::write_back(
    AST::FunctionCallExprNode &node,
    Proof::term_id_t applied,
    std::vector<std::optional<AST::LawTranslator::Place>> &places,
    AST::LawTranslator::Bindings &env
)
{
    const FunctionDeclNode &decl = *node.decl;
    const std::vector<const VarDeclNode *> &written = _borrows.written_params(decl);
    const bool answers = !decl.get_return_type().is_void();

    for (size_t k = 0; k < written.size(); k++) {
        const auto position = std::ranges::find(decl.args, written[k]);
        const size_t i = static_cast<size_t>(position - decl.args.begin());

        if (i >= places.size() || !places[i].has_value()) {
            refuse(fmt::format("a call to '{}', which writes through something other than a local", decl.func_name()), &node);
        }

        Place &place = *places[i];

        if (const std::optional<std::string> why = unwritable(*place.root)) {
            refuse(fmt::format("a call to '{}', which writes through an argument, {}", decl.func_name(), *why), &node);
        }

        const auto field = static_cast<uint32_t>((answers ? 1 : 0) + k);
        term_id_t arriving = _store->proj(applied, 0, field);
        const ParamWrites writes = _borrows.param_writes(decl)[i];

        // a field the callee never writes is the one it was lent: the value rebuilt with only its written ones
        const ValueType type = AST::value_type_of(place.written->result_type());

        if (!writes.whole && type.is_struct() && type.get_complex_type() != nullptr
            && _models.model_of(type.get_complex_type()) == ContainerModel::t_none) {
            const term_id_t before = read(place, env, &node);
            const Sort sort = _store->at(before).sort;
            const size_t count = sort.is_data() ? _store->datatype(sort.datatype).constructors.front().fields.size() : 0;

            if (sort.is_data() && _store->datatype(sort.datatype).constructors.size() == 1
                && count == type.get_complex_type()->property_count() && writes.fields.size() < count) {
                const Proof::Term built = _store->at(before);
                const bool direct = built.kind == Proof::TermKind::t_ctor && built.args.size() == count;
                std::vector<term_id_t> rebuilt;

                for (size_t f = 0; f < count; f++) {
                    rebuilt.push_back(writes.fields.contains(f)
                        ? _store->proj(arriving, 0, static_cast<uint32_t>(f))
                        : direct ? built.args[f] : _store->proj(before, 0, static_cast<uint32_t>(f)));
                }

                arriving = _store->ctor(sort.datatype, 0, std::move(rebuilt));
            }
        }

        write(place, arriving, env, &node, true);
    }

    return answers ? _store->proj(applied, 0, 0) : _store->true_term();
}

Proof::term_id_t AST::LawTranslator::where_run(Proof::term_id_t when, const std::function<Proof::term_id_t()> &operand)
{
    Reading outer = std::exchange(_reading, Reading { true, _reading.left_out, {} });
    _path.push_back(when);

    const term_id_t read = operand();

    _path.pop_back();
    _reading = std::move(outer);

    return read;
}

Proof::term_id_t AST::LawTranslator::left_out(AST::FunctionCallExprNode &step, AST::LawTranslator::Bindings &env)
{
    std::string why = fmt::format("inside '{}', whose condition may change nothing", step.decl->namespaced_func_name());

    Reading outer = std::exchange(_reading, Reading { false, std::move(why), {} });
    const term_id_t read = value(step.arguments[0], env);
    _reading = std::move(outer);

    return read;
}

void AST::LawTranslator::seat_temporaries(AST::TemporaryBindExprNode &bind, AST::LawTranslator::Bindings &env)
{
    for (const VarDeclNode *temporary : bind.temporaries) {
        if (temporary->init_expr == nullptr) {
            refuse("a temporary with no value", &bind);
        }

        env[temporary] = arrive(value(temporary->init_expr, env), temporary->type(), &bind);
        _reading.own.push_back(temporary);
    }

    // a collection built in place: the appends that fill a temporary
    for (const NodeReference &statement : bind.statements) {
        FunctionCallExprNode *changes = statement.is_expression_node()
            ? effect_call(static_cast<ExprNode *>(statement.node()))
            : nullptr;

        if (changes == nullptr) {
            refuse("a collection built in place by something other than appending to it", &bind);
        }

        // the appends are in what the temporary holds after them
        static_cast<void>(effect(*changes, env));
    }
}

Proof::term_id_t AST::LawTranslator::with_temporaries(
    AST::TemporaryBindExprNode &bind,
    AST::LawTranslator::Bindings &env,
    const std::function<Proof::term_id_t()> &body
)
{
    // what each name held, to tell what binding them worked out
    const Bindings before = env;
    const size_t own = _reading.own.size();

    seat_temporaries(bind, env);

    // a temporary was evaluated whether or not the body reads it
    const term_id_t read = owing_values(changed_bindings(before, env), body);

    for (const VarDeclNode *temporary : bind.temporaries) {
        env.erase(temporary);
    }

    _reading.own.resize(own);

    return read;
}
