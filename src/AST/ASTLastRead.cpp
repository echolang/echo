#include "AST/ASTLastRead.h"

#include "AST/ASTBorrowFlow.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTOps.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/ForStatementNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LoopControlNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/OperatorNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
    typedef std::unordered_set<const AST::Node *> NodeSet;

    // a number or an address owns nothing, and so a read of one hands nothing over
    bool is_scalar(const AST::VarDeclNode &decl)
    {
        return decl.has_type() && (decl.type().is_primitive() || decl.type().is_pointer());
    }

    // **may a body hand anything over at all**, asked of every body and yes of few
    struct HandoverFinder : public AST::RecursiveVisitor
    {
        bool has_owned = false;
        bool answers = false;
        bool has_statement_temp = false;

        HandoverFinder() : AST::RecursiveVisitor(WrittenTypes::t_passed_over) {};

        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}

        void visitReturn(AST::ReturnNode &node) override
        {
            answers |= node.expr != nullptr;
            AST::RecursiveVisitor::visitReturn(node);
        }

        void visitVarDecl(AST::VarDeclNode &node) override
        {
            note(node);
            AST::RecursiveVisitor::visitVarDecl(node);
        }

        void note(const AST::VarDeclNode &decl)
        {
            has_owned |= !is_scalar(decl);
            has_statement_temp |= decl.statement_temp;
        }

        bool found() const { return has_owned && (answers || has_statement_temp); }
    };

    struct PlaceKey
    {
        const AST::VarDeclNode *decl = nullptr;
        std::vector<std::string> path;

        bool operator<(const PlaceKey &other) const
        {
            return decl != other.decl ? decl < other.decl : path < other.path;
        }
    };

    // one appearance of a declaration in the body. every way a place can name one bottoms out at a
    // VarRefNode - a read, an assignment's target, the operand of an `&`, a member or index base - so
    // that is the whole of what the walk has to record, and the node is kept because it is what
    // AST::OwnershipPass will be holding when it asks
    struct Mention
    {
        const AST::VarDeclNode *decl = nullptr;
        std::vector<std::string> path;
        const AST::ExprNode *node = nullptr;

        // is it part of what a `return` answers
        bool returning = false;

        // a by-value destination: what is returned, what an arm answers, a by-value argument.
        // a borrow (`label($sys)`, `$x->tag`) is a last mention that does not consume
        bool consuming = false;

        // the `return` or statement it is evaluated for, match arms included
        size_t whole = 0;

        // is it handed to a callee that may do more than store it
        bool foreign = false;

        // the innermost of the calls and statements it is evaluated for, into FlowCollector::around
        size_t around = 0;

        bool overlaps(const Mention &other) const
        {
            return decl == other.decl && AST::paths_overlap(path, other.path);
        }
    };

    enum class StepKind
    {
        t_mention,
        t_declaration,

        // what is evaluated inside one is done with at its end
        t_statement,

        // exactly one of the parts runs, or none where one may be left out
        t_ways,

        // the condition and the body, then the step
        t_loop,

        t_break,
        t_continue,

        // a `return`, or a call that stops
        t_leave,
    };

    // **the body as the order its places are named in**, and nothing else of it
    struct Step
    {
        StepKind kind = StepKind::t_mention;
        size_t mention = 0;
        const AST::VarDeclNode *decl = nullptr;
        std::vector<std::vector<Step>> parts;
        bool may_be_left_out = false;
    };

    typedef std::vector<Step> Flow;

    class FlowCollector : public AST::RecursiveVisitor
    {
    public:
        FlowCollector() : AST::RecursiveVisitor(WrittenTypes::t_passed_over) {};

        std::vector<Mention> mentions;
        Flow flow;

        // the calls that may write what they are lent: the mentions before each, and its statement
        std::vector<std::pair<size_t, size_t>> writers;

        // each call and statement a mention sits in, and the one around it. entry 0 is the body
        std::vector<std::pair<const AST::Node *, size_t>> around{{nullptr, 0}};

        // what is declared in here, or taken by value. nothing else is this body's to give away
        std::unordered_set<const AST::VarDeclNode *> owned;

        // a capture is read whenever the callable is, which no walk of this body can place
        std::unordered_set<const AST::VarDeclNode *> captured;

        // a body with neither has nothing to hand over and owes no more work
        bool saw_returning = false;
        bool saw_statement_temp = false;

        NodeSet around_of(const Mention &mention) const
        {
            NodeSet nodes;

            for (size_t at = mention.around; at != 0; at = around[at].second) {
                nodes.insert(around[at].first);
            }

            return nodes;
        }

        void visitScope(AST::ScopeNode &node) override
        {
            for (AST::NodeReference &child : node.children) {
                const bool returning = std::exchange(_returning, false);
                const bool consuming = std::exchange(_consuming, false);
                const size_t enclosing = std::exchange(_whole, returning ? _whole : ++_statements);

                in_a_statement([&]() { statement_edge(child.node()); });

                _whole = enclosing;
                _consuming = consuming;
                _returning = returning;
            }
        }

        // the gate: a mention under here is one the enclosing scope ends on
        void visitReturn(AST::ReturnNode &node) override
        {
            const bool returning = std::exchange(_returning, true);
            const bool consuming = std::exchange(_consuming, true);

            AST::RecursiveVisitor::visitReturn(node);

            _consuming = consuming;
            _returning = returning;
            add(StepKind::t_leave);
        }

        void visit_loop_control(AST::LoopControlNode &node) override
        {
            AST::RecursiveVisitor::visit_loop_control(node);
            add(node.kind == AST::LoopControlKind::t_break ? StepKind::t_break : StepKind::t_continue);
        }

        void visitVarDecl(AST::VarDeclNode &node) override
        {
            add(StepKind::t_declaration).decl = &node;
            owned.insert(&node);

            const size_t outside = enter(node);
            AST::RecursiveVisitor::visitVarDecl(node);
            _around = outside;
        }

        void visit_assign(AST::AssignNode &node) override
        {
            const size_t outside = enter(node);
            AST::RecursiveVisitor::visit_assign(node);
            _around = outside;
        }

        void visitVarRef(AST::VarRefNode &node) override
        {
            // a member-access base is the spine to a field, not a use of the whole local
            const AST::VarDeclNode *decl = _member_base ? nullptr : AST::place_root_of(&node);

            if (decl != nullptr) {
                add_mention(decl, {}, node);
            }

            AST::RecursiveVisitor::visitVarRef(node);
        }

        void visitMemberAccess(AST::MemberAccessNode &node) override
        {
            std::vector<std::string> path;
            const AST::VarDeclNode *root = AST::member_path_of(&node, path);

            // a base that is no path to a local reads whatever it names whole
            const bool was = std::exchange(_member_base, root != nullptr);
            AST::RecursiveVisitor::visitMemberAccess(node);
            _member_base = was;

            if (!_member_base && root != nullptr && !path.empty()) {
                add_mention(root, std::move(path), node);
            }
        }

        AST::ExprNode *rewrite_place_edge(AST::ExprNode *expr) override
        {
            const bool was = std::exchange(_consuming, false);
            AST::ExprNode *out = AST::RecursiveVisitor::rewrite_place_edge(expr);
            _consuming = was;
            return out;
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            type_edges(node.explicit_type_args);
            visit_call(node, AST::only_stores_arguments(node));

            if (AST::expression_never_returns(node)) {
                add(StepKind::t_leave);
            }
        }

        void visit_indirect_call_expr(AST::IndirectCallExprNode &node) override
        {
            only_read(node.callee);
            visit_call(node, false);
        }

        void visitWhileStatement(AST::WhileStatementNode &node) override
        {
            visit_loop(node.condition, node.loop_scope, nullptr);
        }

        void visit_for_statement(AST::ForStatementNode &node) override
        {
            visit_loop(node.condition, node.loop_scope, node.step);
        }

        void visitIfStatement(AST::IfStatementNode &node) override
        {
            only_read(node.condition);

            Step ways{StepKind::t_ways};
            ways.may_be_left_out = node.else_scope == nullptr;

            for (AST::ScopeNode *arm : {node.if_scope, node.else_scope}) {
                if (arm != nullptr) {
                    ways.parts.push_back(flow_of([&]() { statement_edge(arm); }));
                }
            }

            _into->push_back(std::move(ways));
        }

        void visit_guard(AST::GuardNode &node) override
        {
            statement_edge(node.decl);
            value_edge(node.subject);
            value_edge(node.presence_test);

            Step ways{StepKind::t_ways};
            ways.may_be_left_out = true;
            ways.parts.push_back(flow_of([&]() { statement_edge(node.else_scope); }));
            _into->push_back(std::move(ways));
        }

        void visit_match(AST::MatchExprNode &node) override
        {
            // looked at before any arm runs. what an arm's binding still names is BorrowFlow's to say
            in_a_statement([&]() {
                const bool consuming = std::exchange(_consuming, false);
                statement_edge(node.subject);
                _consuming = consuming;
            });

            Step ways{StepKind::t_ways};

            for (AST::MatchExprNode::Arm &arm : node.arms) {
                ways.parts.push_back(flow_of([&]() {
                    statement_edge(arm.scope);
                    value_edge(arm.value);
                }));
            }

            _into->push_back(std::move(ways));
        }

        // each piece is done with where it ends, the body reads what they left
        void visit_temporary_bind(AST::TemporaryBindExprNode &node) override
        {
            for (AST::VarDeclNode *temporary : node.temporaries) {
                in_a_statement([&]() { statement_edge(temporary); });
            }

            for (AST::NodeReference &piece : node.statements) {
                in_a_statement([&]() { statement_edge(piece.node()); });
            }

            value_edge(node.body);
        }

        void visitBinaryExpr(AST::BinaryExprNode &node) override
        {
            only_read(node.lhs);

            if (AST::binary_skips_rhs(node.op_node->op->type)) {
                left_out([&]() { only_read(node.rhs); });
                return;
            }

            only_read(node.rhs);
        }

        void visitUnaryExpr(AST::UnaryExprNode &node) override
        {
            only_read(node.expr);
        }

        void visit_strong_expr(AST::StrongExprNode &node) override
        {
            only_read(node.operand);
        }

        void visit_instanceof_expr(AST::InstanceOfExprNode &node) override
        {
            const bool was = std::exchange(_consuming, false);
            AST::RecursiveVisitor::visit_instanceof_expr(node);
            _consuming = was;
        }

        void visit_index_expr(AST::IndexExprNode &node) override
        {
            const bool was = std::exchange(_consuming, false);
            AST::RecursiveVisitor::visit_index_expr(node);
            _consuming = was;
        }

        void visit_null_coalesce(AST::NullCoalesceExprNode &node) override
        {
            value_edge(node.lhs);
            left_out([&]() { value_edge(node.rhs); });
        }

        void visit_optional_chain(AST::OptionalChainExprNode &node) override
        {
            only_read(node.base);
            left_out([&]() { value_edge(node.continuation); });
        }

        void visit_closure_expr(AST::ClosureExprNode &node) override
        {
            for (auto *value : node.captured_values) {
                if (const AST::VarDeclNode *decl = value != nullptr ? AST::place_root_of(value) : nullptr) {
                    captured.insert(decl);
                }
            }

            AST::RecursiveVisitor::visit_closure_expr(node);
        }

        // a nested declaration is its own body, walked as one, and a type's properties belong to the
        // constructor bodies that seat them
        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}

    private:
        Step &add(StepKind kind)
        {
            _into->push_back(Step{kind});
            return _into->back();
        }

        template<typename Walk>
        Flow flow_of(Walk &&walk)
        {
            Flow made;
            Flow *outside = std::exchange(_into, &made);
            walk();
            _into = outside;
            return made;
        }

        template<typename Walk>
        void in_a_statement(Walk &&walk)
        {
            Step statement{StepKind::t_statement};
            statement.parts.push_back(flow_of(walk));
            _into->push_back(std::move(statement));
        }

        template<typename Walk>
        void left_out(Walk &&walk)
        {
            Step ways{StepKind::t_ways};
            ways.may_be_left_out = true;
            ways.parts.push_back(flow_of(walk));
            _into->push_back(std::move(ways));
        }

        void only_read(AST::ExprNode *&edge)
        {
            const bool was = std::exchange(_consuming, false);
            value_edge(edge);
            _consuming = was;
        }

        void visit_loop(AST::ExprNode *&condition, AST::ScopeNode *body, AST::Node *step)
        {
            Step loop{StepKind::t_loop};
            loop.parts.push_back(flow_of([&]() {
                only_read(condition);
                statement_edge(body);
            }));
            loop.parts.push_back(flow_of([&]() { statement_edge(step); }));
            _into->push_back(std::move(loop));
        }

        void visit_call(AST::ExprNode &call, bool only_stores)
        {
            const size_t outside = enter(call);
            const size_t foreign = only_stores ? 0 : 1;
            std::vector<AST::ExprNode *> &arguments = *AST::call_arguments_of(call);
            _foreign += foreign;

            for (size_t i = 0; i < arguments.size(); i++) {
                const AST::ValueType wanted = AST::called_parameter_type(call, i);
                const bool was = std::exchange(_consuming, !AST::is_undetermined_type(wanted) && !wanted.is_pointer());
                value_edge(arguments[i]);
                _consuming = was;
            }

            _foreign -= foreign;
            _around = outside;

            if (foreign != 0) {
                writers.emplace_back(mentions.size(), _whole);
            }
        }

        size_t enter(const AST::Node &node)
        {
            around.emplace_back(&node, _around);
            return std::exchange(_around, around.size() - 1);
        }

        void add_mention(const AST::VarDeclNode *decl, std::vector<std::string> path, const AST::ExprNode &node)
        {
            add(StepKind::t_mention).mention = mentions.size();
            mentions.push_back(Mention{decl, std::move(path), &node, _returning, _consuming, _whole, _foreign > 0, _around});
            saw_returning |= _returning;
            saw_statement_temp |= decl->statement_temp;
        }

        Flow *_into = &flow;

        bool _returning = false;
        bool _consuming = false;
        bool _member_base = false;

        size_t _statements = 0;
        size_t _whole = 0;
        size_t _foreign = 0;
        size_t _around = 0;
    };

    // **which reads are the last of what they name, found backwards.** nothing is marked and taken back later:
    // what is named again is known when a read is reached, and a way that leaves starts from nothing
    class LastReads
    {
    public:
        typedef std::function<bool(size_t)> Asked;

        LastReads(const FlowCollector &body, Asked is_free) : _body(body), _is_free(std::move(is_free))
        {
            for (const Mention &mention : body.mentions) {
                if (may_go(mention)) {
                    _asked.insert(mention.decl);
                }
            }

            if (_asked.empty()) {
                return;
            }

            note_waiting(body.flow);

            Way end;
            walk(body.flow, end, nullptr);
            keep(end.given);
        }

        std::unordered_set<const AST::ExprNode *> found;

    private:
        // a place and the reads that take it, one on each way that gets here
        typedef std::map<PlaceKey, std::vector<size_t>> Given;

        // what is behind one point of the body
        struct Way
        {
            // named again further on
            std::vector<size_t> named;

            Given given;

            // does it reach the end of what is around it
            bool comes_back = true;
        };

        struct Loop
        {
            std::vector<size_t> broke;
            std::vector<size_t> continued;
        };

        static void unite(std::vector<size_t> &into, const std::vector<size_t> &from)
        {
            if (from.empty() || into == from) {
                return;
            }

            std::vector<size_t> both;
            std::set_union(into.begin(), into.end(), from.begin(), from.end(), std::back_inserter(both));
            into = std::move(both);
        }

        // is it this body's to give away here, whatever is named behind it
        bool may_go(const Mention &mention) const
        {
            return !is_scalar(*mention.decl) && (mention.returning || (mention.decl->statement_temp && mention.consuming))
                && _body.owned.count(mention.decl) > 0 && _body.captured.count(mention.decl) == 0;
        }

        bool names(const std::vector<size_t> &among, const Mention &read) const
        {
            return std::any_of(among.begin(), among.end(), [&](size_t at) { return _body.mentions[at].overlaps(read); });
        }

        // named ahead of a read in an expression that still waits for it, whose reader finds nothing afterwards
        void note_waiting(const Flow &flow)
        {
            for (const Step &step : flow) {
                const size_t outside = _waiting.size();

                if (step.kind == StepKind::t_mention) {
                    const Mention &mention = _body.mentions[step.mention];

                    if (_asked.count(mention.decl) == 0) {
                        continue;
                    }

                    if (may_go(mention) && names(_waiting, mention)) {
                        _waited_for.insert(step.mention);
                    }

                    _waiting.push_back(step.mention);
                    continue;
                }

                std::vector<size_t> after;

                for (const Flow &part : step.parts) {
                    note_waiting(part);
                    after.insert(after.end(), _waiting.begin() + static_cast<std::ptrdiff_t>(outside), _waiting.end());
                    _waiting.resize(outside);
                }

                if (step.kind == StepKind::t_ways) {
                    _waiting.insert(_waiting.end(), after.begin(), after.end());
                }
            }
        }

        void walk(const Flow &flow, Way &way, Loop *loop)
        {
            for (size_t i = flow.size(); i-- > 0;) {
                step(flow[i], way, loop);
            }
        }

        void step(const Step &step, Way &way, Loop *loop)
        {
            switch (step.kind) {
                case StepKind::t_mention:
                    read(step.mention, way);
                    return;

                case StepKind::t_declaration:
                    if (_asked.count(step.decl) == 0) {
                        return;
                    }

                    std::erase_if(way.named, [&](size_t at) { return _body.mentions[at].decl == step.decl; });

                    for (auto &[place, reads] : way.given) {
                        if (place.decl == step.decl) {
                            keep(reads);
                        }
                    }

                    std::erase_if(way.given, [&](const auto &one) { return one.first.decl == step.decl; });
                    return;

                case StepKind::t_statement:
                    walk(step.parts[0], way, loop);
                    return;

                case StepKind::t_ways:
                    meet(step, way, loop);
                    return;

                case StepKind::t_loop:
                    go_round(step, way);
                    return;

                case StepKind::t_leave:
                    way = {};
                    way.comes_back = false;
                    return;

                // what was handed over on the way out of a loop is not followed any further
                case StepKind::t_break:
                case StepKind::t_continue:
                    way = {};
                    way.comes_back = false;

                    if (loop != nullptr) {
                        way.named = step.kind == StepKind::t_break ? loop->broke : loop->continued;
                    }
                    return;
            }
        }

        void read(size_t at, Way &way)
        {
            const Mention &mention = _body.mentions[at];

            if (_asked.count(mention.decl) == 0) {
                return;
            }

            if (may_go(mention) && _waited_for.count(at) == 0 && !names(way.named, mention)
                && is_free(at)) {
                way.given[PlaceKey{mention.decl, mention.path}] = {at};
            }

            const auto place = std::lower_bound(way.named.begin(), way.named.end(), at);

            if (place == way.named.end() || *place != at) {
                way.named.insert(place, at);
            }
        }

        bool is_free(size_t at)
        {
            const auto [known, is_new] = _free.try_emplace(at, false);

            if (is_new) {
                known->second = _is_free(at);
            }

            return known->second;
        }

        // **what one way hands over every other has to hand over as well**, or nobody would know whether to end
        // it. a way that does not come back answers for itself
        void meet(const Step &step, Way &way, Loop *loop)
        {
            const Way behind = way;
            std::vector<Way> back;
            way = {};
            way.comes_back = false;

            for (const Flow &part : step.parts) {
                Way arm;
                arm.named = behind.named;
                walk(part, arm, loop);
                unite(way.named, arm.named);

                if (arm.comes_back) {
                    back.push_back(std::move(arm));
                }
                else {
                    keep(arm.given);
                }
            }

            if (step.may_be_left_out) {
                unite(way.named, behind.named);
                back.push_back({});
            }

            if (back.empty()) {
                return;
            }

            way.comes_back = behind.comes_back;
            way.given = behind.given;

            for (const auto &[place, first] : back[0].given) {
                std::vector<size_t> reads;

                for (const Way &arm : back) {
                    const auto given = arm.given.find(place);

                    // a borrow is the last to name it and takes nothing
                    if (given == arm.given.end() || !std::all_of(given->second.begin(), given->second.end(), [&](size_t at) {
                            return back.size() == 1 || _body.mentions[at].consuming;
                        })) {
                        reads.clear();
                        break;
                    }

                    reads.insert(reads.end(), given->second.begin(), given->second.end());
                }

                if (!reads.empty()) {
                    way.given[place] = std::move(reads);
                }
            }
        }

        void go_round(const Step &step, Way &way)
        {
            // named after it, and by any later round
            std::vector<size_t> named = way.named;

            const auto one_round = [&]() {
                Way end;
                end.named = named;
                walk(step.parts[1], end, nullptr);
                end.given.clear();

                Loop loop{way.named, end.named};
                walk(step.parts[0], end, &loop);
                return end;
            };

            ++_rehearsals;

            for (bool is_settled = false; !is_settled;) {
                std::vector<size_t> again = named;
                unite(again, one_round().named);
                is_settled = again == named;
                named = std::move(again);
            }

            --_rehearsals;

            // a body that comes round hands nothing over that was there before it
            const Way end = one_round();

            if (!end.comes_back) {
                keep(end.given);
            }

            way.named = std::move(named);
        }

        void keep(const std::vector<size_t> &reads)
        {
            for (size_t at : _rehearsals == 0 ? reads : std::vector<size_t>{}) {
                found.insert(_body.mentions[at].node);
            }
        }

        void keep(const Given &given)
        {
            for (const auto &one : given) {
                keep(one.second);
            }
        }

        const FlowCollector &_body;
        Asked _is_free;

        // the locals some read may take. what is said of any other is never asked for
        std::unordered_set<const AST::VarDeclNode *> _asked;
        std::vector<size_t> _waiting;
        std::unordered_set<size_t> _waited_for;
        std::unordered_map<size_t, bool> _free;

        // rounds of a loop walked before it is known what a later one names
        size_t _rehearsals = 0;
    };
}

std::unordered_set<const AST::ExprNode *> AST::handover_reads_in(
    AST::ScopeNode &body,
    const std::vector<AST::VarDeclNode *> &parameters
)
{
    HandoverFinder finder;

    for (const AST::VarDeclNode *parameter : parameters) {
        finder.note(*parameter);
    }

    body.accept(finder);

    if (!finder.found()) {
        return {};
    }

    FlowCollector collector;
    collector.owned.insert(parameters.begin(), parameters.end());
    body.accept(collector);

    if (!collector.saw_returning && !collector.saw_statement_temp) {
        return {};
    }

    // **a value another argument may name is copied.** the callee ends what it was handed, and the other
    // argument would be left naming it. built for the first read that asks
    std::optional<AST::BorrowFlow> flow;

    // a read only stored is safe from the callee and not from a call that runs before the storing does
    const auto is_free = [&](size_t index) {
        const Mention &read = collector.mentions[index];

        if (!read.foreign && std::none_of(collector.writers.begin(), collector.writers.end(), [&](const auto &writer) {
            return writer.first > index && writer.second == read.whole;
        })) {
            return true;
        }

        if (!flow.has_value()) {
            flow.emplace();
            body.accept(*flow);
        }

        const NodeSet around = collector.around_of(read);

        if (flow->escaped(read.decl, around)) {
            return false;
        }

        const auto after = collector.mentions.begin() + static_cast<std::ptrdiff_t>(read.foreign ? 0 : index);

        return std::none_of(after, collector.mentions.end(), [&](const Mention &other) {
            return other.whole == read.whole && other.decl != read.decl && flow->reaches(other.decl, read.decl, around);
        });
    };

    return LastReads(collector, is_free).found;
}
