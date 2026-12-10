#include "AST/ASTLawTerm.h"

#include "AST/ASTPlaceExpr.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>

// a container is read through the model its type conforms to, never through its body: which call is
// which operation is AST::ContainerModels', and the differential pins each one to the compiled program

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
    if (model == ContainerModel::t_text) {
        return Sort::data(text_model().datatype);
    }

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

// every body minted here is one the kernel's sequence theory is proven against (`SeqBody`): a change
// to one is a change to both, or the theory no longer applies and its facts go unproven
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
    model.fits = _store->declare_function(fmt::format("fits<{}>", name), Sort::boolean());
    model.mismatch = _store->declare_function(fmt::format("mismatch<{}>", name), length);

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

    {
        const term_id_t s = param("s", model.fits, sequence);
        const term_id_t below = _store->op(Op::t_lt, Sort::boolean(), { count(init(s)), _store->integer(length.mask(), length) });
        const term_id_t pushed = _store->op(Op::t_and, Sort::boolean(), { _store->app(model.fits, { init(s) }), below });
        _store->define_function(model.fits, { s }, _store->match(s, { _store->true_term(), pushed }, Sort::boolean()), true, 0);
    }

    // the first index from `i` on where `a` and `b` differ, or where the shorter one ends
    {
        const term_id_t a = param("a", model.mismatch, sequence);
        const term_id_t b = param("b", model.mismatch, sequence);
        const term_id_t i = param("i", model.mismatch, length);
        const term_id_t next = _store->app(model.mismatch, { a, b, _store->op(Op::t_add, length, { i, one }) });
        const term_id_t agree = _store->ite(_store->eq(_store->app(model.at, { a, i }), _store->app(model.at, { b, i })), next, i);
        const term_id_t in_b = _store->ite(_store->op(Op::t_lt, Sort::boolean(), { i, count(b) }), agree, i);
        _store->define_function(model.mismatch, { a, b, i }, _store->ite(_store->op(Op::t_lt, Sort::boolean(), { i, count(a) }), in_b, i), true);
    }

    _sequences.push_back(model);

    return _sequences.back();
}

const AST::LawTranslator::TextModel &AST::LawTranslator::text_model()
{
    if (_text.has_value()) {
        return _text.value();
    }

    const SequenceModel &bytes = sequence_model(Sort::integer(8, false));
    const Sort sequence = Sort::data(bytes.datatype);
    const Sort length = length_sort();
    const std::string name = _store->spelling(sequence);

    TextModel model;
    model.datatype = bytes.datatype;
    model.cat = _store->declare_function(fmt::format("cat<{}>", name), sequence);
    model.take = _store->declare_function(fmt::format("take<{}>", name), sequence);
    model.drop = _store->declare_function(fmt::format("drop<{}>", name), sequence);
    model.less = _store->declare_function(fmt::format("less<{}>", name), Sort::boolean());

    const term_id_t empty = _store->ctor(bytes.datatype, 0, {});
    const auto init = [&](term_id_t s) { return _store->proj(s, 1, 0); };
    const auto last = [&](term_id_t s) { return _store->proj(s, 1, 1); };
    const auto count = [&](term_id_t s) { return _store->app(bytes.count, { s }); };

    // `a` followed by `b`, one of `b`'s pushes at a time
    {
        const term_id_t a = _store->var(fmt::format("$a#{}", model.cat), sequence);
        const term_id_t b = _store->var(fmt::format("$b#{}", model.cat), sequence);
        const term_id_t pushed = _store->ctor(bytes.datatype, 1, { _store->app(model.cat, { a, init(b) }), last(b) });
        _store->define_function(model.cat, { a, b }, _store->match(b, { a, pushed }, sequence), true, 1);
    }

    // the first `n`: all of it where `n` reaches past what precedes the last
    {
        const term_id_t s = _store->var(fmt::format("$s#{}", model.take), sequence);
        const term_id_t n = _store->var(fmt::format("$n#{}", model.take), length);
        const term_id_t shorter = _store->op(Op::t_le, Sort::boolean(), { n, count(init(s)) });
        const term_id_t taken = _store->ite(shorter, _store->app(model.take, { init(s), n }), s);
        _store->define_function(model.take, { s, n }, _store->match(s, { empty, taken }, sequence), true, 0);
    }

    // all but the first `k`: the last survives where `k` stops before it
    {
        const term_id_t s = _store->var(fmt::format("$s#{}", model.drop), sequence);
        const term_id_t k = _store->var(fmt::format("$k#{}", model.drop), length);
        const term_id_t before = _store->op(Op::t_le, Sort::boolean(), { k, count(init(s)) });
        const term_id_t kept = _store->ite(before, _store->ctor(bytes.datatype, 1, { _store->app(model.drop, { init(s), k }), last(s) }), empty);
        _store->define_function(model.drop, { s, k }, _store->match(s, { empty, kept }, sequence), true, 0);
    }

    // `a` before `b` from index `i` on: the first byte that differs decides, else the shorter
    {
        const term_id_t a = _store->var(fmt::format("$a#{}", model.less), sequence);
        const term_id_t b = _store->var(fmt::format("$b#{}", model.less), sequence);
        const term_id_t i = _store->var(fmt::format("$i#{}", model.less), length);
        const term_id_t truth = _store->true_term();
        const term_id_t falsity = _store->false_term();
        const term_id_t byte_a = _store->app(bytes.at, { a, i });
        const term_id_t byte_b = _store->app(bytes.at, { b, i });
        const term_id_t in_a = _store->op(Op::t_lt, Sort::boolean(), { i, count(a) });
        const term_id_t in_b = _store->op(Op::t_lt, Sort::boolean(), { i, count(b) });
        const term_id_t next = _store->app(model.less, { a, b, _store->op(Op::t_add, length, { i, _store->integer(1, length) }) });
        const term_id_t tied = _store->ite(_store->eq(byte_a, byte_b), next, falsity);
        const term_id_t decided = _store->ite(_store->op(Op::t_lt, Sort::boolean(), { byte_a, byte_b }), truth, tied);
        _store->define_function(model.less, { a, b, i }, _store->ite(in_a, _store->ite(in_b, decided, falsity), in_b), true);
    }

    _text = model;

    return _text.value();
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

std::vector<Proof::term_id_t> AST::LawTranslator::window_invariant(Proof::term_id_t window, bool grown)
{
    const Sort sort = _store->at(window).sort;

    for (const SequenceModel &known : _sequences) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            if (grown) {
                return {};
            }

            return { _store->app(known.fits, { window }) };
        }
    }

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
            _store->app(sequence_model(known.element).fits, { _store->proj(window, 0, 0) }),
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

    // a struct holds what each of its fields does
    std::vector<term_id_t> holds;

    if (sort.is_data() && _store->datatype(sort.datatype).constructors.size() == 1) {
        const size_t fields = _store->datatype(sort.datatype).constructors[0].fields.size();

        for (size_t k = 0; k < fields; k++) {
            for (const term_id_t held : window_invariant(_store->proj(window, 0, static_cast<uint32_t>(k)), grown)) {
                holds.push_back(held);
            }
        }
    }

    return holds;
}

bool AST::LawTranslator::keeps_length(Proof::term_id_t after, Proof::term_id_t before)
{
    if (after == before) {
        return true;
    }

    // a copy: a projection interned below may move the store's terms
    const Proof::Term term = _store->at(after);

    if (term.kind == Proof::TermKind::t_ite) {
        return keeps_length(term.args[1], before) && keeps_length(term.args[2], before);
    }

    // an integer or a bool holds no sequence
    if (!term.sort.is_data()) {
        return true;
    }

    for (const SequenceModel &known : _sequences) {
        if (known.datatype != term.sort.datatype) {
            continue;
        }

        if (term.kind == Proof::TermKind::t_ctor) {
            return term.value == 0;
        }

        // what `pop` leaves
        if (term.kind == Proof::TermKind::t_proj && term.aux == 1 && term.value == 0) {
            return keeps_length(term.args[0], before);
        }

        const bool cut = _text.has_value() && known.datatype == _text->datatype
            && (term.value == _text->take || term.value == _text->drop);

        if (term.kind == Proof::TermKind::t_app && (term.value == known.set || cut)) {
            return keeps_length(term.args[0], before);
        }

        return false;
    }

    const Proof::Datatype &type = _store->datatype(term.sort.datatype);

    if (term.kind != Proof::TermKind::t_ctor || type.constructors.size() != 1) {
        return false;
    }

    for (size_t k = 0; k < term.args.size(); k++) {
        if (!keeps_length(term.args[k], _store->proj(before, 0, static_cast<uint32_t>(k)))) {
            return false;
        }
    }

    return true;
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

    if (operation == ModelOperation::t_copy || operation == ModelOperation::t_identity) {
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

        // the same storage, from further along and no further than it reached. text is a new run of bytes
        case ModelOperation::t_sub: {
            if (sequence != nullptr && args.size() == 3 && _text.has_value() && _text->datatype == sequence->datatype) {
                const term_id_t from = args[1];
                const term_id_t taken = args[2];
                require(_store->op(Op::t_le, truth, { from, count }), &node, "a substring that starts past the end");
                require(_store->op(Op::t_le, truth, { taken, _store->op(Op::t_sub, length, { count, from }) }), &node, "a substring that ends past the end");

                return _store->app(_text->take, { _store->app(_text->drop, { container, from }), taken });
            }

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

        case ModelOperation::t_equals:
            if (args.size() != 2 || _store->at(args[1]).sort != sort) {
                refuse(fmt::format("'{}', which compares something other than two runs of the same elements", node.decl->func_name()), &node);
            }

            return _store->eq(container, args[1]);

        case ModelOperation::t_less:
            if (sequence == nullptr || args.size() != 2 || _store->at(args[1]).sort != sort
                || sequence->datatype != text_model().datatype) {
                refuse(fmt::format("'{}', which orders something other than two runs of bytes", node.decl->func_name()), &node);
            }

            return _store->app(text_model().less, { container, args[1], _store->integer(0, length_sort()) });

        case ModelOperation::t_concat:
            if (sequence == nullptr || args.size() != 2 || !_text.has_value() || _text->datatype != sequence->datatype) {
                refuse(fmt::format("'{}', which joins something other than two runs of bytes", node.decl->func_name()), &node);
            }

            return _store->app(_text->cat, { container, args[1] });

        case ModelOperation::t_none:
        case ModelOperation::t_new:
        case ModelOperation::t_copy:
        case ModelOperation::t_identity:
        case ModelOperation::t_push:
        case ModelOperation::t_pop:
        case ModelOperation::t_clear:
        case ModelOperation::t_append:
        case ModelOperation::t_reserve:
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

    return model_operation_writes(_models.operation_of(call->decl)) ? call : nullptr;
}

Proof::term_id_t AST::LawTranslator::effect(AST::FunctionCallExprNode &node, AST::LawTranslator::Bindings &env)
{
    const ModelOperation operation = _models.operation_of(node.decl);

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

        // read by `reserve`, as a statement: the program stops where there is no room
        case ModelOperation::t_reserve:
            refuse(fmt::format("'{}' anywhere but a statement of its own", node.decl->func_name()), &node);

        case ModelOperation::t_append:
            if (args.size() != 2 || !_text.has_value() || _text->datatype != sequence->datatype) {
                refuse(fmt::format("'{}', which appends something other than a run of bytes", node.decl->func_name()), &node);
            }

            changed = _store->app(_text->cat, { container, args[1] });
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
        case ModelOperation::t_equals:
        case ModelOperation::t_less:
        case ModelOperation::t_identity:
        case ModelOperation::t_concat:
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

Proof::term_id_t AST::LawTranslator::room_for(AST::FunctionCallExprNode &node, Proof::term_id_t count, const SequenceModel &model)
{
    const Sort length = length_sort();
    const ComplexType *owner = _models.modelled_owner(*node.decl);
    term_id_t room = _store->true_term();

    // text keeps a terminator past its bytes, so a block of the largest `usize` is never asked for
    if (owner != nullptr && _models.model_of(owner) == ContainerModel::t_text) {
        room = _store->op(Op::t_lt, Sort::boolean(), { count, _store->integer(length.mask(), length) });
        require(room, &node, "a reserve of more bytes than a block can hold");
        return room;
    }

    // a count whose bytes pass the largest `usize` saturates, and no allocator answers that
    uint64_t bytes = 0;

    if (model.element.is_bool()) {
        bytes = 1;
    }
    else if (model.element.is_int()) {
        bytes = model.element.bits / 8;
    }
    else {
        refuse(fmt::format("'{}' of elements whose size a law does not know", node.decl->func_name()), &node);
    }

    if (bytes > 1) {
        room = _store->op(Op::t_le, Sort::boolean(), { count, _store->integer(length.mask() / bytes, length) });
        require(room, &node, "a reserve of more elements than a block can hold");
    }

    return room;
}

Proof::term_id_t AST::LawTranslator::reserve(
    AST::FunctionCallExprNode &call,
    const AST::NodeReferenceList &list,
    size_t index,
    const AST::LawTranslator::Continuation *rest,
    AST::LawTranslator::Bindings env
)
{
    if (call.arguments.size() != 2 || call.decl->args.size() != 2 || _frames.empty()) {
        refuse(fmt::format("'{}', which makes room for something other than a count", call.decl->func_name()), &call);
    }

    const Sort sort = _store->at(value(call.arguments[0], env)).sort;
    const auto model = std::find_if(_sequences.begin(), _sequences.end(), [&](const SequenceModel &known) {
        return sort.is_data() && known.datatype == sort.datatype;
    });

    if (model == _sequences.end()) {
        refuse(fmt::format("'{}' over something that is not a sequence", call.decl->func_name()), &call);
    }

    const term_id_t count = arrive(value(call.arguments[1], env), call.decl->args[1]->type(), &call);
    const term_id_t room = room_for(call, count, *model);

    // the value is as it was, so only the rest is owed: it runs where there is room, and the program
    // stops where there is not
    if (room == _store->true_term()) {
        return sequence(list, index + 1, rest, env);
    }

    _path.push_back(room);
    const term_id_t after = sequence(list, index + 1, rest, env);
    _path.pop_back();

    return _store->ite(room, after, unreachable(_frames.back().result));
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

    if (_models.model_of(container_type.get_complex_type()) == ContainerModel::t_window) {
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

    for (const FixedModel &model : _fixed) {
        below(model.at, _store->integer(model.length, length_sort()));
        below(model.set, _store->integer(model.length, length_sort()));
    }

    return domains;
}

std::vector<AST::LawTranslator::SequenceShape> AST::LawTranslator::sequence_shapes() const
{
    std::vector<SequenceShape> shapes;

    for (const SequenceModel &model : _sequences) {
        SequenceShape shape {
            model.datatype, model.element, length_sort(), model.count, model.fits, model.at, model.set, model.mismatch, {}, {}, {}, {}
        };

        if (_text.has_value() && _text->datatype == model.datatype) {
            shape.take = _text->take;
            shape.drop = _text->drop;
            shape.cat = _text->cat;
            shape.less = _text->less;
        }

        shapes.push_back(shape);
    }

    return shapes;
}
