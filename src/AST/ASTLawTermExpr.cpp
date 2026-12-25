#include "AST/ASTLawTerm.h"

#include "AST/ASTLaw.h"
#include "AST/ASTLawCarrier.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTConstFold.h"
#include "AST/ASTEnumMap.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/OperatorNode.h"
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
};

Proof::term_id_t AST::LawTranslator::call(AST::FunctionCallExprNode &node, AST::LawTranslator::Bindings &env)
{
    FunctionDeclNode *decl = node.decl;

    // only the call `law::defined` asks of: what its arguments make stays read as ever
    const bool answer_only = std::exchange(_answer_only, false);

    if (decl == nullptr) {
        refuse("a call that names no function", &node);
    }

    if (AST::builtin_kind_of(decl) == BuiltinKind::t_law_defined && node.arguments.size() == 1) {
        return defined_of(node, env);
    }

    const ModelOperation operation = _models.operation_of(decl);

    if (operation == ModelOperation::t_none) {
        refuse_unmodelled(*decl, &node);
    }
    else {
        refuse_unstable_operation(*decl, &node);
    }

    // over a law's carrier, a call reads the same for every type only where nothing else could be chosen
    if (decl->template_ref != nullptr && AST::is_over_law_carrier(*decl)) {
        refuse_unstable_call(*decl, &node);
    }

    // a container changed in place, where the expression is read whatever happens: a loop's condition
    if (model_operation_writes(operation)) {
        return effect(node, env);
    }

    Arguments read_in = arguments_of(node, env);
    std::vector<term_id_t> &args = read_in.values;

    if (operation != ModelOperation::t_none) {
        // an operation may answer without its container: a fixed array's count
        const std::vector<term_id_t> evaluated = args;
        return made_here(owing_all(evaluated, model_call(node, operation, args)), &node);
    }

    const ValueType returned = decl->get_return_type();

    if (const std::optional<term_id_t> asked = carrier_query(*decl, &node)) {
        return *asked;
    }

    if (AST::builtin_kind_of(decl) == BuiltinKind::t_law_fits && args.size() == 1) {
        return fits_in_memory(args[0], &node);
    }

    if (AST::builtin_kind_of(decl) == BuiltinKind::t_law_same
        && args.size() == 2 && _store->at(args[0]).sort == _store->at(args[1]).sort) {
        return _store->eq(args[0], args[1]);
    }

    const PassedOver passed = passed_over(*decl);

    if (passed == PassedOver::t_copy && args.size() == 1) {
        return args[0];
    }

    // the integer `value()` is the discriminant of each case: its body is `$this->__tag`, and a member of
    // an enum is refused
    if (passed == PassedOver::t_discriminant && args.size() == 1) {
        ComplexType *owner = AST::value_type_of(decl->args[0]->type()).get_complex_type();

        if (owner->enum_backing.has_value() && owner->enum_backing->is_integer_type()) {
            const Proof::datatype_id_t datatype = datatype_of(owner, &node);
            const Sort backing = sort_of(*owner->enum_backing, &node);
            std::vector<term_id_t> arms;

            for (const ComplexType::EnumCase &entry : owner->enum_cases()) {
                arms.push_back(_store->integer(static_cast<uint64_t>(entry.discriminant), backing));
            }

            if (arms.size() != _store->datatype(datatype).constructors.size()) {
                refuse(fmt::format("'{}', whose cases and constructors disagree", owner->name.value_or("<anonymous>")), &node);
            }

            return _store->match(args[0], std::move(arms), backing);
        }
    }

    if (passed == PassedOver::t_case) {
        const ComplexType *owner = returned.get_complex_type();

        if (const ComplexType::EnumCase *entry = owner->find_enum_case(decl->func_name())) {
            const Proof::datatype_id_t datatype = datatype_of(returned.get_complex_type(), &node);

            if (args.size() != entry->payload_field_count) {
                refuse(fmt::format("the case '{}', built from something other than its fields", entry->name), &node);
            }

            return _store->ctor(datatype, static_cast<uint32_t>(entry->ordinal), std::move(args));
        }
    }

    // a closed enum's `from` is the case whose discriminant it was given, or none. its body is a table
    if (passed == PassedOver::t_from && args.size() == 1 && returned.is_wrapped_optional()) {
        ComplexType *owner = returned.optional_payload().get_complex_type();
        const Proof::datatype_id_t optional = sort_of(returned, &node).datatype;
        const Proof::datatype_id_t datatype = datatype_of(owner, &node);
        const Sort backing = _store->at(args[0]).sort;
        term_id_t found = _store->ctor(optional, 0, {});

        const std::vector<ComplexType::EnumCase> &cases = owner->enum_cases();

        for (auto entry = cases.rbegin(); entry != cases.rend(); ++entry) {
            if (entry->payload_field_count != 0 || !backing.is_int()) {
                refuse(fmt::format("'{}::from', over a case that is not a plain value", owner->name.value_or("<anonymous>")), &node);
            }

            const term_id_t is_this = _store->eq(args[0], _store->integer(static_cast<uint64_t>(entry->discriminant), backing));
            const term_id_t built = _store->ctor(optional, 1, { _store->ctor(datatype, static_cast<uint32_t>(entry->ordinal), {}) });
            found = _store->ite(is_this, built, found);
        }

        return owing_all(args, found);
    }

    if (passed == PassedOver::t_memberwise) {
        return memberwise(*decl, args, &node);
    }

    const Proof::function_id_t id = function_of(decl, &node);

    if (!_frames.empty() && _frames.back().decl == decl && _frames.back().loop == nullptr) {
        _frames.back().self_calls.push_back(args);
        _frames.back().self_paths.push_back(path_term());
    }
    else if (const auto owed = _conditions.find(decl); owed != _conditions.end()) {
        // what keeps the callee defined, over these arguments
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

    const term_id_t applied = made_here(_store->app(id, std::move(args)), &node);

    // what it writes through comes back beside its answer, into the places it was lent
    return _borrows.written_params(*decl).empty() || answer_only ? applied : write_back(node, applied, read_in.places, env);
}

Proof::term_id_t AST::LawTranslator::defined_of(AST::FunctionCallExprNode &node, AST::LawTranslator::Bindings &env)
{
    ExprNode *asked = node.arguments[0];
    FunctionCallExprNode *inner = AST::law_defined_operand(node);

    // asked of and never run: what it would write, it writes to a state of its own
    Bindings asked_in = env;

    // a carrier's answer its constraint says is answered only somewhere: the predicate for where
    if (inner != nullptr && inner->decl != nullptr && inner->decl->answers_for_carrier) {
        function_of(inner->decl, inner);

        if (const auto domain = _domains.find(inner->decl); domain != _domains.end()) {
            return _store->app(domain->second, arguments_of(*inner, asked_in).values);
        }
    }

    // anywhere else it has a value exactly where it equals itself, a call read for what it makes
    term_id_t made = Proof::k_no_term;

    if (inner != nullptr) {
        _answer_only = true;
        made = call(*inner, asked_in);
        _answer_only = false;
    }
    else {
        made = value(asked, asked_in);
    }

    return _store->eq(made, made);
}

Proof::term_id_t AST::LawTranslator::match(AST::MatchExprNode &node, AST::LawTranslator::Bindings &env)
{
    if (node.subject == nullptr || node.subject->init_expr == nullptr) {
        refuse("a match with no subject", &node);
    }

    const term_id_t subject = value(node.subject->init_expr, env);
    const Sort subject_sort = _store->at(subject).sort;

    if (!subject_sort.is_data()) {
        refuse("a match over something that is not an enum", &node);
    }

    const size_t cases = _store->datatype(subject_sort.datatype).constructors.size();
    std::vector<term_id_t> arms(cases, Proof::k_no_term);

    const auto read_arm = [&](const MatchExprNode::Arm &arm, size_t ordinal) {
        if (arm.value == nullptr) {
            refuse("a match arm that is a block, which can only be there for an effect", &node);
        }

        Bindings inner = env;
        inner[node.subject] = subject;

        // a binding is the field it names, never the borrow the tree seats it with
        for (size_t i = 0; i < arm.bindings.size(); i++) {
            inner[arm.bindings[i]] = _store->proj(subject, static_cast<uint32_t>(ordinal), static_cast<uint32_t>(i));
        }

        // the arm is read only where the subject is its case
        std::vector<term_id_t> chosen(cases, _store->false_term());
        chosen[ordinal] = _store->true_term();

        const term_id_t is_case = _store->match(subject, std::move(chosen), Sort::boolean());

        // an arm that stops the program is one the law has to show is never taken
        ExprNode *written = AST::strip_implicit_casts(arm.value);
        const std::optional<BuiltinKind> stops = written->get_node_type() == NodeType::n_expr_call
            ? builtin_kind_of(static_cast<FunctionCallExprNode *>(written)->decl)
            : std::nullopt;

        if (stops.has_value() && builtin_never_returns(*stops)) {
            _path.push_back(is_case);
            const term_id_t stopped = stop(static_cast<FunctionCallExprNode &>(*written), inner, sort_of(node.result_type(), &node));
            _path.pop_back();
            return stopped;
        }

        return where_run(is_case, [&]() { return arrive(value(arm.value, inner), node.result_type(), &node); });
    };

    for (const MatchExprNode::Arm &arm : node.arms) {
        if (!arm.is_else() && arm.case_ordinal.has_value() && *arm.case_ordinal < cases) {
            arms[*arm.case_ordinal] = read_arm(arm, *arm.case_ordinal);
        }
    }

    for (const MatchExprNode::Arm &arm : node.arms) {
        if (!arm.is_else()) {
            continue;
        }

        for (size_t ordinal = 0; ordinal < cases; ordinal++) {
            if (arms[ordinal] == Proof::k_no_term) {
                arms[ordinal] = read_arm(arm, ordinal);
            }
        }
    }

    if (std::find(arms.begin(), arms.end(), Proof::k_no_term) != arms.end()) {
        refuse("a match that does not cover every case", &node);
    }

    return _store->match(subject, std::move(arms), sort_of(node.result_type(), &node));
}

Proof::term_id_t AST::LawTranslator::value(AST::ExprNode *expr, AST::LawTranslator::Bindings &env)
{
    if (expr == nullptr) {
        refuse("an expression that is missing", nullptr);
    }

    switch (expr->get_node_type()) {
        case NodeType::n_literal_int:
        case NodeType::n_literal_bool: {
            const ConstFoldResult folded = AST::const_fold(expr);

            if (!folded.is_folded()) {
                refuse("a literal with no settled value", expr);
            }

            const Sort sort = sort_of(folded.type, expr);
            return sort.is_bool() ? _store->boolean(folded.bits != 0) : _store->integer(folded.bits, sort);
        }

        case NodeType::n_varref: {
            auto &read = static_cast<VarRefNode &>(*expr);

            if (!read.is_var()) {
                refuse("a name that is not a local or a parameter", expr);
            }

            const auto bound = env.find(&read.get_var().decl());

            if (bound == env.end()) {
                refuse(fmt::format("'{}', which is not a local or a parameter of this function", read.get_var().decl().name_full()), expr);
            }

            return bound->second;
        }

        case NodeType::n_member_access: {
            auto &access = static_cast<MemberAccessNode &>(*expr);
            const NodeReference &base = access.get_base_node();

            if (!base.is_expression_node()) {
                refuse("a member of something that is not a value", expr);
            }

            auto *base_expr = static_cast<ExprNode *>(base.node());
            const ValueType base_type = AST::value_type_of(base_expr->result_type());

            // a `T?`'s two slots: whether it holds a value, and the value, which only its second case has
            if (base_type.is_wrapped_optional()) {
                const term_id_t subject = value(base_expr, env);
                const std::string member = access.get_member_name().value();

                if (member == AST::k_optional_has_name) {
                    return _store->match(subject, { _store->false_term(), _store->true_term() }, Sort::boolean());
                }

                if (member == AST::k_optional_value_name) {
                    return _store->proj(subject, 1, 0);
                }

                refuse("a member that is not a field", expr);
            }

            if (!base_type.is_struct()) {
                refuse(fmt::format("a member of '{}', which is not a struct", base_type.get_type_desciption()), expr);
            }

            if (_models.model_of(base_type.get_complex_type()) != ContainerModel::t_none) {
                // a view's length is a field the string layout names, and it is the count of its bytes
                if (_models.is_length_field(base_type.get_complex_type(), access.get_member_name().value())) {
                    const term_id_t bytes = value(base_expr, env);
                    return _store->app(sequence_model(Sort::integer(8, false)).count, { bytes });
                }

                refuse(fmt::format("a field of '{}', which a law reads only through its operations", base_type.get_type_desciption()), expr);
            }

            const term_id_t subject = value(base_expr, env);
            const auto *property = base_type.get_complex_type()->find_property(access.get_member_name().value());

            if (property == nullptr || !_store->at(subject).sort.is_data()) {
                refuse("a member that is not a field", expr);
            }

            return _store->proj(subject, 0, static_cast<uint32_t>(property->index));
        }

        // a value has no address, so the steps that take or follow one read straight through
        case NodeType::n_expr_deref:
            return value(static_cast<DerefExprNode &>(*expr).operand, env);

        case NodeType::n_expr_addrof:
            return value(static_cast<AddrOfExprNode &>(*expr).operand, env);

        case NodeType::n_expr_peel:
            return value(static_cast<PointerValueNode &>(*expr).operand, env);

        case NodeType::n_expr_move:
            return value(static_cast<MoveExprNode &>(*expr).operand, env);

        case NodeType::n_type_cast: {
            auto &cast = static_cast<TypeCastNode &>(*expr);
            const ValueType source = cast.expr->result_type();

            // the same bytes under another type, which is no conversion of the value there
            if (source.is_pointer() && cast.cast_to.is_pointer()
                && ValueType::make_mutable(source.pointee()) != ValueType::make_mutable(cast.cast_to.pointee())) {
                refuse(fmt::format("a '{}' read as a '{}'", source.get_type_desciption(), cast.cast_to.get_type_desciption()), expr);
            }

            const term_id_t operand = value(cast.expr, env);
            const Sort from = _store->at(operand).sort;
            const Sort to = sort_of(cast.cast_to, expr);

            if (from == to) {
                return operand;
            }

            // into a `T?`: the value, as its second case
            if (cast.cast_to.is_wrapped_optional()) {
                return arrive(operand, cast.cast_to, expr);
            }

            if (!to.is_int() || from.is_data()) {
                refuse(fmt::format("a cast to '{}'", cast.cast_to.get_type_desciption()), expr);
            }

            return _store->op(Op::t_cast, to, { operand });
        }

        case NodeType::n_expr_unary: {
            auto &unary = static_cast<UnaryExprNode &>(*expr);
            const term_id_t operand = value(unary.expr, env);
            const Sort sort = _store->at(operand).sort;
            const std::string symbol = unary.token_operator.value();

            if (symbol == "!" && sort.is_bool()) {
                return _store->negate(operand);
            }

            if (symbol == "-" && sort.is_int()) {
                return _store->op(Op::t_neg, sort, { operand });
            }

            if (symbol == "~" && sort.is_int()) {
                return _store->op(Op::t_bit_not, sort, { operand });
            }

            refuse(fmt::format("the operator '{}' here", symbol), expr);
        }

        case NodeType::n_expr_binary: {
            auto &binary = static_cast<BinaryExprNode &>(*expr);
            const Token::Type kind = binary.op_node->op->type;
            const term_id_t left = value(binary.lhs, env);

            // the right operand is read only where the left one did not already answer
            const bool skips = AST::binary_skips_rhs(kind);

            const auto rhs = [&]() { return value(binary.rhs, env); };

            term_id_t right = skips
                ? where_run(kind == Token::Type::t_logical_and ? left : _store->negate(left), rhs)
                : rhs();

            const Sort sort = _store->at(left).sort;
            const std::string symbol = binary.op_node->token_literal.value();
            const Sort truth = Sort::boolean();

            // a count is not a second value: codegen brings it to the shifted type, and stops for a count
            // out of range before it does
            const bool shifts = kind == Token::Type::t_op_shl || kind == Token::Type::t_op_shr;

            if (shifts && sort.is_int() && _store->at(right).sort.is_int()) {
                const Op op = kind == Token::Type::t_op_shl ? Op::t_shl : Op::t_shr;
                const Sort count = _store->at(right).sort;
                const term_id_t brought = count == sort ? right : _store->op(Op::t_cast, sort, { right });
                const term_id_t shifted = _store->op(op, sort, { left, brought });

                // a wider one may lose the very bits that made it out of range
                if (count.bits > sort.bits) {
                    return guarded(shift_in_range(right, sort), shifted, expr, k_shift_too_far);
                }

                require_defined(op, left, right, expr);
                return made_here(shifted, expr);
            }

            if (!(sort == _store->at(right).sort)) {
                refuse(fmt::format("the operator '{}' over two different types", symbol), expr);
            }

            // a `T?` compares with a written `null` only, and that is a test of whether it holds a value
            if (AST::value_type_of(binary.lhs->result_type()).is_wrapped_optional()) {
                const bool left_null = binary.lhs->get_node_type() == NodeType::n_null;

                if ((!left_null && binary.rhs->get_node_type() != NodeType::n_null) || (symbol != "==" && symbol != "!=")) {
                    refuse(fmt::format("the operator '{}' between two values that may be absent", symbol), expr);
                }

                const term_id_t present = _store->match(
                    left_null ? right : left,
                    { _store->false_term(), _store->true_term() },
                    truth
                );

                return symbol == "!=" ? present : _store->negate(present);
            }

            if (sort.is_int()) {
                if (symbol == "+") { return _store->op(Op::t_add, sort, { left, right }); }
                if (symbol == "-") { return _store->op(Op::t_sub, sort, { left, right }); }
                if (symbol == "*") { return _store->op(Op::t_mul, sort, { left, right }); }
                if (symbol == "&") { return _store->op(Op::t_bit_and, sort, { left, right }); }
                if (symbol == "|") { return _store->op(Op::t_bit_or, sort, { left, right }); }
                if (symbol == "^") { return _store->op(Op::t_bit_xor, sort, { left, right }); }

                if (symbol == "/" || symbol == "%") {
                    const Op op = symbol == "/" ? Op::t_div : Op::t_rem;
                    require_defined(op, left, right, expr);
                    return made_here(_store->op(op, sort, { left, right }), expr);
                }

                if (symbol == "<") { return _store->op(Op::t_lt, truth, { left, right }); }
                if (symbol == "<=") { return _store->op(Op::t_le, truth, { left, right }); }
                if (symbol == ">") { return _store->op(Op::t_lt, truth, { right, left }); }
                if (symbol == ">=") { return _store->op(Op::t_le, truth, { right, left }); }
            }

            if (sort.is_bool()) {
                if (symbol == "&&") { return _store->op(Op::t_and, truth, { left, right }); }
                if (symbol == "||") { return _store->op(Op::t_or, truth, { left, right }); }
            }

            if (symbol == "==") { return _store->eq(left, right); }
            if (symbol == "!=") { return _store->negate(_store->eq(left, right)); }

            refuse(fmt::format("the operator '{}'", symbol), expr);
        }

        case NodeType::n_expr_call:
            return call(static_cast<FunctionCallExprNode &>(*expr), env);

        case NodeType::n_expr_match:
            return match(static_cast<MatchExprNode &>(*expr), env);

        case NodeType::n_expr_temp_bind: {
            auto &bind = static_cast<TemporaryBindExprNode &>(*expr);

            return with_temporaries(bind, env, [&]() { return value(bind.body, env); });
        }

        case NodeType::n_literal_float:
            refuse("a floating-point value", expr);

        // its bytes, one push at a time
        case NodeType::n_literal_string: {
            const Sort sort = sort_of(expr->result_type(), expr);

            if (!sort.is_data() || sort.datatype != text_model().datatype) {
                refuse("a string with no text type to be", expr);
            }

            const Sort byte = Sort::integer(8, false);
            term_id_t bytes = _store->ctor(sort.datatype, 0, {});

            for (const char c : static_cast<LiteralStringExprNode &>(*expr).decoded_value) {
                bytes = _store->ctor(sort.datatype, 1, { bytes, _store->integer(static_cast<uint8_t>(c), byte) });
            }

            return bytes;
        }

        case NodeType::n_string_interpolation:
            refuse("an interpolated string", expr);

        // a container's element is what its element operator answers
        case NodeType::n_expr_index: {
            auto &index = static_cast<IndexExprNode &>(*expr);

            if (index.element_call == nullptr) {
                refuse("an element of something that is not a container", expr);
            }

            return call(*index.element_call, env);
        }

        case NodeType::n_expr_array_literal:
        case NodeType::n_expr_map_literal:
        case NodeType::n_expr_constant_data:
            refuse("a collection", expr);

        case NodeType::n_expr_closure:
        case NodeType::n_expr_indirect_call:
        case NodeType::n_expr_function_ref:
            refuse("a function used as a value", expr);

        case NodeType::n_expr_static_property:
            return constant_static(static_cast<StaticPropertyExprNode &>(*expr));

        case NodeType::n_null: {
            const Sort sort = sort_of(expr->result_type(), expr);
            return _store->ctor(sort.datatype, 0, {});
        }

        // the value where there is one, the right side where there is none, read only there
        case NodeType::n_expr_null_coalesce: {
            auto &coalesce = static_cast<NullCoalesceExprNode &>(*expr);
            const term_id_t subject = value(coalesce.lhs, env);

            if (!AST::value_type_of(coalesce.lhs->result_type()).is_wrapped_optional()) {
                refuse("a value that may be absent", expr);
            }

            const ValueType result = coalesce.result_type();
            const term_id_t present = result.is_wrapped_optional() ? subject : _store->proj(subject, 1, 0);

            const term_id_t is_absent = _store->match(subject, { _store->true_term(), _store->false_term() }, Sort::boolean());
            const term_id_t absent = where_run(is_absent, [&]() { return arrive(value(coalesce.rhs, env), result, expr); });

            return _store->match(subject, { absent, arrive(present, result, expr) }, sort_of(result, expr));
        }

        case NodeType::n_expr_optional_chain:
        case NodeType::n_expr_chain_base:
            refuse("a value that may be absent", expr);

        case NodeType::n_expr_class_alloc:
        case NodeType::n_expr_retain:
        case NodeType::n_expr_strong:
        case NodeType::n_expr_instanceof:
            refuse("a class, which is shared state", expr);

        case NodeType::n_void:
        case NodeType::n_scope:
        case NodeType::n_operator:
        case NodeType::n_literal:
        case NodeType::n_vardecl:
        case NodeType::n_const_decl:
        case NodeType::n_var:
        case NodeType::n_assign:
        case NodeType::n_type:
        case NodeType::n_expr_void:
        case NodeType::n_expr_const_ref:
        case NodeType::n_expr_generic_value:
        case NodeType::n_expr_const:
        case NodeType::n_release:
        case NodeType::n_func_decl:
        case NodeType::n_func_return:
        case NodeType::n_if_statement:
        case NodeType::n_const_if:
        case NodeType::n_guard:
        case NodeType::n_while_statement:
        case NodeType::n_for_statement:
        case NodeType::n_loop_control:
        case NodeType::n_foreach:
        case NodeType::n_namespace_decl:
        case NodeType::n_use_decl:
        case NodeType::n_type_alias:
        case NodeType::n_namespace:
        case NodeType::n_attribute:
        case NodeType::n_type_decl:
            refuse("an expression a law cannot reason about yet", expr);
    }

    refuse("an expression a law cannot reason about yet", expr);
}
