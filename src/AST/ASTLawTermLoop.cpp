#include "AST/ASTLawTerm.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTSourceToken.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/ForStatementNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/LoopControlNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"

#include <fmt/core.h>

#include <algorithm>

namespace
{
    typedef Proof::Op Op;
    typedef Proof::Sort Sort;
    typedef Proof::term_id_t term_id_t;

    // the tokens between a call's parentheses, for a label under what it states
    std::optional<TokenSpan> argument_span(const AST::FunctionCallExprNode &call)
    {
        const TokenCollection &tokens = call.token_function_name.get_collection_ref();
        const size_t open = call.token_function_name.get_handle() + 1;

        if (open >= tokens.size() || tokens[open].type() != Token::Type::t_open_paren) {
            return std::nullopt;
        }

        size_t depth = 0;

        for (size_t i = open; i < tokens.size(); i++) {
            const Token::Type type = tokens[i].type();
            depth += type == Token::Type::t_open_paren ? 1 : 0;
            depth -= type == Token::Type::t_close_paren ? 1 : 0;

            if (depth == 0) {
                return i > open + 1 ? std::optional(TokenSpan { &tokens, open + 1, i - 1 }) : std::nullopt;
            }
        }

        return std::nullopt;
    }

    // what a subtree names and may change, in the order it first names it
    class WriteScan : public AST::RecursiveVisitor
    {
    public:
        std::vector<const AST::VarDeclNode *> named;
        std::unordered_set<const AST::VarDeclNode *> written;

        // a `break` of the outermost loop scanned, and a `return` anywhere
        bool breaks = false;
        bool returns = false;

        explicit WriteScan(std::function<bool(const AST::FunctionDeclNode &, size_t)> writes) :
            _writes(std::move(writes))
        {};

        void visitVarRef(AST::VarRefNode &node) override
        {
            if (node.is_var()) {
                note(&node.get_var().decl());
            }

            AST::RecursiveVisitor::visitVarRef(node);
        }

        void visit_assign(AST::AssignNode &node) override
        {
            mark(node.target);
            AST::RecursiveVisitor::visit_assign(node);
        }

        void visit_move_expr(AST::MoveExprNode &node) override
        {
            mark(node.operand);
            AST::RecursiveVisitor::visit_move_expr(node);
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            // a teardown the ownership pass planted ends a value, which a law never reads again
            if (AST::LawTranslator::is_planted_teardown(node.decl)) {
                return;
            }

            if (node.decl != nullptr) {
                for (size_t i = 0; i < node.arguments.size(); i++) {
                    if (_writes(*node.decl, i)) {
                        mark(node.arguments[i]);
                    }
                }
            }

            AST::RecursiveVisitor::visitFunctionCallExpr(node);
        }

        void visit_loop_control(AST::LoopControlNode &node) override
        {
            if (_depth == 0 && node.kind == AST::LoopControlKind::t_break) {
                breaks = true;
            }

            AST::RecursiveVisitor::visit_loop_control(node);
        }

        void visitWhileStatement(AST::WhileStatementNode &node) override
        {
            _depth++;
            AST::RecursiveVisitor::visitWhileStatement(node);
            _depth--;
        }

        void visit_for_statement(AST::ForStatementNode &node) override
        {
            _depth++;
            AST::RecursiveVisitor::visit_for_statement(node);
            _depth--;
        }

        void visitReturn(AST::ReturnNode &node) override
        {
            returns = true;
            AST::RecursiveVisitor::visitReturn(node);
        }

        // a nested function's locals are its own
        void visitFunctionDecl(AST::FunctionDeclNode &) override {}

    private:
        std::function<bool(const AST::FunctionDeclNode &, size_t)> _writes;
        std::unordered_set<const AST::VarDeclNode *> _seen;
        size_t _depth = 0;

        void note(const AST::VarDeclNode *decl)
        {
            if (_seen.insert(decl).second) {
                named.push_back(decl);
            }
        }

        void mark(AST::ExprNode *place)
        {
            if (place == nullptr) {
                return;
            }

            if (const AST::VarDeclNode *root = AST::place_root_of(place)) {
                note(root);
                written.insert(root);
            }
        }
    };

    AST::ExprNode *place_of(AST::ExprNode *argument)
    {
        while (argument != nullptr && argument->get_node_type() == AST::NodeType::n_expr_addrof) {
            argument = static_cast<AST::AddrOfExprNode *>(argument)->operand;
        }

        return argument;
    }
};

bool AST::LawTranslator::writes_through(const AST::ValueType &type)
{
    return type.is_pointer() && !type.is_nullable() && !type.pointee().is_const();
}

std::unordered_set<const AST::VarDeclNode *> AST::LawTranslator::writes_in(AST::Node &subtree)
{
    WriteScan scan([this](const FunctionDeclNode &callee, size_t i) { return callee_writes(callee, i); });
    subtree.accept(scan);

    return std::move(scan.written);
}

bool AST::LawTranslator::callee_writes(const AST::FunctionDeclNode &callee, size_t index)
{
    const VarDeclNode *param = index < callee.args.size() ? callee.args[index] : nullptr;

    if (param == nullptr || !writes_through(param->type())) {
        return false;
    }

    if (const ModelOperation operation = _models.operation_of(&callee); operation != ModelOperation::t_none) {
        return index == 0 && model_operation_writes(operation);
    }

    // what has no body to read may do anything with what it is lent
    if (callee.body == nullptr) {
        return true;
    }

    const std::vector<const VarDeclNode *> &written = written_params(callee);

    return std::find(written.begin(), written.end(), param) != written.end();
}

Proof::term_id_t AST::LawTranslator::write_back(AST::FunctionCallExprNode &node, Proof::term_id_t applied, AST::LawTranslator::Bindings &env)
{
    const FunctionDeclNode &decl = *node.decl;
    const std::vector<const VarDeclNode *> &written = written_params(decl);
    const bool answers = !decl.get_return_type().is_void();

    if (_conditional > 0) {
        refuse(fmt::format("a call to '{}', which writes through an argument, where it may not run", decl.func_name()), &node);
    }

    // a value written through and also lent another way is one storage the callee sees twice
    std::vector<const VarDeclNode *> roots(node.arguments.size(), nullptr);

    for (size_t i = 0; i < node.arguments.size() && i < decl.args.size(); i++) {
        if (decl.args[i] != nullptr && decl.args[i]->type().is_pointer()) {
            roots[i] = AST::place_root_of(node.arguments[i]);
        }
    }

    for (size_t k = 0; k < written.size(); k++) {
        const auto position = std::find(decl.args.begin(), decl.args.end(), written[k]);
        const size_t i = static_cast<size_t>(position - decl.args.begin());

        if (i >= node.arguments.size() || roots[i] == nullptr) {
            refuse(fmt::format("a call to '{}', which writes through something other than a local", decl.func_name()), &node);
        }

        for (size_t j = 0; j < roots.size(); j++) {
            if (j != i && roots[j] == roots[i]) {
                refuse(fmt::format("a call to '{}', which writes through '{}' and is lent it again", decl.func_name(), roots[i]->name_full()), &node);
            }
        }

        const auto field = static_cast<uint32_t>((answers ? 1 : 0) + k);
        assign(place_of(node.arguments[i]), _store->proj(applied, 0, field), env, &node);
    }

    return answers ? _store->proj(applied, 0, 0) : _store->true_term();
}

Proof::term_id_t AST::LawTranslator::assertion(
    AST::FunctionCallExprNode &call,
    const AST::NodeReferenceList &list,
    size_t index,
    const AST::LawTranslator::Continuation *rest,
    AST::LawTranslator::Bindings env
)
{
    const bool invariant = AST::builtin_kind_of(call.decl) == BuiltinKind::t_law_invariant;
    Loop *loop = _frames.empty() ? nullptr : _frames.back().loop;

    if (call.arguments.empty() || _frames.empty()) {
        refuse("an assertion outside a function", &call);
    }

    if (invariant && (loop == nullptr || !loop->leading)) {
        refuse("an invariant that is not at the top of its loop", &call);
    }

    if (!invariant && loop != nullptr) {
        loop->leading = false;
    }

    const term_id_t holds = value(call.arguments[0], env);

    if (invariant) {
        loop->invariants.push_back(holds);
        loop->stated.push_back(argument_span(call));
        require(holds, &call, "a loop invariant that may not hold", DefinednessKind::t_invariant, loop->stated.back());
    }
    else {
        require(holds, &call, "an assertion that may not hold");
    }

    // the rest runs where it holds; a debug build stops where it does not
    _path.push_back(holds);
    const term_id_t after = sequence(list, index + 1, rest, env);
    _path.pop_back();

    return _store->ite(holds, after, unreachable(_frames.back().result));
}

Proof::term_id_t AST::LawTranslator::loop(
    AST::Node &statement,
    const AST::NodeReferenceList &list,
    size_t index,
    const AST::LawTranslator::Continuation *rest,
    AST::LawTranslator::Bindings env
)
{
    if (_frames.empty()) {
        refuse("a loop outside a function", &statement);
    }

    ExprNode *condition = nullptr;
    ScopeNode *body = nullptr;
    ScopeNode *step = nullptr;

    if (statement.get_node_type() == NodeType::n_for_statement) {
        auto &written = static_cast<ForStatementNode &>(statement);
        condition = written.condition;
        body = written.loop_scope;
        step = written.step;
    }
    else {
        auto &written = static_cast<WhileStatementNode &>(statement);
        condition = written.condition;
        body = written.loop_scope;
    }

    if (body == nullptr) {
        refuse("a loop with no body", &statement);
    }

    Loop &shape = loop_function(statement, condition, body, step, env);
    std::vector<term_id_t> facts = entry_facts_at(shape, env);

    // a loop is reached once per path to it, and what its lemma assumes has to hold on every one
    if (!shape.entered) {
        shape.entry_facts = std::move(facts);
        shape.entered = true;
    }
    else {
        std::erase_if(shape.entry_facts, [&](term_id_t held) { return std::find(facts.begin(), facts.end(), held) == facts.end(); });
    }

    if (shape.lemma.has_value()) {
        _loop_lemmas[*shape.lemma].entry = shape.entry_facts;
    }

    if (shape.round != nullptr) {
        shape.round->entry = shape.entry_facts;
    }

    std::vector<term_id_t> args;

    for (const auto *group : { &shape.reads, &shape.carried }) {
        for (const VarDeclNode *decl : *group) {
            const auto bound = env.find(decl);

            if (bound == env.end()) {
                refuse(fmt::format("a loop over '{}', which holds nothing here", decl->name_full()), &statement);
            }

            args.push_back(bound->second);
        }
    }

    // what keeps the loop's function defined, over the values it starts from
    Proof::Substitution replace;
    const std::vector<term_id_t> &params = _store->function(shape.function).params;

    for (size_t i = 0; i < params.size() && i < args.size(); i++) {
        replace.emplace(params[i], args[i]);
    }

    // each invariant where the loop starts, as the first round owes it, ahead of the rounds that keep
    // them: a failure there is the start's, not a round's
    for (DefinednessCondition at_start : shape.at_start) {
        at_start.holds = _store->substitute(at_start.holds, replace);
        at_start.kind = DefinednessKind::t_invariant_at_start;
        require(std::move(at_start));
    }

    if (const auto owed = _conditions.find(&statement); owed != _conditions.end()) {
        for (DefinednessCondition condition_owed : owed->second) {
            if (condition_owed.kind == DefinednessKind::t_invariant) {
                continue;
            }

            condition_owed.holds = _store->substitute(condition_owed.holds, replace);
            require(std::move(condition_owed));
        }
    }

    const term_id_t ran = _store->app(shape.function, std::move(args));
    Bindings after = env;

    for (size_t i = 0; i < shape.carried.size(); i++) {
        after[shape.carried[i]] = _store->proj(ran, 0, static_cast<uint32_t>(1 + i));
    }

    if (!shape.answer.has_value()) {
        return sequence(list, index + 1, rest, after);
    }

    // a `return` from inside the loop is what the function answers, carried out of every loop around it
    const term_id_t how = _store->proj(ran, 0, 0);
    const term_id_t left = _store->eq(how, _store->integer(Loop::k_returned, _store->at(how).sort));

    _path.push_back(_store->negate(left));
    const term_id_t continued = sequence(list, index + 1, rest, after);
    _path.back() = left;
    const term_id_t answered = pass_up(_store->proj(ran, 0, *shape.answer));
    _path.pop_back();

    return _store->ite(left, answered, continued);
}

Proof::term_id_t AST::LawTranslator::exit_of(
    const AST::LawTranslator::Loop &loop,
    uint64_t how,
    const std::vector<Proof::term_id_t> &carried,
    Proof::term_id_t answer
)
{
    std::vector<term_id_t> fields { _store->integer(how, Sort::integer(8, false)) };
    fields.insert(fields.end(), carried.begin(), carried.end());

    if (loop.answer.has_value()) {
        fields.push_back(answer != Proof::k_no_term ? answer : loop.no_answer);
    }

    return _store->ctor(loop.exit, 0, std::move(fields));
}

AST::LawTranslator::Loop &AST::LawTranslator::loop_function(
    AST::Node &statement,
    AST::ExprNode *condition,
    AST::ScopeNode *body,
    AST::ScopeNode *step,
    const AST::LawTranslator::Bindings &env
)
{
    if (const auto known = _loops.find(&statement); known != _loops.end()) {
        return known->second;
    }

    WriteScan scan([this](const FunctionDeclNode &callee, size_t i) { return callee_writes(callee, i); });

    if (condition != nullptr) {
        condition->accept(scan);
    }

    if (step != nullptr) {
        step->accept(scan);
    }

    body->accept(scan);

    // the function the loop is in, copied: the frame below is pushed over it
    const FunctionDeclNode *decl = _frames.back().decl;
    const Sort answer = _frames.back().answer;
    const std::vector<const VarDeclNode *> written = _frames.back().written;
    const std::optional<Proof::datatype_id_t> out = _frames.back().out;

    Loop shape;

    for (const VarDeclNode *named : scan.named) {
        if (env.contains(named)) {
            (scan.written.contains(named) ? shape.carried : shape.reads).push_back(named);
        }
    }

    // a `return` from inside builds the function's answer, which holds every parameter it writes through
    if (scan.returns) {
        for (const VarDeclNode *param : written) {
            const bool passed = std::find(shape.reads.begin(), shape.reads.end(), param) != shape.reads.end()
                || std::find(shape.carried.begin(), shape.carried.end(), param) != shape.carried.end();

            if (!passed && env.contains(param)) {
                shape.reads.push_back(param);
            }
        }
    }

    const std::string name = fmt::format("{}$loop{}", decl->func_name(), _loops_minted[decl]++);

    // one record however the loop ends, so what a law reads off it is a field rather than a case
    Proof::Constructor ended { "ended", { Sort::integer(8, false) }, { "how" } };

    for (const VarDeclNode *local : shape.carried) {
        ended.fields.push_back(sort_of(local->type(), local));
        ended.field_names.push_back(local->name_full());
    }

    shape.breaks = scan.breaks;

    // a value of the function's answer where the loop did not return one, which nothing reads
    if (scan.returns) {
        shape.answer = static_cast<uint32_t>(ended.fields.size());
        shape.no_answer = zero_of(answer, &statement);
        ended.fields.push_back(answer);
        ended.field_names.push_back("answer");
    }

    std::vector<Proof::Constructor> cases { std::move(ended) };
    shape.exit = _store->add_datatype({ name + "$exit", std::move(cases) });
    shape.function = _store->declare_function(name, Sort::data(shape.exit));

    if (const TokenReference *token = AST::source_token_of(statement)) {
        shape.at.emplace(*token);
    }

    Loop &loop = _loops.emplace(&statement, std::move(shape)).first->second;

    if (loop.answer.has_value()) {
        loop.answered = _store->var(fmt::format("answer#{}", loop.function), answer);
    }

    Frame opened { decl, loop.function, {}, {}, {}, std::move(_path), _sink };
    opened.result = Sort::data(loop.exit);
    opened.answer = answer;
    opened.written = written;
    opened.out = out;
    opened.loop = &loop;
    _frames.push_back(std::move(opened));
    _path.clear();

    std::vector<DefinednessCondition> &conditions = _conditions[&statement];
    _sink = &conditions;

    try {
        Bindings state;
        std::vector<term_id_t> params;

        for (const auto *group : { &loop.reads, &loop.carried }) {
            for (const VarDeclNode *local : *group) {
                params.push_back(_store->var(fmt::format("{}#{}", local->name_full(), loop.function), sort_of(local->type(), local)));
                state.emplace(local, params.back());
            }
        }

        _frames.back().params = params;
        loop.params = params;

        // the next round, from where this one leaves the locals it writes
        const std::function<term_id_t(Bindings &)> again = [&](Bindings &now) -> term_id_t {
            std::vector<term_id_t> args;

            for (size_t i = 0; i < loop.reads.size(); i++) {
                if (now.at(loop.reads[i]) != params[i]) {
                    refuse(fmt::format("a write to '{}' that its loop does not hand on", loop.reads[i]->name_full()), &statement);
                }

                args.push_back(params[i]);
            }

            for (const VarDeclNode *local : loop.carried) {
                args.push_back(now.at(local));
            }

            _frames.back().self_calls.push_back(args);
            _frames.back().self_paths.push_back(path_term());

            return _store->app(loop.function, std::move(args));
        };

        // a `for` steps first
        const std::function<term_id_t(Bindings &)> next = [&](Bindings &now) -> term_id_t {
            if (step == nullptr) {
                return again(now);
            }

            const Continuation round { nullptr, 0, nullptr, &again };
            return sequence(step->children, 0, &round, now);
        };

        loop.next = &next;

        Bindings entered = state;
        const term_id_t test = condition != nullptr ? value(condition, entered) : _store->true_term();

        // a condition that writes, as a cursor's `advance()` does, leaves no state to state an invariant over
        bool pure = true;

        for (const auto &[local, bound] : state) {
            pure = pure && entered.at(local) == bound;
        }

        std::vector<term_id_t> ended;

        for (const VarDeclNode *local : loop.carried) {
            ended.push_back(entered.at(local));
        }

        const term_id_t finished = exit_of(loop, Loop::k_ended, ended, Proof::k_no_term);

        _path.push_back(test);
        loop.leading = true;
        const Continuation round { nullptr, 0, nullptr, &next };
        const term_id_t ran = sequence(body->children, 0, &round, entered);
        loop.leading = false;
        _path.pop_back();
        loop.next = nullptr;

        close_frame(_frames.back(), _store->ite(test, ran, finished), conditions);

        if (!pure && !loop.invariants.empty()) {
            refuse("an invariant of a loop whose condition changes what it tests, such as a 'foreach'", condition);
        }

        // a loop whose condition changes what it tests has nothing for a lemma to say but that it ends,
        // and a law reads one by unfolding it
        if (pure) {
            // where the loop ends of its own accord, its invariants hold and its condition does not
            const term_id_t whole = _store->app(loop.function, params);
            const Sort how_sort = Sort::integer(8, false);
            const term_id_t how = _store->proj(whole, 0, 0);
            Proof::Substitution at_end;

            for (size_t i = 0; i < loop.carried.size(); i++) {
                at_end.emplace(params[loop.reads.size() + i], _store->proj(whole, 0, static_cast<uint32_t>(1 + i)));
            }

            term_id_t ended_well = Proof::k_no_term;

            for (const term_id_t holds : loop.invariants) {
                ended_well = ended_well == Proof::k_no_term ? holds : _store->op(Op::t_and, Sort::boolean(), { ended_well, holds });
            }

            const term_id_t stopped = _store->negate(test);
            ended_well = ended_well == Proof::k_no_term ? stopped : _store->op(Op::t_and, Sort::boolean(), { ended_well, stopped });

            ended_well = _store->substitute(ended_well, at_end);

            // a `break` that changed nothing hands out the values its path held of
            term_id_t broke_well = _store->true_term();

            if (loop.breaks && !loop.broke_changed && !loop.broke_when.empty()) {
                broke_well = loop.broke_when.front();

                for (size_t i = 1; i < loop.broke_when.size(); i++) {
                    broke_well = _store->op(Op::t_or, Sort::boolean(), { broke_well, loop.broke_when[i] });
                }

                broke_well = _store->substitute(broke_well, at_end);
            }

            term_id_t post = ended_well;

            if (loop.breaks || loop.answer.has_value()) {
                // a `return` from inside answered what its path held of the values the round began with
                // no other way out: a loop nothing returns from inside of never says it returned
                term_id_t returned = _store->false_term();

                if (loop.answer.has_value() && !loop.returned_when.empty()) {
                    returned = loop.returned_when.front();

                    for (size_t i = 1; i < loop.returned_when.size(); i++) {
                        returned = _store->op(Op::t_or, Sort::boolean(), { returned, loop.returned_when[i] });
                    }

                    Proof::Substitution at_return = at_end;
                    at_return.emplace(loop.answered, _store->proj(whole, 0, *loop.answer));
                    returned = _store->substitute(returned, at_return);
                }
                else if (loop.answer.has_value()) {
                    returned = _store->true_term();
                }

                const term_id_t otherwise = loop.breaks
                    ? _store->ite(_store->eq(how, _store->integer(Loop::k_broke, how_sort)), broke_well, returned)
                    : returned;

                post = _store->ite(_store->eq(how, _store->integer(Loop::k_ended, how_sort)), ended_well, otherwise);
            }

            // every way out but a `break` that changed what it hands out leaves the values a round began
            // with, so the invariants hold there whichever way it left
            term_id_t claim = _store->eq(whole, whole);

            if (!loop.invariants.empty() && !(loop.breaks && loop.broke_changed)) {
                term_id_t kept = loop.invariants.front();

                for (size_t i = 1; i < loop.invariants.size(); i++) {
                    kept = _store->op(Op::t_and, Sort::boolean(), { kept, loop.invariants[i] });
                }

                claim = _store->op(Op::t_and, Sort::boolean(), { claim, _store->substitute(kept, at_end) });
            }

            claim = _store->op(Op::t_and, Sort::boolean(), { claim, post });
            const std::vector<term_id_t> measures = loop.measures.empty() ? measure_candidates(test) : loop.measures;

            // a slice or a cursor it is handed is one the program built, as a law's parameter is. a sequence a
            // round may lengthen may grow past `fits`, which an invariant bounding it shows instead
            std::vector<term_id_t> premises;
            const std::vector<std::vector<term_id_t>> &rounds = _frames.back().self_calls;

            for (size_t i = 0; i < params.size(); i++) {
                const bool grown = std::any_of(rounds.begin(), rounds.end(), [&](const std::vector<term_id_t> &args) {
                    return i >= args.size() || !keeps_length(args[i], params[i]);
                });

                for (const term_id_t holds : window_invariant(params[i], grown)) {
                    premises.push_back(holds);
                }
            }

            premises.insert(premises.end(), loop.invariants.begin(), loop.invariants.end());

            if (loop.round != nullptr) {
                loop.round->premises = premises;
            }

            loop.lemma = _loop_lemmas.size();
            _loop_lemmas.push_back(LoopLemma { loop.function, std::move(premises), claim, measures, {} });
        }
    }
    catch (...) {
        _path = std::move(_frames.back().saved_path);
        _sink = _frames.back().saved_sink;
        _frames.pop_back();
        _conditions.erase(&statement);
        _loops.erase(&statement);
        throw;
    }

    _path = std::move(_frames.back().saved_path);
    _sink = _frames.back().saved_sink;

    // a cycle through the loop is a cycle of the function around it
    if (_frames.back().in_cycle && _frames.size() > 1) {
        std::vector<const FunctionDeclNode *> &outer = _frames[_frames.size() - 2].cycle_read;
        outer.insert(outer.end(), _frames.back().cycle_read.begin(), _frames.back().cycle_read.end());
    }

    _frames.pop_back();

    return loop;
}

Proof::term_id_t AST::LawTranslator::leave(const AST::Node &control, AST::LawTranslator::Bindings &env)
{
    Loop *loop = _frames.empty() ? nullptr : _frames.back().loop;

    if (loop == nullptr || loop->next == nullptr) {
        refuse("a 'break' or 'continue' outside the loop being read", &control);
    }

    loop->leading = false;

    if (static_cast<const LoopControlNode &>(control).kind == LoopControlKind::t_continue) {
        return (*loop->next)(env);
    }

    std::vector<term_id_t> fields;
    bool unchanged = true;

    for (size_t i = 0; i < loop->carried.size(); i++) {
        fields.push_back(env.at(loop->carried[i]));
        unchanged = unchanged && fields.back() == loop->params[loop->reads.size() + i];
    }

    if (unchanged) {
        loop->broke_when.push_back(path_term());
    }
    else {
        loop->broke_changed = true;
    }

    return exit_of(*loop, Loop::k_broke, fields, Proof::k_no_term);
}

std::vector<Proof::term_id_t> AST::LawTranslator::measure_candidates(Proof::term_id_t test)
{
    std::vector<term_id_t> found;

    // the distance between the two sides of a comparison, both ways round: one of them shrinks
    const std::function<void(term_id_t, size_t)> walk = [&](term_id_t term, size_t depth) {
        const Proof::Term node = _store->at(term);

        if (node.kind == Proof::TermKind::t_op && node.args.size() == 2 && _store->at(node.args[0]).sort.is_int()) {
            const auto op = static_cast<Op>(node.value);

            if (op == Op::t_lt || op == Op::t_le || op == Op::t_eq) {
                const Sort sort = _store->at(node.args[0]).sort;
                found.push_back(_store->op(Op::t_sub, sort, { node.args[1], node.args[0] }));
                found.push_back(_store->op(Op::t_sub, sort, { node.args[0], node.args[1] }));
            }
        }

        // a call the condition makes, read where it is not itself recursive
        if (node.kind == Proof::TermKind::t_app && depth > 0) {
            const Proof::Function &callee = _store->function(static_cast<Proof::function_id_t>(node.value));

            if (callee.body != Proof::k_no_term && !callee.recursive && callee.params.size() == node.args.size()) {
                Proof::Substitution replace;

                for (size_t i = 0; i < node.args.size(); i++) {
                    replace.emplace(callee.params[i], node.args[i]);
                }

                walk(_store->substitute(callee.body, replace), depth - 1);
            }
        }

        for (const term_id_t arg : node.args) {
            walk(arg, depth);
        }
    };

    walk(test, 3);

    std::vector<term_id_t> unique;

    for (const term_id_t measure : found) {
        if (std::find(unique.begin(), unique.end(), measure) == unique.end() && unique.size() < 4) {
            unique.push_back(measure);
        }
    }

    return unique;
}

// what holds where the loop starts of the values it reads, over its own parameters: a read that is a
// term over the others, as `$n = $text->size`, and what the path to it says of them. every round keeps
// it, since a read is handed on as it came
std::vector<Proof::term_id_t> AST::LawTranslator::entry_facts_at(const Loop &loop, const Bindings &env) const
{
    std::set<term_id_t> entry_vars;
    Proof::Substitution to_params;

    for (size_t i = 0; i < loop.reads.size(); i++) {
        const term_id_t entry = env.at(loop.reads[i]);

        if (_store->at(entry).kind == Proof::TermKind::t_var) {
            entry_vars.insert(entry);
            to_params.emplace(entry, loop.params[i]);
        }
    }

    std::vector<term_id_t> facts;

    for (size_t i = 0; i < loop.reads.size(); i++) {
        const term_id_t entry = env.at(loop.reads[i]);

        if (_store->at(entry).kind != Proof::TermKind::t_var && total_over(entry, entry_vars)) {
            facts.push_back(_store->eq(loop.params[i], _store->substitute(entry, to_params)));
        }
    }

    for (const term_id_t holds : _path) {
        if (total_over(holds, entry_vars)) {
            facts.push_back(_store->substitute(holds, to_params));
        }
    }

    return facts;
}

// a term with a value wherever its variables, all among `vars`, have one: no division or shift, no
// call but a sequence's count, no field but of a record with one constructor
bool AST::LawTranslator::total_over(Proof::term_id_t term, const std::set<Proof::term_id_t> &vars) const
{
    const Proof::Term &node = _store->at(term);

    switch (node.kind) {
        case Proof::TermKind::t_var:
            return vars.contains(term);
        case Proof::TermKind::t_int:
        case Proof::TermKind::t_bool:
            return true;
        case Proof::TermKind::t_op: {
            const auto op = static_cast<Op>(node.value);

            if (op == Op::t_div || op == Op::t_rem || op == Op::t_shl || op == Op::t_shr) {
                return false;
            }

            break;
        }
        case Proof::TermKind::t_app: {
            const auto counted = [&](const SequenceModel &model) { return model.count == node.value; };

            if (!std::any_of(_sequences.begin(), _sequences.end(), counted)) {
                return false;
            }

            break;
        }
        case Proof::TermKind::t_proj: {
            const Proof::Sort &held = _store->at(node.args[0]).sort;

            if (!held.is_data() || _store->datatype(held.datatype).constructors.size() != 1) {
                return false;
            }

            break;
        }
        case Proof::TermKind::t_ctor:
            break;
        default:
            return false;
    }

    return std::all_of(node.args.begin(), node.args.end(), [&](term_id_t arg) { return total_over(arg, vars); });
}
