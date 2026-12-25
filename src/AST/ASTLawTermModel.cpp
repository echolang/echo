#include "AST/ASTLawTerm.h"

#include "AST/ASTLawCarrier.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/ASTUnseenCode.h"
#include "AST/ASTValueType.h"
#include "AST/ConstantDataExprNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/VarDeclNode.h"

#include <fmt/core.h>

#include <algorithm>
#include <functional>

// a container is read through the model its type conforms to, never through its body: which call is
// which operation is AST::ContainerModels', and the differential pins each one to the compiled program

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Sort Sort;
    typedef Proof::term_id_t term_id_t;

    // the longest fixed array read as a value of one constructor per element
    constexpr uint64_t k_longest_fixed = 128;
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
    model.grow = _store->declare_function(fmt::format("grow<{}>", name), sequence);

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

    // one element appended below the top of the sort: a run has run out of memory long before the other arm
    {
        const term_id_t s = param("s", model.grow, sequence);
        const term_id_t x = param("x", model.grow, element);
        const term_id_t room = _store->op(Op::t_lt, Sort::boolean(), { count(s), _store->integer(length.mask(), length) });
        _store->define_function(model.grow, { s, x }, _store->ite(room, _store->ctor(model.datatype, 1, { s, x }), s));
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

// where `b` first stands in `s` from `i` on, and `s`'s length where it does not: the one function over text
// the kernel's sequence theory has no facts about, minted where one is read
Proof::function_id_t AST::LawTranslator::first_function()
{
    if (_first.has_value()) {
        return _first.value();
    }

    const SequenceModel &bytes = sequence_model(Sort::integer(8, false));
    const Sort sequence = Sort::data(bytes.datatype);
    const Sort length = length_sort();
    const Proof::function_id_t first = _store->declare_function(fmt::format("first<{}>", _store->spelling(sequence)), length);
    _first = first;

    const term_id_t s = _store->var(fmt::format("$s#{}", first), sequence);
    const term_id_t b = _store->var(fmt::format("$b#{}", first), bytes.element);
    const term_id_t i = _store->var(fmt::format("$i#{}", first), length);
    const term_id_t count = _store->app(bytes.count, { s });
    const term_id_t next = _store->app(first, { s, b, _store->op(Op::t_add, length, { i, _store->integer(1, length) }) });
    const term_id_t here = _store->ite(_store->eq(_store->app(bytes.at, { s, i }), b), i, next);
    _store->define_function(first, { s, b, i }, _store->ite(_store->op(Op::t_lt, Sort::boolean(), { i, count }), here, count), true);

    // that it ends, for the builder to show: what is left shrinks
    const term_id_t inside = _store->op(Op::t_le, Sort::boolean(), { _store->app(first, { s, b, i }), count });
    _loop_lemmas.push_back(LoopLemma { first, {}, inside, { _store->op(Op::t_sub, length, { count, i }) } });

    return first;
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

Proof::term_id_t AST::LawTranslator::fits_in_memory(Proof::term_id_t term, const AST::Node *at)
{
    // what the conditions below would pass over without a word
    std::string passed_over;
    std::set<std::pair<Proof::datatype_id_t, const char *>> seen;
    const std::function<void(const Sort &, const char *)> look = [&](const Sort &sort, const char *inside) {
        if (!sort.is_data() || !passed_over.empty()) {
            return;
        }

        if (_carriers.contains(sort.datatype)) {
            passed_over = "a type parameter's value, which may hold any sequence";
            return;
        }

        if (!seen.insert({ sort.datatype, inside }).second) {
            return;
        }

        const auto model = std::ranges::find(_sequences, sort.datatype, &SequenceModel::datatype);

        if (model != _sequences.end()) {
            if (inside != nullptr) {
                passed_over = fmt::format("a value holding a sequence in {}", inside);
                return;
            }

            look(model->element, "its elements");
            return;
        }

        const std::vector<Proof::Constructor> &constructors = _store->datatype(sort.datatype).constructors;
        const char *held_in = constructors.size() == 1 ? inside : "one of its cases";

        for (const Proof::Constructor &constructor : constructors) {
            for (const Sort &field : constructor.fields) {
                look(field, held_in);
            }
        }
    };

    look(_store->at(term).sort, nullptr);

    if (!passed_over.empty()) {
        refuse(fmt::format("'law::fits' of {}", passed_over), at);
    }

    term_id_t all = _store->true_term();

    for (const term_id_t holds : window_invariant(term, Held::t_in_memory)) {
        all = all == _store->true_term() ? holds : _store->op(Op::t_and, Sort::boolean(), { all, holds });
    }

    return owing(term, all);
}

std::vector<Proof::term_id_t> AST::LawTranslator::window_invariant(Proof::term_id_t window, Held held)
{
    const Sort sort = _store->at(window).sort;
    const Sort length = length_sort();

    // no allocation holds half the address space, so no sequence a program is handed is that long
    const auto below_half = [&](term_id_t sequence, const SequenceModel &model) {
        const term_id_t half = _store->integer(uint64_t(1) << (length.bits - 1), length);
        return _store->op(Op::t_lt, Sort::boolean(), { _store->app(model.count, { sequence }), half });
    };

    if (held == Held::t_nothing) {
        return {};
    }

    for (const SequenceModel &known : _sequences) {
        if (sort.is_data() && known.datatype == sort.datatype) {
            if (held == Held::t_fitting) {
                return { _store->app(known.fits, { window }) };
            }

            return { _store->app(known.fits, { window }), below_half(window, known) };
        }
    }

    for (const WindowModel &known : _windows) {
        if (!sort.is_data() || known.datatype != sort.datatype) {
            continue;
        }

        // the same two checks `sub` makes, so neither sum can wrap
        const SequenceModel &base_model = sequence_model(known.element);
        const term_id_t base_term = _store->proj(window, 0, 0);
        const term_id_t base = _store->app(base_model.count, { base_term });
        const term_id_t start = _store->proj(window, 0, 1);
        const term_id_t count = _store->proj(window, 0, 2);

        std::vector<term_id_t> holds = {
            _store->app(base_model.fits, { base_term }),
            _store->op(Op::t_le, Sort::boolean(), { start, base }),
            _store->op(Op::t_le, Sort::boolean(), { count, _store->op(Op::t_sub, length, { base, start }) }),
        };

        if (held != Held::t_fitting) {
            holds.push_back(below_half(base_term, base_model));
        }

        return holds;
    }

    // a cursor walks such a window, and never past its end
    for (const CursorModel &known : _cursors) {
        if (!sort.is_data() || known.datatype != sort.datatype) {
            continue;
        }

        const term_id_t walked = _store->proj(window, 0, 0);
        std::vector<term_id_t> holds = window_invariant(walked, held);
        holds.push_back(_store->op(Op::t_le, Sort::boolean(), { _store->proj(window, 0, 1), _store->proj(walked, 0, 2) }));

        return holds;
    }

    // a struct holds what each of its fields does
    std::vector<term_id_t> holds;

    if (sort.is_data() && _store->datatype(sort.datatype).constructors.size() == 1) {
        const size_t fields = _store->datatype(sort.datatype).constructors[0].fields.size();

        for (size_t k = 0; k < fields; k++) {
            for (const term_id_t held_by_field : window_invariant(_store->proj(window, 0, static_cast<uint32_t>(k)), held)) {
                holds.push_back(held_by_field);
            }
        }

        // and what it states of itself, which a value no round changes was made keeping. what a framework states
        // nobody here checked
        const auto owner = _owners.find(sort.datatype);

        if (held == Held::t_as_handed && owner != _owners.end() && !AST::is_unseen_type(*owner->second)) {
            for (FunctionDeclNode *invariant : type_invariants(*owner->second)) {
                const std::vector<term_id_t> kept = invariant_terms(*invariant, window, false);

                if (kept.empty()) {
                    continue;
                }

                holds.insert(holds.end(), kept.begin(), kept.end());

                if (_assumed != nullptr && _frames.empty()
                    && std::find(_assumed->begin(), _assumed->end(), owner->second) == _assumed->end()) {
                    _assumed->push_back(owner->second);
                }
            }
        }
    }

    return holds;
}

bool AST::LawTranslator::keeps_fits(Proof::term_id_t after, Proof::term_id_t before)
{
    if (after == before) {
        return true;
    }

    // a copy: a projection interned below may move the store's terms
    const Proof::Term term = _store->at(after);

    if (term.kind == Proof::TermKind::t_ite) {
        return keeps_fits(term.args[1], before) && keeps_fits(term.args[2], before);
    }

    // an integer or a bool holds no sequence, and a path that stops holds nothing
    if (!term.sort.is_data() || (term.kind == Proof::TermKind::t_app && _store->function(static_cast<Proof::function_id_t>(term.value)).stops)) {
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
            return keeps_fits(term.args[0], before);
        }

        const bool cut = _text.has_value() && known.datatype == _text->datatype
            && (term.value == _text->take || term.value == _text->drop);

        if (term.kind == Proof::TermKind::t_app && (term.value == known.set || term.value == known.grow || cut)) {
            return keeps_fits(term.args[0], before);
        }

        return false;
    }

    const Proof::Datatype &type = _store->datatype(term.sort.datatype);

    if (term.kind != Proof::TermKind::t_ctor || type.constructors.size() != 1) {
        return false;
    }

    for (size_t k = 0; k < term.args.size(); k++) {
        if (!keeps_fits(term.args[k], _store->proj(before, 0, static_cast<uint32_t>(k)))) {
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

        // halving the range at each test, so the one stop is past the end and a read is a few tests deep
        const std::function<term_id_t(uint64_t, uint64_t)> within = [&](uint64_t low, uint64_t high) {
            if (high - low == 1) {
                return _store->proj(a, 0, static_cast<uint32_t>(low));
            }

            const uint64_t middle = low + (high - low) / 2;
            const term_id_t below = _store->op(Op::t_lt, Sort::boolean(), { i, _store->integer(middle, index) });
            return _store->ite(below, within(low, middle), within(middle, high));
        };

        const term_id_t inside = _store->op(Op::t_lt, Sort::boolean(), { i, _store->integer(length, index) });
        const term_id_t found = length == 0 ? unreachable(element) : _store->ite(inside, within(0, length), unreachable(element));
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

        const term_id_t shifted = _store->op(Op::t_add, length, { _store->proj(walked, 0, 1), at });
        return guarded(
            _store->op(Op::t_lt, truth, { at, _store->proj(walked, 0, 2) }),
            _store->app(sequence_model(known.element).at, { _store->proj(walked, 0, 0), shifted }),
            &node,
            "an element read before the cursor reached one"
        );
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

            // an element read past the end has no value in either model already
            if (fixed != nullptr) {
                require(_store->op(Op::t_lt, truth, { index, count }), &node, "an index past the end");
                return _store->app(fixed->at, { container, index });
            }

            if (sequence != nullptr) {
                require(_store->op(Op::t_lt, truth, { index, count }), &node, "an index past the end");
                return _store->app(sequence->at, { container, index });
            }

            // the backing sequence reaches past the window: the window's own end is the bound
            const term_id_t shifted = _store->op(Op::t_add, length, { _store->proj(container, 0, 1), index });
            return guarded(
                _store->op(Op::t_lt, truth, { index, count }),
                _store->app(sequence_model(window->element).at, { _store->proj(container, 0, 0), shifted }),
                &node,
                "an index past the end"
            );
        }

        // the same storage, from further along and no further than it reached. text is a new run of bytes
        case ModelOperation::t_sub: {
            if (sequence != nullptr && args.size() == 3 && _text.has_value() && _text->datatype == sequence->datatype) {
                const term_id_t from = args[1];
                const term_id_t taken = args[2];
                // take and drop saturate, where the program stops: the bounds are the kernel's to show
                const term_id_t cut = _store->app(_text->take, { _store->app(_text->drop, { container, from }), taken });
                const term_id_t ends = _store->op(Op::t_le, truth, { taken, left_after(count, from) });
                return guarded(
                    _store->op(Op::t_le, truth, { from, count }),
                    guarded(ends, cut, &node, "a substring that ends past the end"),
                    &node,
                    "a substring that starts past the end"
                );
            }

            if (window == nullptr || args.size() != 3) {
                refuse(fmt::format("'{}', which is not a window into a window", node.decl->func_name()), &node);
            }

            const term_id_t from = args[1];
            const term_id_t taken = args[2];
            const term_id_t start = _store->op(Op::t_add, length, { _store->proj(container, 0, 1), from });
            const term_id_t built = _store->ctor(window->datatype, 0, { _store->proj(container, 0, 0), start, taken });
            const term_id_t ends = _store->op(Op::t_le, truth, { taken, left_after(count, from) });
            return guarded(
                _store->op(Op::t_le, truth, { from, count }),
                guarded(ends, built, &node, "a window that ends past the end"),
                &node,
                "a window that starts past the end"
            );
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

        case ModelOperation::t_first:
            if (sequence == nullptr || args.size() != 3 || _store->at(args[1]).sort != sequence->element
                || sequence->datatype != text_model().datatype) {
                refuse(fmt::format("'{}', which looks for something other than a byte in a run of bytes", node.decl->func_name()), &node);
            }

            return _store->app(first_function(), { container, args[1], args[2] });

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
        case ModelOperation::t_take:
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
    refuse_unstable_operation(*node.decl, &node);

    // an operator's own set is any module's to add to
    if (node.decl->template_ref != nullptr && is_over_law_carrier(*node.decl)) {
        refuse_unstable_call(*node.decl, &node);
    }

    if (node.arguments.empty()) {
        refuse(fmt::format("'{}', called with nothing to change", node.decl->func_name()), &node);
    }

    Arguments read_in = arguments_of(node, env);
    const std::vector<term_id_t> &args = read_in.values;

    if (!read_in.places[0].has_value()) {
        refuse(fmt::format("'{}', which changes something other than a local", node.decl->func_name()), &node);
    }

    // what the call was given its container through: the place it writes back to
    Place &place = *read_in.places[0];

    if (const std::optional<std::string> why = unwritable(*place.root)) {
        refuse(fmt::format("'{}', which changes its container, {}", node.decl->func_name(), *why), &node);
    }

    for (const term_id_t argument : args) {
        static_cast<void>(made_here(argument, &node));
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

        write(place, _store->ctor(known->datatype, 0, { walked, next }), env, &node, true);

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

            changed = _store->app(sequence->grow, { container, args[1] });
            break;

        case ModelOperation::t_pop: {
            const term_id_t count = _store->app(sequence->count, { container });
            require(_store->op(Op::t_lt, Sort::boolean(), { _store->integer(0, length_sort()), count }), &node, "a pop from an empty sequence");

            changed = _store->proj(container, 1, 0);
            answer = _store->proj(container, 1, 1);
            break;
        }

        case ModelOperation::t_clear:
            changed = owing(container, _store->ctor(sequence->datatype, 0, {}));
            break;

        case ModelOperation::t_take:
            changed = _store->ctor(sequence->datatype, 0, {});
            answer = container;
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
        case ModelOperation::t_first:
        case ModelOperation::t_identity:
        case ModelOperation::t_concat:
            refuse(fmt::format("'{}', which does not change its container", node.decl->func_name()), &node);
    }

    write(place, made_here(changed, &node), env, &node, true);

    return made_here(answer, &node);
}

bool AST::LawTranslator::constant_fill(AST::FunctionCallExprNode &node, AST::LawTranslator::Bindings &env)
{
    // the expansion's one shape: the array, the table, its length
    if (node.decl == nullptr || node.arguments.size() != 3 || node.decl->args.size() != 3
        || node.arguments[1]->get_node_type() != NodeType::n_expr_constant_data) {
        return false;
    }

    refuse_unstable_operation(*node.decl, &node);

    const auto &data = static_cast<const ConstantDataExprNode &>(*node.arguments[1]);
    ExprNode *filled = node.arguments[0];

    while (filled->get_node_type() == NodeType::n_expr_addrof) {
        filled = static_cast<AddrOfExprNode *>(filled)->operand;
    }

    Place place = resolve(filled, env, &node);
    const term_id_t container = read(place, env, &node);
    const Sort sort = _store->at(container).sort;

    const auto sequence = std::find_if(_sequences.begin(), _sequences.end(), [&](const SequenceModel &known) {
        return sort.is_data() && known.datatype == sort.datatype;
    });

    if (sequence == _sequences.end() || !sequence->element.is_int()) {
        refuse("a table of constants filled into something that is not a sequence of integers", &node);
    }

    term_id_t changed = container;

    for (uint64_t bits : data.bits) {
        changed = _store->app(sequence->grow, { changed, _store->integer(bits, sequence->element) });
    }

    write(place, changed, env, &node, true);

    return true;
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

    refuse_unstable_operation(*call.decl, &call);

    const Arguments read_in = arguments_of(call, env);
    const term_id_t container = read_in.values[0];
    const Sort sort = _store->at(container).sort;
    const auto model = std::find_if(_sequences.begin(), _sequences.end(), [&](const SequenceModel &known) {
        return sort.is_data() && known.datatype == sort.datatype;
    });

    if (model == _sequences.end()) {
        refuse(fmt::format("'{}' over something that is not a sequence", call.decl->func_name()), &call);
    }

    // the count is owed a value, room is not: a reserve with none has run out of memory
    const term_id_t count = read_in.values[1];

    return owing_values({ container, count }, [&]() { return sequence(list, index + 1, rest, env); });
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
            model.datatype, model.element, length_sort(), model.count, model.fits, model.at, model.set, model.mismatch, model.grow,
            {}, {}, {}, {}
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
