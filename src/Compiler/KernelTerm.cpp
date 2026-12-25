#include "Compiler/KernelTerm.h"

#include <fmt/format.h>

#include <cctype>
#include <cstdint>

namespace
{
    typedef Proof::term_id_t term_id_t;
    typedef Proof::Op Op;

    // one parsed piece of the kernel's text: an atom, or a list of pieces
    struct Piece
    {
        std::string atom;
        std::vector<Piece> list;
        bool is_list = false;
    };

    // the s-expression at `at`, advancing past it. none on text that does not close
    std::optional<Piece> parse(const std::string &text, size_t &at)
    {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) {
            at++;
        }

        if (at >= text.size()) {
            return std::nullopt;
        }

        Piece piece;

        if (text[at] == '(') {
            piece.is_list = true;
            at++;

            for (;;) {
                while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) {
                    at++;
                }

                if (at >= text.size()) {
                    return std::nullopt;
                }

                if (text[at] == ')') {
                    at++;
                    return piece;
                }

                std::optional<Piece> inner = parse(text, at);

                if (!inner.has_value()) {
                    return std::nullopt;
                }

                piece.list.push_back(std::move(*inner));
            }
        }

        if (text[at] == ')') {
            return std::nullopt;
        }

        while (at < text.size() && text[at] != '(' && text[at] != ')' && !std::isspace(static_cast<unsigned char>(text[at]))) {
            piece.atom += text[at++];
        }

        return piece;
    }

    std::optional<uint64_t> number(const Piece &piece)
    {
        if (piece.is_list || piece.atom.empty()) {
            return std::nullopt;
        }

        uint64_t value = 0;

        for (char c : piece.atom) {
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                return std::nullopt;
            }

            value = value * 10 + static_cast<uint64_t>(c - '0');
        }

        return value;
    }

    std::optional<Op> operator_of(const std::string &name)
    {
        static const std::pair<const char *, Op> table[] = {
            { "add", Op::t_add }, { "sub", Op::t_sub }, { "mul", Op::t_mul }, { "neg", Op::t_neg },
            { "and", Op::t_bit_and }, { "or", Op::t_bit_or }, { "xor", Op::t_bit_xor }, { "not", Op::t_bit_not },
            { "div", Op::t_div }, { "rem", Op::t_rem }, { "shl", Op::t_shl }, { "shr", Op::t_shr },
            { "cast", Op::t_cast }, { "eq", Op::t_eq }, { "lt", Op::t_lt }, { "le", Op::t_le },
            { "lnot", Op::t_not },
        };

        for (const auto &[spelled, op] : table) {
            if (name == spelled) {
                return op;
            }
        }

        return std::nullopt;
    }

    // reads one piece into the store, by the statement's numbering
    class Reader
    {
    public:
        Reader(Proof::TermStore &store, const Compiler::KernelStatement::Rendered &rendered, const std::vector<term_id_t> &params)
            : _store(store), _rendered(rendered), _params(params)
        {
        }

        std::optional<Proof::Sort> sort(const Piece &piece) const
        {
            if (!piece.is_list) {
                return piece.atom == "b" ? std::optional<Proof::Sort>(Proof::Sort::boolean()) : std::nullopt;
            }

            if (piece.list.size() == 3 && piece.list[0].atom == "i") {
                const std::optional<uint64_t> bits = number(piece.list[1]);

                if (!bits.has_value()) {
                    return std::nullopt;
                }

                return Proof::Sort::integer(static_cast<uint8_t>(*bits), piece.list[2].atom == "s");
            }

            if (piece.list.size() == 2 && piece.list[0].atom == "d") {
                const std::optional<uint64_t> index = number(piece.list[1]);

                if (!index.has_value() || *index >= _rendered.datatype_ids.size()) {
                    return std::nullopt;
                }

                return Proof::Sort::data(_rendered.datatype_ids[*index]);
            }

            return std::nullopt;
        }

        std::optional<term_id_t> term(const Piece &piece)
        {
            if (!piece.is_list) {
                if (piece.atom == "true" || piece.atom == "false") {
                    return _store.boolean(piece.atom == "true");
                }

                return std::nullopt;
            }

            if (piece.list.empty() || piece.list[0].is_list) {
                return std::nullopt;
            }

            const std::string &head = piece.list[0].atom;
            const std::vector<Piece> &parts = piece.list;

            if (head == "v" && parts.size() == 3) {
                const std::optional<uint64_t> index = number(parts[1]);
                const std::optional<Proof::Sort> type = sort(parts[2]);

                if (!index.has_value() || !type.has_value()) {
                    return std::nullopt;
                }

                if (*index < _params.size()) {
                    return _params[*index];
                }

                return _store.var(fmt::format("x{}", *index), *type);
            }

            if (head == "n" && parts.size() == 3) {
                const std::optional<Proof::Sort> type = sort(parts[1]);
                const std::optional<uint64_t> value = number(parts[2]);

                if (!type.has_value() || !value.has_value()) {
                    return std::nullopt;
                }

                return _store.integer(*value, *type);
            }

            if (head == "c" && parts.size() >= 3) {
                const std::optional<uint64_t> datatype = number(parts[1]);
                const std::optional<uint64_t> index = number(parts[2]);

                if (!datatype.has_value() || !index.has_value() || *datatype >= _rendered.datatype_ids.size()) {
                    return std::nullopt;
                }

                std::optional<std::vector<term_id_t>> args = terms(parts, 3);

                if (!args.has_value()) {
                    return std::nullopt;
                }

                return _store.ctor(_rendered.datatype_ids[*datatype], static_cast<uint32_t>(*index), std::move(*args));
            }

            if (head == "a" && parts.size() >= 3) {
                const std::optional<uint64_t> function = number(parts[1]);

                if (!function.has_value() || *function >= _rendered.function_ids.size()) {
                    return std::nullopt;
                }

                std::optional<std::vector<term_id_t>> args = terms(parts, 3);

                if (!args.has_value()) {
                    return std::nullopt;
                }

                return _store.app(_rendered.function_ids[*function], std::move(*args));
            }

            if (head == "if" && parts.size() == 4) {
                std::optional<term_id_t> condition = term(parts[1]);
                std::optional<term_id_t> then_term = term(parts[2]);
                std::optional<term_id_t> else_term = term(parts[3]);

                if (!condition.has_value() || !then_term.has_value() || !else_term.has_value()) {
                    return std::nullopt;
                }

                // how the statement writes `&&` and `||`, read back as them
                if (*else_term == _store.false_term()) {
                    return _store.op(Op::t_and, Proof::Sort::boolean(), { *condition, *then_term });
                }

                if (*then_term == _store.true_term()) {
                    return _store.op(Op::t_or, Proof::Sort::boolean(), { *condition, *else_term });
                }

                return _store.ite(*condition, *then_term, *else_term);
            }

            if ((head == "u" && parts.size() == 5) || (head == "o" && parts.size() == 6)) {
                const std::optional<Op> op = operator_of(parts[1].atom);
                const std::optional<Proof::Sort> type = sort(parts[2]);
                std::optional<std::vector<term_id_t>> args = terms(parts, 4);

                if (!op.has_value() || !type.has_value() || !args.has_value()) {
                    return std::nullopt;
                }

                return _store.op(*op, *type, std::move(*args));
            }

            // a match whose one arm with a value reads a field of its constructor is that field's read
            if (head == "m" && parts.size() >= 4) {
                std::optional<term_id_t> subject = term(parts[2]);

                if (!subject.has_value()) {
                    return std::nullopt;
                }

                std::optional<std::pair<uint32_t, uint32_t>> read;

                for (size_t arm = 3; arm < parts.size(); arm++) {
                    const Piece &body = parts[arm];

                    if (body.is_list && !body.list.empty() && body.list[0].atom == "stop") {
                        continue;
                    }

                    const bool field = body.is_list && body.list.size() == 4 && body.list[0].atom == "f"
                        && number(body.list[1]) == std::optional<uint64_t>(0);

                    if (!field || read.has_value()) {
                        return std::nullopt;
                    }

                    const std::optional<uint64_t> index = number(body.list[2]);

                    if (!index.has_value()) {
                        return std::nullopt;
                    }

                    read = std::make_pair(static_cast<uint32_t>(arm - 3), static_cast<uint32_t>(*index));
                }

                if (!read.has_value()) {
                    return std::nullopt;
                }

                return _store.proj(*subject, read->first, read->second);
            }

            return std::nullopt;
        }

    private:
        std::optional<std::vector<term_id_t>> terms(const std::vector<Piece> &parts, size_t from)
        {
            std::vector<term_id_t> out;

            for (size_t i = from; i < parts.size(); i++) {
                std::optional<term_id_t> part = term(parts[i]);

                if (!part.has_value()) {
                    return std::nullopt;
                }

                out.push_back(*part);
            }

            return out;
        }

        Proof::TermStore &_store;
        const Compiler::KernelStatement::Rendered &_rendered;
        const std::vector<term_id_t> &_params;
    };
}

std::optional<std::string> Compiler::kernel_atom_text(
    Proof::TermStore &store,
    const std::string &wire,
    const KernelStatement::Rendered &rendered,
    const std::vector<Proof::term_id_t> &params
)
{
    size_t at = 0;
    std::optional<Piece> piece = parse(wire, at);

    if (!piece.has_value() || !piece->is_list || piece->list.empty()) {
        return std::nullopt;
    }

    Reader reader(store, rendered, params);
    const std::vector<Piece> &parts = piece->list;

    if (parts[0].atom == "defined" && parts.size() == 2) {
        const std::optional<term_id_t> term = reader.term(parts[1]);
        return term.has_value() ? std::optional<std::string>(fmt::format("{} has a value", store.render(*term))) : std::nullopt;
    }

    if (parts[0].atom != "same" || parts.size() != 3) {
        return std::nullopt;
    }

    const std::optional<term_id_t> left = reader.term(parts[1]);
    const std::optional<term_id_t> right = reader.term(parts[2]);

    if (!left.has_value() || !right.has_value()) {
        return std::nullopt;
    }

    if (*right == store.true_term()) {
        // `t == t` is how the kernel asks that t has a value
        const Proof::Term &claim = store.at(*left);

        if (claim.kind == Proof::TermKind::t_op && static_cast<Proof::Op>(claim.value) == Proof::Op::t_eq
            && claim.args.size() == 2 && claim.args[0] == claim.args[1]) {
            return fmt::format("{} has a value", store.render(claim.args[0]));
        }

        return store.render(*left);
    }

    if (*right == store.false_term()) {
        return store.render(store.negate(*left));
    }

    return store.render(store.eq(*left, *right));
}
