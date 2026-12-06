#include "AST/ASTLawTerm.h"

#include "AST/ASTPlaceExpr.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>

// a container is read through the model its type declares, never through its body: the operations
// below are what `array.eco`, `fixed_array.eco` and `slice.eco` mark, and the differential pins each
// one to the compiled program

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Sort Sort;
    typedef Proof::term_id_t term_id_t;

    // the longest fixed array read as a value of one constructor per element
    constexpr uint64_t k_longest_fixed = 64;
};

Proof::Sort AST::LawTranslator::length_sort() const
{
    const IntegerSize size = get_integer_size(ValueTypePrimitive::t_usize);
    return Sort::integer(static_cast<uint8_t>(size.bit_width()), size.is_signed);
}

Proof::Sort AST::LawTranslator::model_sort(AST::ComplexType *type, AST::ContainerModel model, const AST::Node *at)
{
    if (type->instantiation_args.empty()) {
        refuse(fmt::format("the type '{}'", type->name.value_or("<anonymous>")), at);
    }

    const Sort element = sort_of(type->instantiation_args[0], at);

    if (model == ContainerModel::t_sequence) {
        return Sort::data(sequence_model(element).datatype);
    }

    if (model == ContainerModel::t_window) {
        return Sort::data(window_model(element).datatype);
    }

    if (model == ContainerModel::t_cursor) {
        return Sort::data(cursor_model(element).datatype);
    }

    if (type->instantiation_args.size() < 2 || !type->instantiation_args[1].is_const_value()) {
        refuse(fmt::format("the type '{}', whose length is not known", type->name.value_or("<anonymous>")), at);
    }

    return Sort::data(fixed_model(element, type->instantiation_args[1].const_value_bits(), at).datatype);
}

const AST::LawTranslator::SequenceModel &AST::LawTranslator::sequence_model(const Proof::Sort &element)
{
    for (const SequenceModel &known : _sequences) {
        if (known.element == element) {
            return known;
        }
    }

    const Sort length = length_sort();
    const std::string name = fmt::format("sequence<{}>", _store->spelling(element));

    SequenceModel model;
    model.element = element;
    model.datatype = _store->add_datatype({ name, {} });

    const Sort sequence = Sort::data(model.datatype);
    _store->datatype(model.datatype).constructors = {
        Proof::Constructor { "empty", {}, {} },
        Proof::Constructor { "push", { sequence, element }, { "init", "last" } },
    };

    model.count = _store->declare_function(fmt::format("count<{}>", name), length);
    model.at = _store->declare_function(fmt::format("at<{}>", name), element);
    model.set = _store->declare_function(fmt::format("set<{}>", name), sequence);

    const auto param = [&](const char *spelled, Proof::function_id_t function, const Sort &sort) {
        return _store->var(fmt::format("${}#{}", spelled, function), sort);
    };

    const term_id_t zero = _store->integer(0, length);
    const term_id_t one = _store->integer(1, length);

    // what every arm over `push(init, last)` reads
    const auto init = [&](term_id_t s) { return _store->proj(s, 1, 0); };
    const auto last = [&](term_id_t s) { return _store->proj(s, 1, 1); };
    const auto count = [&](term_id_t s) { return _store->app(model.count, { s }); };

    {
        const term_id_t s = param("s", model.count, sequence);
        const term_id_t pushed = _store->op(Op::t_add, length, { count(init(s)), one });
        _store->define_function(model.count, { s }, _store->match(s, { zero, pushed }, length), true, 0);
    }

    // the element at an index: the last one where the index is the length of what precedes it
    {
        const term_id_t s = param("s", model.at, sequence);
        const term_id_t i = param("i", model.at, length);
        const term_id_t found = _store->ite(_store->eq(i, count(init(s))), last(s), _store->app(model.at, { init(s), i }));
        _store->define_function(model.at, { s, i }, _store->match(s, { unreachable(element), found }, element), true, 0);
    }

    {
        const term_id_t s = param("s", model.set, sequence);
        const term_id_t i = param("i", model.set, length);
        const term_id_t x = param("x", model.set, element);
        const term_id_t here = _store->ctor(model.datatype, 1, { init(s), x });
        const term_id_t deeper = _store->ctor(model.datatype, 1, { _store->app(model.set, { init(s), i, x }), last(s) });
        const term_id_t replaced = _store->ite(_store->eq(i, count(init(s))), here, deeper);
        _store->define_function(model.set, { s, i, x }, _store->match(s, { unreachable(sequence), replaced }, sequence), true, 0);
    }

    _sequences.push_back(model);

    return _sequences.back();
}

const AST::LawTranslator::WindowModel &AST::LawTranslator::window_model(const Proof::Sort &element)
{
    for (const WindowModel &known : _windows) {
        if (known.element == element) {
            return known;
        }
    }

    const Sort sequence = Sort::data(sequence_model(element).datatype);
    const Sort length = length_sort();
    const std::string name = fmt::format("window<{}>", _store->spelling(element));

    WindowModel model;
    model.element = element;
    model.datatype = _store->add_datatype({ name, {} });
    _store->datatype(model.datatype).constructors = {
        Proof::Constructor { name, { sequence, length, length }, { "base", "start", "count" } },
    };

    _windows.push_back(model);

    return _windows.back();
}

const AST::LawTranslator::CursorModel &AST::LawTranslator::cursor_model(const Proof::Sort &element)
{
    for (const CursorModel &known : _cursors) {
        if (known.element == element) {
            return known;
        }
    }

    const Sort window = Sort::data(window_model(element).datatype);
    const std::string name = fmt::format("cursor<{}>", _store->spelling(element));

    CursorModel model;
    model.element = element;
    model.datatype = _store->add_datatype({ name, {} });
    _store->datatype(model.datatype).constructors = {
        Proof::Constructor { name, { window, length_sort() }, { "window", "stepped" } },
    };

    _cursors.push_back(model);

    return _cursors.back();
}

std::vector<Proof::term_id_t> AST::LawTranslator::window_invariant(Proof::term_id_t window)
{
    const Sort sort = _store->at(window).sort;

    for (const WindowModel &known : _windows) {
        if (!sort.is_data() || known.datatype != sort.datatype) {
            continue;
        }

        // the same two checks `sub` makes, so neither sum can wrap
        const Sort length = length_sort();
        const term_id_t base = _store->app(sequence_model(known.element).count, { _store->proj(window, 0, 0) });
        const term_id_t start = _store->proj(window, 0, 1);
        const term_id_t count = _store->proj(window, 0, 2);

        return {
            _store->op(Op::t_le, Sort::boolean(), { start, base }),
            _store->op(Op::t_le, Sort::boolean(), { count, _store->op(Op::t_sub, length, { base, start }) }),
        };
    }

    // a cursor walks such a window, and never past its end
    for (const CursorModel &known : _cursors) {
        if (!sort.is_data() || known.datatype != sort.datatype) {
            continue;
        }

        const term_id_t walked = _store->proj(window, 0, 0);
        std::vector<term_id_t> holds = window_invariant(walked);
        holds.push_back(_store->op(Op::t_le, Sort::boolean(), { _store->proj(window, 0, 1), _store->proj(walked, 0, 2) }));

        return holds;
    }

    return {};
}

const AST::LawTranslator::FixedModel &AST::LawTranslator::fixed_model(
    const Proof::Sort &element,
    uint64_t length,
    const AST::Node *at
)
{
    for (const FixedModel &known : _fixed) {
        if (known.element == element && known.length == length) {
            return known;
        }
    }

    if (length > k_longest_fixed) {
        refuse(fmt::format("a fixed array of more than {} elements", k_longest_fixed), at);
    }

    const Sort index = length_sort();
    const std::string name = fmt::format("fixed<{}, {}>", _store->spelling(element), length);

    FixedModel model;
    model.element = element;
    model.length = length;
    model.datatype = _store->add_datatype({ name, {} });

    Proof::Constructor constructor;
    constructor.name = name;

    for (uint64_t i = 0; i < length; i++) {
        constructor.fields.push_back(element);
        constructor.field_names.push_back(fmt::format("{}", i));
    }

    _store->datatype(model.datatype).constructors = { std::move(constructor) };

    const Sort fixed = Sort::data(model.datatype);
    model.at = _store->declare_function(fmt::format("at<{}>", name), element);
    model.set = _store->declare_function(fmt::format("set<{}>", name), fixed);

    {
        const term_id_t a = _store->var(fmt::format("$a#{}", model.at), fixed);
        const term_id_t i = _store->var(fmt::format("$i#{}", model.at), index);
        term_id_t found = unreachable(element);

        for (uint64_t k = length; k-- > 0;) {
            found = _store->ite(_store->eq(i, _store->integer(k, index)), _store->proj(a, 0, static_cast<uint32_t>(k)), found);
        }

        _store->define_function(model.at, { a, i }, found);
    }

    {
        const term_id_t a = _store->var(fmt::format("$a#{}", model.set), fixed);
        const term_id_t i = _store->var(fmt::format("$i#{}", model.set), index);
        const term_id_t x = _store->var(fmt::format("$x#{}", model.set), element);
        std::vector<term_id_t> fields;

        for (uint64_t k = 0; k < length; k++) {
            const term_id_t kept = _store->proj(a, 0, static_cast<uint32_t>(k));
            fields.push_back(_store->ite(_store->eq(i, _store->integer(k, index)), x, kept));
        }

        const term_id_t inside = _store->op(Op::t_lt, Sort::boolean(), { i, _store->integer(length, index) });
        const term_id_t replaced = _store->ite(inside, _store->ctor(model.datatype, 0, std::move(fields)), unreachable(fixed));
        _store->define_function(model.set, { a, i, x }, replaced);
    }

    _fixed.push_back(model);

    return _fixed.back();
}

void AST::LawTranslator::refuse_unmodelled(const AST::FunctionDeclNode &decl, const AST::Node *at)
{
    ValueType about;

    if (decl.has_receiver() && !decl.args.empty() && decl.args[0] != nullptr) {
        about = decl.args[0]->type();
    }
    else if (decl.is_constructor()) {
        about = decl.get_return_type();
    }
    else if (decl.is_operator() && !decl.args.empty() && decl.args[0] != nullptr) {
        about = decl.args[0]->type();
    }
    else {
        return;
    }

    if (about.is_pointer()) {
        about = about.pointee();
    }

    if (!about.is_struct()) {
        return;
    }

    ComplexType *owner = about.get_complex_type();

    if (container_model_of(owner) == ContainerModel::t_none) {
        return;
    }

    // an operator a program declares over a container is its own, and read like any function
    if (decl.is_operator() && decl.declared_in.module != owner->template_or_self()->declared_in.module) {
        return;
    }

    refuse(fmt::format("'{}' of '{}', which a law does not read", decl.func_name(), about.get_type_desciption()), at);
}

Proof::term_id_t AST::LawTranslator::model_call(
    AST::FunctionCallExprNode &node,
    AST::ModelOperation operation,
    std::vector<Proof::term_id_t> &args
)
{
    const ValueType returned = node.decl->get_return_type();
    const Sort length = length_sort();
    const Sort truth = Sort::boolean();

    if (operation == ModelOperation::t_new) {
        return zero_of(sort_of(returned, &node), &node);
    }

    if (args.empty()) {
        refuse(fmt::format("'{}', called with nothing to read", node.decl->func_name()), &node);
    }

    const term_id_t container = args[0];
    const Sort sort = _store->at(container).sort;

    if (operation == ModelOperation::t_copy) {
        return container;
    }

    // a cursor reads the element it stepped past, and where that is
    for (const CursorModel &known : _cursors) {
        if (!sort.is_data() || known.datatype != sort.datatype) {
            continue;
        }

        const term_id_t walked = _store->proj(container, 0, 0);
        const term_id_t at = _store->op(Op::t_sub, length, { _store->proj(container, 0, 1), _store->integer(1, length) });

        if (operation == ModelOperation::t_key) {
            return at;
        }

        if (operation != ModelOperation::t_current) {
            refuse(fmt::format("'{}', which a cursor does not answer", node.decl->func_name()), &node);
        }

        require(_store->op(Op::t_lt, truth, { at, _store->proj(walked, 0, 2) }), &node, "an element read before the cursor reached one");

        const term_id_t shifted = _store->op(Op::t_add, length, { _store->proj(walked, 0, 1), at });
        return _store->app(sequence_model(known.element).at, { _store->proj(walked, 0, 0), shifted });
    }

    const FixedModel *fixed = nullptr;
    const SequenceModel *sequence = nullptr;
    const WindowModel *window = nullptr;

    for (const FixedModel &known : _fixed) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            fixed = &known;
        }
    }

    for (const SequenceModel &known : _sequences) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            sequence = &known;
        }
    }

    for (const WindowModel &known : _windows) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            window = &known;
        }
    }

    if (fixed == nullptr && sequence == nullptr && window == nullptr) {
        refuse(fmt::format("'{}' over something that is not a container", node.decl->func_name()), &node);
    }

    term_id_t count = Proof::k_no_term;

    if (fixed != nullptr) {
        count = _store->integer(fixed->length, length);
    }
    else if (sequence != nullptr) {
        count = _store->app(sequence->count, { container });
    }
    else {
        count = _store->proj(container, 0, 2);
    }

    switch (operation) {
        case ModelOperation::t_count:
            return count;

        case ModelOperation::t_empty:
            return _store->eq(count, _store->integer(0, length));

        case ModelOperation::t_get: {
            if (args.size() != 2) {
                refuse(fmt::format("'{}', which reads an element at something other than one index", node.decl->func_name()), &node);
            }

            const term_id_t index = args[1];
            require(_store->op(Op::t_lt, truth, { index, count }), &node, "an index past the end");

            if (fixed != nullptr) {
                return _store->app(fixed->at, { container, index });
            }

            if (sequence != nullptr) {
                return _store->app(sequence->at, { container, index });
            }

            const term_id_t shifted = _store->op(Op::t_add, length, { _store->proj(container, 0, 1), index });
            return _store->app(sequence_model(window->element).at, { _store->proj(container, 0, 0), shifted });
        }

        // the same storage, from further along and no further than it reached
        case ModelOperation::t_sub: {
            if (window == nullptr || args.size() != 3) {
                refuse(fmt::format("'{}', which is not a window into a window", node.decl->func_name()), &node);
            }

            const term_id_t from = args[1];
            const term_id_t taken = args[2];
            require(_store->op(Op::t_le, truth, { from, count }), &node, "a window that starts past the end");
            require(_store->op(Op::t_le, truth, { taken, _store->op(Op::t_sub, length, { count, from }) }), &node, "a window that ends past the end");

            const term_id_t start = _store->op(Op::t_add, length, { _store->proj(container, 0, 1), from });
            return _store->ctor(window->datatype, 0, { _store->proj(container, 0, 0), start, taken });
        }

        // a cursor at the start: over all of a sequence, or over the window it is given
        case ModelOperation::t_iterate: {
            if (fixed != nullptr) {
                break;
            }

            const Sort element = sequence != nullptr ? sequence->element : window->element;
            const term_id_t walked = sequence != nullptr
                ? _store->ctor(window_model(element).datatype, 0, { container, _store->integer(0, length), count })
                : container;

            return _store->ctor(cursor_model(element).datatype, 0, { walked, _store->integer(0, length) });
        }

        case ModelOperation::t_none:
        case ModelOperation::t_new:
        case ModelOperation::t_copy:
        case ModelOperation::t_push:
        case ModelOperation::t_pop:
        case ModelOperation::t_clear:
        case ModelOperation::t_advance:
        case ModelOperation::t_current:
        case ModelOperation::t_key:
            break;
    }

    refuse(
        fmt::format(
            "'{}' over '{}', which a law does not read",
            node.decl->func_name(),
            node.decl->args.empty() ? std::string() : node.decl->args[0]->type().get_type_desciption()),
        &node
    );
}

AST::FunctionCallExprNode *AST::LawTranslator::effect_call(AST::ExprNode *expr) const
{
    expr = AST::strip_implicit_casts(expr);

    while (expr != nullptr && expr->get_node_type() == NodeType::n_expr_move) {
        expr = AST::strip_implicit_casts(static_cast<MoveExprNode *>(expr)->operand);
    }

    if (expr == nullptr || expr->get_node_type() != NodeType::n_expr_call) {
        return nullptr;
    }

    auto *call = static_cast<FunctionCallExprNode *>(expr);

    return model_operation_writes(model_operation_of(call->decl)) ? call : nullptr;
}

Proof::term_id_t AST::LawTranslator::effect(AST::FunctionCallExprNode &node, AST::LawTranslator::Bindings &env)
{
    const ModelOperation operation = model_operation_of(node.decl);

    if (node.arguments.empty()) {
        refuse(fmt::format("'{}', called with nothing to change", node.decl->func_name()), &node);
    }

    std::vector<term_id_t> args;

    for (size_t i = 0; i < node.arguments.size(); i++) {
        const term_id_t argument = value(node.arguments[i], env);
        args.push_back(i < node.decl->args.size() && node.decl->args[i] != nullptr
            ? arrive(argument, node.decl->args[i]->type(), &node)
            : argument);
    }

    const term_id_t container = args[0];
    const Sort sort = _store->at(container).sort;

    // a cursor steps one along while there is an element left, and says whether it did
    if (operation == ModelOperation::t_advance) {
        const auto known = std::find_if(_cursors.begin(), _cursors.end(), [&](const CursorModel &cursor) {
            return sort.is_data() && cursor.datatype == sort.datatype;
        });

        if (known == _cursors.end()) {
            refuse(fmt::format("'{}' over something that is not a cursor", node.decl->func_name()), &node);
        }

        const Sort length = length_sort();
        const term_id_t walked = _store->proj(container, 0, 0);
        const term_id_t stepped = _store->proj(container, 0, 1);
        const term_id_t more = _store->op(Op::t_lt, Sort::boolean(), { stepped, _store->proj(walked, 0, 2) });
        const term_id_t next = _store->ite(more, _store->op(Op::t_add, length, { stepped, _store->integer(1, length) }), stepped);

        ExprNode *place = node.arguments[0];

        while (place != nullptr && place->get_node_type() == NodeType::n_expr_addrof) {
            place = static_cast<AddrOfExprNode *>(place)->operand;
        }

        assign(place, _store->ctor(known->datatype, 0, { walked, next }), env, &node);

        return more;
    }

    const SequenceModel *sequence = nullptr;

    for (const SequenceModel &known : _sequences) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            sequence = &known;
        }
    }

    if (sequence == nullptr) {
        refuse(fmt::format("'{}' over something that is not a sequence", node.decl->func_name()), &node);
    }

    term_id_t changed = Proof::k_no_term;
    term_id_t answer = Proof::k_no_term;

    switch (operation) {
        case ModelOperation::t_push:
            if (args.size() != 2) {
                refuse(fmt::format("'{}', which appends something other than one element", node.decl->func_name()), &node);
            }

            changed = _store->ctor(sequence->datatype, 1, { container, args[1] });
            break;

        case ModelOperation::t_pop: {
            const term_id_t count = _store->app(sequence->count, { container });
            require(_store->op(Op::t_lt, Sort::boolean(), { _store->integer(0, length_sort()), count }), &node, "a pop from an empty sequence");

            changed = _store->proj(container, 1, 0);
            answer = _store->proj(container, 1, 1);
            break;
        }

        case ModelOperation::t_clear:
            changed = _store->ctor(sequence->datatype, 0, {});
            break;

        case ModelOperation::t_none:
        case ModelOperation::t_new:
        case ModelOperation::t_copy:
        case ModelOperation::t_count:
        case ModelOperation::t_empty:
        case ModelOperation::t_get:
        case ModelOperation::t_sub:
        case ModelOperation::t_iterate:
        case ModelOperation::t_advance:
        case ModelOperation::t_current:
        case ModelOperation::t_key:
            refuse(fmt::format("'{}', which does not change its container", node.decl->func_name()), &node);
    }

    // what the call was given its container through: a place it writes back to
    ExprNode *place = node.arguments[0];

    while (place != nullptr && place->get_node_type() == NodeType::n_expr_addrof) {
        place = static_cast<AddrOfExprNode *>(place)->operand;
    }

    assign(place, changed, env, &node);

    return answer;
}

void AST::LawTranslator::assign_element(
    AST::FunctionCallExprNode &element,
    Proof::term_id_t arriving,
    AST::LawTranslator::Bindings &env,
    const AST::Node *at
)
{
    if (element.arguments.size() != 2 || element.decl == nullptr || element.decl->args.empty()) {
        refuse("an element written at something other than one index", at);
    }

    ValueType container_type = element.decl->args[0]->type();

    if (container_type.is_pointer()) {
        container_type = container_type.pointee();
    }

    if (container_model_of(container_type.get_complex_type()) == ContainerModel::t_window) {
        refuse(fmt::format("a write through '{}', into elements another value owns", container_type.get_type_desciption()), at);
    }

    const term_id_t container = value(element.arguments[0], env);
    const term_id_t index = value(element.arguments[1], env);
    const Sort sort = _store->at(container).sort;
    const Sort truth = Sort::boolean();
    term_id_t changed = Proof::k_no_term;

    for (const FixedModel &known : _fixed) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            const term_id_t placed = arrive(arriving, container_type.get_complex_type()->instantiation_args[0], at);
            require(_store->op(Op::t_lt, truth, { index, _store->integer(known.length, length_sort()) }), at, "an index past the end");
            changed = _store->app(known.set, { container, index, placed });
        }
    }

    for (const SequenceModel &known : _sequences) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            const term_id_t placed = arrive(arriving, container_type.get_complex_type()->instantiation_args[0], at);
            require(_store->op(Op::t_lt, truth, { index, _store->app(known.count, { container }) }), at, "an index past the end");
            changed = _store->app(known.set, { container, index, placed });
        }
    }

    if (changed == Proof::k_no_term) {
        refuse("an element written into something that is not a container", at);
    }

    ExprNode *place = element.arguments[0];

    while (place != nullptr && place->get_node_type() == NodeType::n_expr_addrof) {
        place = static_cast<AddrOfExprNode *>(place)->operand;
    }

    assign(place, changed, env, at);
}

std::vector<AST::LawTranslator::Domain> AST::LawTranslator::model_domains() const
{
    std::vector<Domain> domains;
    const Sort truth = Sort::boolean();

    // an element is there below the length, and only there
    const auto below = [&](Proof::function_id_t function, term_id_t length) {
        const std::vector<term_id_t> &params = _store->function(function).params;
        domains.push_back(Domain { function, { _store->op(Op::t_lt, truth, { params[1], length }) } });
    };

    for (const SequenceModel &model : _sequences) {
        const term_id_t at_count = _store->app(model.count, { _store->function(model.at).params[0] });
        const term_id_t set_count = _store->app(model.count, { _store->function(model.set).params[0] });
        below(model.at, at_count);
        below(model.set, set_count);
    }

    for (const FixedModel &model : _fixed) {
        below(model.at, _store->integer(model.length, length_sort()));
        below(model.set, _store->integer(model.length, length_sort()));
    }

    return domains;
}
