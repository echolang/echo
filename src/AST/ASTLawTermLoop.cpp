#include "AST/ASTLawTerm.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRunningCode.h"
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
            if (AST::RunningCode::is_planted_teardown(node.decl)) {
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


};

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

    const term_id_t holds = left_out(call, env);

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

    // a loop runs whether or not anything after it reads what it carried out
    if (!shape.answer.has_value()) {
        return owing_values({ ran }, [&]() { return sequence(list, index + 1, rest, after); });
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

    WriteScan scan([this](const FunctionDeclNode &callee, size_t i) { return _borrows.callee_writes(callee, i); });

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

    Beginning beginning(*this);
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
    opened.saved_reading = std::exchange(_reading, {});
    opened.saved_established = std::exchange(_established, {});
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

        const term_id_t round_body = _store->ite(test, ran, finished);
        close_frame(_frames.back(), round_body, conditions);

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
                    // the paths that answer one value, as one case: a law about the answer reads it without
                    // telling those paths apart
                    std::vector<std::pair<term_id_t, term_id_t>> by_answer;

                    for (const auto &[path, answer] : loop.returned_when) {
                        const auto same = std::find_if(by_answer.begin(), by_answer.end(), [&](const auto &group) {
                            return group.second == answer;
                        });

                        if (same == by_answer.end()) {
                            by_answer.emplace_back(path, answer);
                        }
                        else {
                            same->first = _store->op(Op::t_or, Sort::boolean(), { same->first, path });
                        }
                    }

                    returned = Proof::k_no_term;

                    for (const auto &[paths, answer] : by_answer) {
                        const term_id_t one = _store->op(Op::t_and, Sort::boolean(), { _store->eq(loop.answered, answer), paths });
                        returned = returned == Proof::k_no_term ? one : _store->op(Op::t_or, Sort::boolean(), { returned, one });
                    }

                    Proof::Substitution at_return = at_end;
                    at_return.emplace(loop.answered, _store->proj(whole, 0, *loop.answer));
                    returned = _store->substitute(returned, at_return);
                }
                else if (loop.answer.has_value()) {
                    returned = _store->true_term();
                }

                // a record that answers is one a `return` left: it says so, or a law could not tell it from
                // one that ended. a round was on its way there, so the loop's test held of what it began with
                if (loop.answer.has_value() && !loop.returned_when.empty()) {
                    const term_id_t left = _store->eq(how, _store->integer(Loop::k_returned, how_sort));
                    returned = _store->op(Op::t_and, Sort::boolean(), { left, returned });

                    if (condition != nullptr) {
                        returned = _store->op(Op::t_and, Sort::boolean(), { _store->substitute(test, at_end), returned });
                    }
                }

                const term_id_t otherwise = loop.breaks
                    ? _store->ite(_store->eq(how, _store->integer(Loop::k_broke, how_sort)), broke_well, returned)
                    : returned;

                post = _store->ite(_store->eq(how, _store->integer(Loop::k_ended, how_sort)), ended_well, otherwise);
            }

            // unchanged by every round is as handed, built by what keeps `fits` still fits, anything else neither
            const std::vector<std::vector<term_id_t>> &rounds = _frames.back().self_calls;
            std::vector<Held> held(params.size(), Held::t_nothing);

            for (size_t i = 0; i < params.size(); i++) {
                const auto every_round = [&](const auto &keeps) {
                    return std::all_of(rounds.begin(), rounds.end(), [&](const std::vector<term_id_t> &args) {
                        return i < args.size() && keeps(args[i]);
                    });
                };

                if (every_round([&](term_id_t arg) { return arg == params[i]; })) {
                    held[i] = Held::t_as_handed;
                }
                else if (every_round([&](term_id_t arg) { return keeps_fits(arg, params[i]); })) {
                    held[i] = Held::t_fitting;
                }
            }

            // every way out but a `break` that changed what it hands out leaves the values a round began
            // with, so the invariants hold there whichever way it left, and what a round grew still fits
            term_id_t claim = _store->eq(whole, whole);
            std::vector<term_id_t> kept = loop.invariants;

            for (size_t i = loop.reads.size(); i < params.size(); i++) {
                if (held[i] == Held::t_fitting) {
                    const std::vector<term_id_t> fitting = window_invariant(params[i], Held::t_fitting);
                    kept.insert(kept.end(), fitting.begin(), fitting.end());
                }
            }

            if (!kept.empty() && !(loop.breaks && loop.broke_changed)) {
                term_id_t all = kept.front();

                for (size_t i = 1; i < kept.size(); i++) {
                    all = _store->op(Op::t_and, Sort::boolean(), { all, kept[i] });
                }

                claim = _store->op(Op::t_and, Sort::boolean(), { claim, _store->substitute(all, at_end) });
            }

            // a field of a carried struct no round changes is the one the loop started with wherever it ends:
            // a reader whose input stays put says so past the loop
            if (!(loop.breaks && loop.broke_changed)) {
                for (size_t i = loop.reads.size(); i < params.size(); i++) {
                    const Sort sort = _store->at(params[i]).sort;

                    if (held[i] == Held::t_as_handed || !sort.is_data() || _store->datatype(sort.datatype).constructors.size() != 1) {
                        continue;
                    }

                    const size_t fields = _store->datatype(sort.datatype).constructors.front().fields.size();

                    for (size_t f = 0; f < fields; f++) {
                        const term_id_t before = _store->proj(params[i], 0, static_cast<uint32_t>(f));
                        const bool unchanged = std::all_of(rounds.begin(), rounds.end(), [&](const std::vector<term_id_t> &args) {
                            if (i >= args.size()) {
                                return false;
                            }

                            const Proof::Term &next = _store->at(args[i]);
                            return args[i] == params[i] || _store->proj(args[i], 0, static_cast<uint32_t>(f)) == before
                                || (next.kind == Proof::TermKind::t_ctor && next.args.size() == fields && next.args[f] == before);
                        });

                        if (unchanged) {
                            const term_id_t after = _store->proj(_store->substitute(params[i], at_end), 0, static_cast<uint32_t>(f));
                            claim = _store->op(Op::t_and, Sort::boolean(), { claim, _store->eq(after, before) });
                        }
                    }
                }
            }

            claim = _store->op(Op::t_and, Sort::boolean(), { claim, post });
            const std::vector<term_id_t> measures = loop.measures.empty() ? measure_candidates(test) : loop.measures;

            std::vector<term_id_t> premises;

            for (size_t i = 0; i < params.size(); i++) {
                for (const term_id_t holds : window_invariant(params[i], held[i])) {
                    premises.push_back(holds);
                }
            }

            premises.insert(premises.end(), loop.invariants.begin(), loop.invariants.end());

            if (loop.round != nullptr) {
                loop.round->premises = premises;
            }

            // several invariants are proven one at a time, each kept by a round from those before it
            std::vector<LoopStage> stages;

            if (loop.invariants.size() > 1) {
                const size_t windows = premises.size() - loop.invariants.size();

                for (size_t k = 0; k < loop.invariants.size(); k++) {
                    const std::optional<term_id_t> kept_here = kept_by_round(round_body, loop, loop.invariants[k]);

                    if (!kept_here.has_value()) {
                        stages.clear();
                        break;
                    }

                    std::vector<term_id_t> given(premises.begin(), premises.begin() + static_cast<std::ptrdiff_t>(windows + k + 1));
                    stages.push_back(LoopStage { std::move(given), *kept_here });
                }
            }

            loop.lemma = _loop_lemmas.size();
            _loop_lemmas.push_back(LoopLemma {
                loop.function, std::move(premises), claim, measures, {}, std::move(stages), loop.stated, decl->func_name()
            });
        }
    }
    catch (...) {
        _path = std::move(_frames.back().saved_path);
        _sink = _frames.back().saved_sink;
        _reading = std::move(_frames.back().saved_reading);
        _established = std::move(_frames.back().saved_established);
        _frames.pop_back();
        throw;
    }

    _path = std::move(_frames.back().saved_path);
    _sink = _frames.back().saved_sink;
    _reading = std::move(_frames.back().saved_reading);
    _established = std::move(_frames.back().saved_established);
    _frames.pop_back();
    beginning.finish();

    return loop;
}

std::optional<Proof::term_id_t> AST::LawTranslator::kept_by_round(
    Proof::term_id_t round,
    const AST::LawTranslator::Loop &loop,
    Proof::term_id_t holds
)
{
    const std::vector<term_id_t> &params = loop.params;
    std::unordered_map<term_id_t, term_id_t> done;
    bool kept = true;

    const auto stops = [&](term_id_t term) {
        const Proof::Term &node = _store->at(term);

        return node.kind == Proof::TermKind::t_app && std::any_of(_unreachable.begin(), _unreachable.end(), [&](const auto &known) {
            return known.second == node.value;
        });
    };

    const std::function<term_id_t(term_id_t)> walk = [&](term_id_t tail) -> term_id_t {
        if (const auto known = done.find(tail); known != done.end()) {
            return known->second;
        }

        const Proof::Term node = _store->at(tail);
        term_id_t out = _store->true_term();

        switch (node.kind) {
            case Proof::TermKind::t_ite: {
                // an invariant's own check: the ones up to this stage are its premises, and the ones after
                // it are not assumed, so the stage never leans on what is proven later
                const bool checks = std::find(loop.invariants.begin(), loop.invariants.end(), node.args[0]) != loop.invariants.end();

                out = checks && stops(node.args[2])
                    ? walk(node.args[1])
                    : _store->ite(node.args[0], walk(node.args[1]), walk(node.args[2]));
                break;
            }
            case Proof::TermKind::t_match: {
                std::vector<term_id_t> arms;

                for (size_t i = 1; i < node.args.size(); i++) {
                    arms.push_back(walk(node.args[i]));
                }

                out = _store->match(node.args[0], std::move(arms), Sort::boolean());
                break;
            }
            case Proof::TermKind::t_app: {
                const auto function = static_cast<Proof::function_id_t>(node.value);

                if (function == loop.function) {
                    Proof::Substitution next;

                    for (size_t i = 0; i < params.size() && i < node.args.size(); i++) {
                        next.emplace(params[i], node.args[i]);
                    }

                    out = _store->substitute(holds, next);
                }
                else if (!stops(tail)) {
                    kept = false;
                }

                break;
            }
            case Proof::TermKind::t_ctor:
                kept = kept && node.sort.is_data() && node.sort.datatype == loop.exit;
                break;
            default:
                kept = false;
                break;
        }

        done.emplace(tail, out);
        return out;
    };

    const term_id_t claim = walk(round);

    return kept ? std::optional(claim) : std::nullopt;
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

Proof::term_id_t AST::LawTranslator::without_constant_addend(Proof::term_id_t term) const
{
    const Proof::Term node = _store->at(term);

    if (node.kind != Proof::TermKind::t_op || node.args.size() != 2) {
        return term;
    }

    const auto op = static_cast<Op>(node.value);

    if (op != Op::t_add && op != Op::t_sub) {
        return term;
    }

    if (_store->at(node.args[1]).kind == Proof::TermKind::t_int) {
        return node.args[0];
    }

    if (op == Op::t_add && _store->at(node.args[0]).kind == Proof::TermKind::t_int) {
        return node.args[1];
    }

    return term;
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
                const term_id_t lhs = without_constant_addend(node.args[0]);
                const term_id_t rhs = without_constant_addend(node.args[1]);

                // `$at + 64 <= $n` shrinks `$n - $at`, which stays in range where the sides are compared
                if (lhs != node.args[0] || rhs != node.args[1]) {
                    found.push_back(_store->op(Op::t_sub, sort, { rhs, lhs }));
                }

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

// a term with a value wherever its variables, all among `vars`, have one: a division only by a literal
// that is not 0 (nor -1 on a signed sort), a shift only by a literal below the width, no call but a
// sequence's count, no field but of a record with one constructor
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
                const Proof::Term &by = _store->at(node.args[1]);
                const Proof::Sort &sort = by.sort;

                if (by.kind != Proof::TermKind::t_int || !sort.is_int()) {
                    return false;
                }

                const uint64_t mask = sort.bits >= 64 ? ~uint64_t(0) : (uint64_t(1) << sort.bits) - 1;
                const uint64_t value = by.value & mask;
                const bool shift = op == Op::t_shl || op == Op::t_shr;

                if (shift ? value >= sort.bits : value == 0 || (sort.is_signed && value == mask)) {
                    return false;
                }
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
