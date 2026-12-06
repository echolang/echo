#include "Proof/ProofContext.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Sort Sort;
    typedef Proof::Term Term;
    typedef Proof::TermKind TermKind;
    typedef Proof::term_id_t term_id_t;

};

int Proof::Context::OrderGraph::index_of(Proof::term_id_t term) const
{
    const auto found = std::find(nodes.begin(), nodes.end(), term);
    return found == nodes.end() ? -1 : static_cast<int>(found - nodes.begin());
}

Proof::Context::OrderGraph Proof::Context::order_graph(
    Proof::Sort sort,
    const std::vector<Proof::term_id_t> &extra
)
{
    OrderGraph graph;

    const auto node = [&](term_id_t term) {
        int index = graph.index_of(term);

        if (index < 0) {
            graph.nodes.push_back(term);
            index = static_cast<int>(graph.nodes.size() - 1);
        }

        return static_cast<size_t>(index);
    };

    struct Edge
    {
        size_t from;
        size_t to;
        Reach kind;
    };

    std::vector<Edge> edges;

    _in_order++;

    for (size_t i = 0; i < _order_facts.size(); i++) {
        const auto [fact, holds] = _order_facts[i];
        const Term shape = _store->at(fact);

        if (!(_store->at(shape.args[0]).sort == sort)) {
            continue;
        }

        const size_t left = node(normalize(shape.args[0]));
        const size_t right = node(normalize(shape.args[1]));
        const bool strict = shape.is_op(Op::t_lt);

        // `!(a < b)` is `b <= a`, `!(a <= b)` is `b < a`
        if (holds) {
            edges.push_back({ left, right, strict ? Reach::t_strict : Reach::t_weak });
        }
        else {
            edges.push_back({ right, left, strict ? Reach::t_weak : Reach::t_strict });
        }
    }

    // `a <= b` between two values known to differ is `a < b`
    std::vector<std::pair<size_t, size_t>> distinct;

    for (size_t i = 0; i < _distinct.size(); i++) {
        const auto [left, right] = _distinct[i];

        if (_store->at(left).sort == sort) {
            distinct.emplace_back(node(normalize(left)), node(normalize(right)));
        }
    }

    _in_order--;

    for (term_id_t term : extra) {
        node(term);
    }

    const term_id_t zero_term = _store->integer(0, sort);
    node(zero_term);

    // operands of a sum, quotient or remainder, so wrap-sound edges can name them
    for (size_t i = 0; i < graph.nodes.size(); i++) {
        const Term shape = _store->at(graph.nodes[i]);

        if (shape.args.size() != 2
            || (!shape.is_op(Op::t_add) && !shape.is_op(Op::t_div) && !shape.is_op(Op::t_rem)
                && !shape.is_op(Op::t_bit_and) && !shape.is_op(Op::t_bit_or))) {
            continue;
        }

        node(shape.args[0]);
        node(shape.args[1]);

        if (sort.is_signed && shape.is_op(Op::t_rem)) {
            node(_store->op(Op::t_neg, sort, { shape.args[1] }));
        }
    }

    // what an operation's own shape bounds it by
    for (size_t i = 0, known = graph.nodes.size(); i < known; i++) {
        const Term shape = _store->at(graph.nodes[i]);

        if (shape.kind != TermKind::t_op || shape.args.size() != 2 || !_store->is_constant(shape.args[1])) {
            continue;
        }

        const uint64_t constant = _store->at(shape.args[1]).value;

        if (shape.is_op(Op::t_rem) && sort.less(0, constant)) {
            edges.push_back({ i, node(shape.args[1]), Reach::t_strict });

            if (sort.is_signed) {
                edges.push_back({ node(_store->integer(~constant + 1, sort)), i, Reach::t_strict });
            }
        }
        else if (shape.is_op(Op::t_shr) && !sort.is_signed && constant > 0 && constant < sort.bits) {
            edges.push_back({ i, node(_store->integer(uint64_t(1) << (sort.bits - constant), sort)), Reach::t_strict });
        }
    }

    const uint64_t lowest = sort.is_signed ? (uint64_t(1) << (sort.bits - 1)) : 0;
    const uint64_t highest = sort.is_signed ? (sort.mask() >> 1) : sort.mask();
    const size_t bottom = node(_store->integer(lowest, sort));
    const size_t top = node(_store->integer(highest, sort));

    const size_t count = graph.nodes.size();
    graph.reach.assign(count * count, Reach::t_none);

    const auto raise = [&](size_t from, size_t to, Reach kind) {
        Reach &slot = graph.reach[from * count + to];
        slot = std::max(slot, kind);
    };

    for (const Edge &edge : edges) {
        raise(edge.from, edge.to, edge.kind);
    }

    for (size_t i = 0; i < count; i++) {
        raise(bottom, i, Reach::t_weak);
        raise(i, top, Reach::t_weak);

        for (size_t j = 0; j < count; j++) {
            const Term &left = _store->at(graph.nodes[i]);
            const Term &right = _store->at(graph.nodes[j]);

            if (left.kind == TermKind::t_int && right.kind == TermKind::t_int
                && sort.less(left.value, right.value)) {
                raise(i, j, Reach::t_strict);
            }
        }
    }

    const auto close = [&]() {
        for (size_t k = 0; k < count; k++) {
            for (size_t i = 0; i < count; i++) {
                if (graph.at(i, k) == Reach::t_none) {
                    continue;
                }

                for (size_t j = 0; j < count; j++) {
                    if (graph.at(k, j) != Reach::t_none) {
                        raise(i, j, std::max(graph.at(i, k), graph.at(k, j)));
                    }
                }
            }
        }
    };

    close();

    const size_t zero = static_cast<size_t>(graph.index_of(zero_term));

    const auto non_negative = [&](size_t index) {
        return graph.at(zero, index) != Reach::t_none;
    };
    const auto non_positive = [&](size_t index) {
        return graph.at(index, zero) != Reach::t_none;
    };
    const auto negative = [&](size_t index) {
        return graph.at(index, zero) == Reach::t_strict;
    };
    const auto positive = [&](size_t index) {
        return graph.at(zero, index) == Reach::t_strict;
    };

    // wrapping cannot take a non-positive value past a non-negative addend, so
    // `x + y < y` follows from `x < 0` and `0 <= y`. a step `x + 1 <= z` from
    // `x < z` is a different fact: the sum may wrap
    bool grew = false;

    for (size_t i = 0; i < count; i++) {
        const Term shape = _store->at(graph.nodes[i]);

        if (shape.kind != TermKind::t_op || shape.args.size() != 2) {
            continue;
        }

        const int left = graph.index_of(shape.args[0]);
        const int right = graph.index_of(shape.args[1]);

        if (left < 0 || right < 0) {
            continue;
        }

        const size_t a = static_cast<size_t>(left);
        const size_t b = static_cast<size_t>(right);

        if (shape.is_op(Op::t_add)) {
            if (non_negative(b)) {
                if (negative(a)) {
                    raise(i, b, Reach::t_strict);
                    grew = true;
                }
                else if (non_positive(a)) {
                    raise(i, b, Reach::t_weak);
                    grew = true;
                }
            }

            if (non_negative(a)) {
                if (negative(b)) {
                    raise(i, a, Reach::t_strict);
                    grew = true;
                }
                else if (non_positive(b)) {
                    raise(i, a, Reach::t_weak);
                    grew = true;
                }
            }
        }
        else if (shape.is_op(Op::t_rem) && positive(b)) {
            raise(i, b, Reach::t_strict);
            grew = true;

            if (sort.is_signed) {
                const int lower = graph.index_of(_store->op(Op::t_neg, sort, { shape.args[1] }));

                if (lower >= 0) {
                    raise(static_cast<size_t>(lower), i, Reach::t_strict);
                }
            }
        }
        else if (shape.is_op(Op::t_div) && positive(b) && non_negative(a)) {
            raise(zero, i, Reach::t_weak);
            raise(i, a, Reach::t_weak);
            grew = true;
        }
        else if (shape.is_op(Op::t_bit_and) && non_negative(a) && non_negative(b)) {
            // bits only turn off, so a non-negative `x & y` sits between 0 and each operand
            raise(zero, i, Reach::t_weak);
            raise(i, a, Reach::t_weak);
            raise(i, b, Reach::t_weak);
            grew = true;
        }
        else if (shape.is_op(Op::t_bit_or) && non_negative(a) && non_negative(b)) {
            raise(a, i, Reach::t_weak);
            raise(b, i, Reach::t_weak);
            grew = true;
        }
    }

    if (grew) {
        close();
    }

    for (bool sharpened = true; sharpened;) {
        sharpened = false;

        for (const auto &[left, right] : distinct) {
            for (const auto &[from, to] : { std::pair { left, right }, std::pair { right, left } }) {
                if (from != to && graph.at(from, to) == Reach::t_weak) {
                    raise(from, to, Reach::t_strict);
                    sharpened = true;
                }
            }
        }

        if (sharpened) {
            close();
        }
    }

    return graph;
}

bool Proof::Context::saturate_order()
{
    std::vector<Sort> sorts;

    for (const auto &[fact, holds] : _order_facts) {
        const Sort sort = _store->at(_store->at(fact).args[0]).sort;

        if (std::find(sorts.begin(), sorts.end(), sort) == sorts.end()) {
            sorts.push_back(sort);
        }
    }

    bool changed = false;

    for (const Sort &sort : sorts) {
        const OrderGraph graph = order_graph(sort, {});
        const size_t count = graph.nodes.size();

        for (size_t i = 0; i < count; i++) {
            if (graph.at(i, i) == Reach::t_strict) {
                _inconsistent = true;
                return true;
            }

            // `a <= b` and `b <= a` with nothing strict between them is `a == b`
            for (size_t j = i + 1; j < count; j++) {
                if (graph.at(i, j) == Reach::t_weak && graph.at(j, i) == Reach::t_weak
                    && normalize(graph.nodes[i]) != normalize(graph.nodes[j])) {
                    _facts.emplace_back(graph.nodes[i], graph.nodes[j]);
                    changed = true;
                }
            }
        }
    }

    return changed;
}
