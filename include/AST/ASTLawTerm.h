#ifndef ASTLAWTERM_H
#define ASTLAWTERM_H

#pragma once

#include "AST/ASTLawModel.h"
#include "AST/ASTNodeReference.h"
#include "Proof/ProofTerm.h"
#include "Token.h"

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AST
{
    class ComplexType;
    class ExprNode;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class MatchExprNode;
    class Node;
    class ScopeNode;
    class ValueType;
    class VarDeclNode;

    // why a law cannot be reasoned about: what it reached, where, and inside which function
    struct LawRefusal
    {
        std::string what;
        std::optional<TokenReference> at;
        std::string function;
    };

    struct LoopRound;

    // what a condition is owed for, which is what a failure of it says
    enum class DefinednessKind
    {
        // `/ % << >>`, a call that stops the program, an `assert`
        t_operation,

        // a `law::invariant` at the top of a round, over its loop's own parameters
        t_invariant,

        // the same where its loop starts, over the values it starts from
        t_invariant_at_start,

        // every round of a loop with invariants, folded into its `defined$` predicate
        t_loop_round,
    };

    // an operation that is defined only for some operands (`/`, `%`, a shift, a call that stops the
    // program) and what keeps it defined, under the path that reaches it: a law holds only where
    // every one it reaches does
    struct DefinednessCondition
    {
        Proof::term_id_t holds = Proof::k_no_term;
        std::optional<TokenReference> at;
        std::string what;
        std::string function;

        // how many of the law's premises are in force where it is reached
        size_t premises = 0;

        DefinednessKind kind = DefinednessKind::t_operation;

        // what an invariant states, as written
        std::optional<TokenSpan> stated;

        // a `t_loop_round`'s loop, for a failure to name which of its obligations a round may not keep
        std::shared_ptr<const LoopRound> round;
    };

    // what each round of a loop owes, over the loop's own parameters: never a verdict, only what a
    // failure of its folded condition is put into words from
    struct LoopRound
    {
        std::vector<Proof::term_id_t> params;
        std::vector<std::string> names;

        // what the loop's lemma assumes where a round starts, the invariants among them, and what holds
        // of the values it reads on every path to it
        std::vector<Proof::term_id_t> premises;
        std::vector<Proof::term_id_t> entry;

        // each invariant, and what it states as written
        std::vector<Proof::term_id_t> invariants;
        std::vector<std::optional<TokenSpan>> stated;

        // each path to the next round, and the values that round starts from
        std::vector<Proof::term_id_t> paths;
        std::vector<std::vector<Proof::term_id_t>> next;

        // everything else a round owes, a loop inside among it
        std::vector<DefinednessCondition> body;
    };

    // a law as terms: its parameters as variables, in order, and what it states over them
    struct LawTerms
    {
        std::vector<Proof::term_id_t> parameters;
        std::vector<Proof::term_id_t> premises;
        Proof::term_id_t claim = Proof::k_no_term;
        std::vector<DefinednessCondition> conditions;
    };

    // **the provable fragment, and its one owner.** reads the resolved tree of a law and of every
    // function it reaches into terms the kernel reasons about, or says what stood in the way
    class LawTranslator
    {
    public:
        typedef std::unordered_map<const VarDeclNode *, Proof::term_id_t> Bindings;

        // `opaque` is the intrinsics an axiom vouched for, read as functions nothing is known of but the axioms
        LawTranslator(
            Proof::TermStore &store,
            std::unordered_set<const FunctionDeclNode *> opaque,
            const CoreTypes &core,
            TypeRegistry &types
        ) :
            _store(&store), _opaque(std::move(opaque)), _models(core, types)
        {};

        // null with `refusal()` set when the law reaches something outside the fragment
        std::optional<LawTerms> translate(const FunctionDeclNode &law);

        // one expression of a proof body, under what its locals and parameters stand for. what keeps
        // it defined is `take_conditions()`
        std::optional<Proof::term_id_t> term_of(ExprNode *expr, Bindings &env);
        std::vector<DefinednessCondition> take_conditions() { return std::move(_loose); }

        const LawRefusal &refusal() const { return _refusal.value(); }

        // each partial function of a fixed array's model, and what keeps a call of it defined, over its
        // own parameters: what the kernel's builder is asked to prove once and use for every call. a
        // sequence's are the theory's
        struct Domain
        {
            Proof::function_id_t function;
            std::vector<Proof::term_id_t> premises;
        };

        std::vector<Domain> model_domains() const;

        // a sequence and the functions minted over it: what the kernel's sequence theory knows by their
        // bodies, so every fact about them is taken without a search. `take`, `drop`, `cat` and `less` are text's
        struct SequenceShape
        {
            Proof::datatype_id_t datatype = 0;
            Proof::Sort element;
            Proof::Sort length;
            Proof::function_id_t count = 0;
            Proof::function_id_t fits = 0;
            Proof::function_id_t at = 0;
            Proof::function_id_t set = 0;
            Proof::function_id_t mismatch = 0;
            std::optional<Proof::function_id_t> take;
            std::optional<Proof::function_id_t> drop;
            std::optional<Proof::function_id_t> cat;
            std::optional<Proof::function_id_t> less;
        };

        std::vector<SequenceShape> sequence_shapes() const;

        // what a loop's function hands back wherever its invariants hold on entry, over its own
        // parameters: what the builder proves by induction on one of `measures`, then uses at every call
        struct LoopLemma
        {
            Proof::function_id_t function;
            std::vector<Proof::term_id_t> premises;
            Proof::term_id_t claim = Proof::k_no_term;
            std::vector<Proof::term_id_t> measures;

            // what holds of the values it reads on every path to the loop
            std::vector<Proof::term_id_t> entry;
        };

        const std::vector<LoopLemma> &loop_lemmas() const { return _loop_lemmas; }

        // a teardown the ownership pass planted, which a value has no use for
        static bool is_planted_teardown(const FunctionDeclNode *decl);

        // the kernel function a declaration was read as, when a translation reached it
        std::optional<Proof::function_id_t> function_id(const FunctionDeclNode *decl) const {
            const auto known = _functions.find(decl);
            return known != _functions.end() ? std::optional(known->second) : std::nullopt;
        }

        // the function a `defined$` predicate says is defined, when it is one
        std::optional<Proof::function_id_t> defines(Proof::function_id_t predicate) const {
            const auto known = _definedness.find(predicate);
            return known != _definedness.end() ? std::optional(known->second) : std::nullopt;
        }

    private:
        struct Continuation
        {
            const NodeReferenceList *list;
            size_t index;
            const Continuation *next;

            // where the statements run out into something other than more statements: a loop's next round
            const std::function<Proof::term_id_t(Bindings &)> *finish = nullptr;
        };

        // a loop read as a function of the locals it reads and the ones it writes, which it hands back
        struct Loop
        {
            Proof::function_id_t function = 0;
            Proof::datatype_id_t exit = 0;
            std::vector<const VarDeclNode *> reads;
            std::vector<const VarDeclNode *> carried;

            // the exit record's fields: how it ended (`k_ended`, `k_broke`, `k_returned`), the carried
            // locals, and when a `return` may leave from inside, what the function answers there
            static constexpr uint64_t k_ended = 0;
            static constexpr uint64_t k_broke = 1;
            static constexpr uint64_t k_returned = 2;

            bool breaks = false;
            std::optional<uint32_t> answer;
            Proof::term_id_t no_answer = Proof::k_no_term;

            // while its body is read: the next round from where it stands, and whether the statements
            // so far are the leading invariants
            const std::function<Proof::term_id_t(Bindings &)> *next = nullptr;
            bool leading = false;
            std::vector<Proof::term_id_t> invariants;
            std::vector<std::optional<TokenSpan>> stated;
            std::vector<Proof::term_id_t> measures;

            // what each invariant owes at the top of the first round, required again where the loop starts
            // over the values it starts from, and what a failure of a later round is put into words from
            std::vector<DefinednessCondition> at_start;
            std::shared_ptr<LoopRound> round;
            std::optional<TokenReference> at;

            // the parameters of its function, and the paths to each `break` that leaves them as they came:
            // what holds of the values it hands out there. any other `break` says nothing
            std::vector<Proof::term_id_t> params;
            std::vector<Proof::term_id_t> broke_when;
            bool broke_changed = false;

            // each `return` from inside: its path, and the answer it gives as `answered` stands for it
            // the record holds the values the round began with there, which both are said over
            std::vector<Proof::term_id_t> returned_when;
            Proof::term_id_t answered = Proof::k_no_term;

            // what holds of the values it reads where it starts on every path to it, which every round
            // keeps, and the lemma that assumes it
            std::vector<Proof::term_id_t> entry_facts;
            bool entered = false;
            std::optional<size_t> lemma;
        };

        struct Frame
        {
            const FunctionDeclNode *decl;
            Proof::function_id_t id;
            std::vector<Proof::term_id_t> params;
            std::vector<std::vector<Proof::term_id_t>> self_calls;

            // the path to each self-call, from the function's entry
            std::vector<Proof::term_id_t> self_paths;

            // the caller's, given back when this function is read or refused
            std::vector<Proof::term_id_t> saved_path;
            std::vector<DefinednessCondition> *saved_sink;

            // it calls itself through another function still being read
            bool in_cycle = false;

            // functions of a cycle read while this one was, which a refusal of this one takes with it
            std::vector<const FunctionDeclNode *> cycle_read;

            // the sort of what this function hands back, and of what its `decl` does, which a loop's
            // function carries out of itself where a `return` leaves from inside it
            Proof::Sort result;
            Proof::Sort answer;

            // the parameters the function writes through, handed back after its own result in `out`
            std::vector<const VarDeclNode *> written;
            std::optional<Proof::datatype_id_t> out;

            // set for a loop's function, which shares its function's `decl`, `written` and `out`
            Loop *loop = nullptr;
        };

        [[noreturn]] void refuse(const std::string &what, const Node *at);

        Proof::Sort sort_of(const ValueType &type, const Node *at);
        Proof::datatype_id_t datatype_of(ComplexType *type, const Node *at);
        Proof::term_id_t parameter(const VarDeclNode &decl, const std::string &name);

        Proof::function_id_t function_of(FunctionDeclNode *decl, const Node *at);
        Proof::term_id_t sequence(const NodeReferenceList &list, size_t index, const Continuation *rest, Bindings env);
        Proof::term_id_t resume(const Continuation *rest, const Bindings &env, const Node *at);

        // the function's definition once its body is read: recursion facts and its `defined$` predicate
        void close_frame(Frame &frame, Proof::term_id_t body, std::vector<DefinednessCondition> &conditions);

        // the parameters of `decl` it writes through, in order: each an extra result
        const std::vector<const VarDeclNode *> &written_params(const FunctionDeclNode &decl);

        // what the function being read answers from here: its result, with its written parameters as
        // `env` holds them, carried out of every loop it is inside. `result` is none for a `void` one
        Proof::term_id_t give_back(Proof::term_id_t result, const Bindings &env, const Node *at);

        // a whole answer of the function, out of the loop being read when it is in one
        Proof::term_id_t pass_up(Proof::term_id_t answer);

        // a loop's exit record: how it ended, the carried locals, and the function's answer
        Proof::term_id_t exit_of(const Loop &loop, uint64_t how, const std::vector<Proof::term_id_t> &carried, Proof::term_id_t answer);

        // the locals and parameters a subtree may change: an assignment's root, and an argument at a
        // borrow the callee writes through
        std::unordered_set<const VarDeclNode *> writes_in(Node &subtree);

        // a loop statement and the statements after it
        Proof::term_id_t loop(Node &statement, const NodeReferenceList &list, size_t index, const Continuation *rest, Bindings env);

        // the loop's own function, minted the first time a path reaches it
        Loop &loop_function(Node &statement, ExprNode *condition, ScopeNode *body, ScopeNode *step, const Bindings &env);

        // a `break` or `continue` of the loop being read
        Proof::term_id_t leave(const Node &control, Bindings &env);

        // `assert` and `law::invariant`: the rest where it holds, nothing where it does not
        Proof::term_id_t assertion(FunctionCallExprNode &call, const NodeReferenceList &list, size_t index, const Continuation *rest, Bindings env);

        // the places a call writes through, assigned what it handed back for each, and what it answers
        Proof::term_id_t write_back(FunctionCallExprNode &node, Proof::term_id_t applied, Bindings &env);

        // a borrow its callee may write through: one that may not be absent, of something not `const`
        static bool writes_through(const ValueType &type);

        // does this call write through its argument at `index`
        bool callee_writes(const FunctionDeclNode &callee, size_t index);

        // what a loop with this condition may make smaller each round, for the builder to try
        std::vector<Proof::term_id_t> measure_candidates(Proof::term_id_t test);
        bool total_over(Proof::term_id_t term, const std::set<Proof::term_id_t> &vars) const;
        std::vector<Proof::term_id_t> entry_facts_at(const Loop &loop, const Bindings &env) const;

        Proof::term_id_t value(ExprNode *expr, Bindings &env);

        // `path -> guard` into the current sink. a guard that is already true costs nothing
        void require(
            Proof::term_id_t guard,
            const Node *at,
            const std::string &what,
            DefinednessKind kind = DefinednessKind::t_operation,
            std::optional<TokenSpan> stated = std::nullopt
        );
        void require(DefinednessCondition condition);
        Proof::term_id_t path_term() const;

        // what keeps `/ % << >>` defined over these operands, required where it is reached
        void require_defined(Proof::Op op, Proof::term_id_t left, Proof::term_id_t right, const Node *at);

        // a value of nothing, for a path that stops the program
        Proof::term_id_t unreachable(const Proof::Sort &sort);

        // what codegen zero-fills a struct with
        Proof::term_id_t zero_of(const Proof::Sort &sort, const Node *at);

        // the assignment `target = arriving`, as what `env` binds afterwards
        void assign(ExprNode *target, Proof::term_id_t arriving, Bindings &env, const Node *at);

        // a value at a destination of another integer type, widened or narrowed as codegen's coerce_value does
        Proof::term_id_t arrive(Proof::term_id_t term, const ValueType &destination, const Node *at);
        Proof::term_id_t call(FunctionCallExprNode &node, Bindings &env);
        Proof::term_id_t match(MatchExprNode &node, Bindings &env);

        // a sequence of one element sort: `empty`, or `push` of a shorter one and its last element
        // what the container's operations are, as functions over it
        struct SequenceModel
        {
            Proof::Sort element;
            Proof::datatype_id_t datatype = 0;
            Proof::function_id_t count = 0;
            Proof::function_id_t at = 0;
            Proof::function_id_t set = 0;

            // every prefix shorter than the largest `usize`: what any sequence a program builds is, and
            // what `count`, which wraps, cannot say of the whole
            Proof::function_id_t fits = 0;

            // the first index from a start where two sequences differ, for extensionality
            Proof::function_id_t mismatch = 0;
        };

        // a slice: the sequence it borrows, where it starts in it and how many elements it covers
        struct WindowModel
        {
            Proof::Sort element;
            Proof::datatype_id_t datatype = 0;
        };

        // a fixed array: one constructor with a field per element, so its length is its type's
        struct FixedModel
        {
            Proof::Sort element;
            uint64_t length = 0;
            Proof::datatype_id_t datatype = 0;
            Proof::function_id_t at = 0;
            Proof::function_id_t set = 0;
        };

        // a cursor: the window it walks and how many elements it has stepped past
        struct CursorModel
        {
            Proof::Sort element;
            Proof::datatype_id_t datatype = 0;
        };

        // text: the bytes as a `sequence<uint8>`, and the functions over it its operations need,
        // minted the first time one is read
        struct TextModel
        {
            Proof::datatype_id_t datatype = 0;
            Proof::function_id_t cat = 0;
            Proof::function_id_t take = 0;
            Proof::function_id_t drop = 0;
            Proof::function_id_t less = 0;
        };

        Proof::Sort model_sort(ComplexType *type, ContainerModel model, const Node *at);
        const TextModel &text_model();
        const CursorModel &cursor_model(const Proof::Sort &element);
        const SequenceModel &sequence_model(const Proof::Sort &element);
        const FixedModel &fixed_model(const Proof::Sort &element, uint64_t length, const Node *at);
        const WindowModel &window_model(const Proof::Sort &element);

        // what every sequence, slice and cursor a program holds satisfies, as premises over a law's or a loop's
        // parameter, through every field of a struct. `grown`: a value a loop carries, whose own sequences a
        // round may push past where `fits` holds, so it says nothing of them
        std::vector<Proof::term_id_t> window_invariant(Proof::term_id_t window, bool grown = false);

        // does `after` hold every sequence of `before` at no greater length: the same, popped, cleared,
        // cut, an element replaced, or a struct whose fields each do. what keeps `fits` across a round
        bool keeps_length(Proof::term_id_t after, Proof::term_id_t before);
        Proof::Sort length_sort() const;

        // a call of a modelled operation that leaves its container as it was
        Proof::term_id_t model_call(FunctionCallExprNode &node, ModelOperation operation, std::vector<Proof::term_id_t> &args);

        // the call, when `expr` is one that changes its container: the statements that may hold one
        FunctionCallExprNode *effect_call(ExprNode *expr) const;

        // the container written back with the change, and what the call answers
        Proof::term_id_t effect(FunctionCallExprNode &node, Bindings &env);

        // what keeps a `reserve` of `count` from stopping the program, required where it is reached: a block
        // size the allocator is asked for
        Proof::term_id_t room_for(FunctionCallExprNode &node, Proof::term_id_t count, const SequenceModel &model);

        // a `reserve` statement: the value as it was, and the rest only where there is room
        Proof::term_id_t reserve(FunctionCallExprNode &call, const NodeReferenceList &list, size_t index, const Continuation *rest, Bindings env);

        // `$c[$i] = value`, as the container with that one element replaced
        void assign_element(FunctionCallExprNode &element, Proof::term_id_t arriving, Bindings &env, const Node *at);

        // a modelled container's own surface that has no operation behind it: read through its body,
        // refused by name where the body cannot be read
        void refuse_unmodelled(FunctionDeclNode &decl, const Node *at);

        // the same refusal without reading: for a surface a law cannot use whatever its body does
        void refuse_unread(const FunctionDeclNode &decl, const Node *at);

        Proof::TermStore *_store;
        std::unordered_set<const FunctionDeclNode *> _opaque;
        ContainerModels _models;
        std::optional<LawRefusal> _refusal;
        std::unordered_map<const ComplexType *, Proof::datatype_id_t> _datatypes;
        std::unordered_map<const FunctionDeclNode *, Proof::function_id_t> _functions;
        std::unordered_map<const FunctionDeclNode *, LawRefusal> _refused;
        std::unordered_map<const ComplexType *, std::string> _refused_types;
        std::vector<Frame> _frames;

        std::vector<Proof::term_id_t> _path;
        std::vector<DefinednessCondition> *_sink = nullptr;
        std::vector<DefinednessCondition> _loose;
        size_t _premises_in_force = 0;

        // what keeps each function defined, over its own parameters. a loop's function is keyed by its statement
        std::unordered_map<const Node *, std::vector<DefinednessCondition>> _conditions;
        std::unordered_map<const FunctionDeclNode *, std::vector<const VarDeclNode *>> _written;
        std::unordered_map<const Node *, Loop> _loops;
        std::unordered_map<const FunctionDeclNode *, size_t> _loops_minted;
        std::vector<LoopLemma> _loop_lemmas;

        // each `defined$` predicate, and the function it is about
        std::unordered_map<Proof::function_id_t, Proof::function_id_t> _definedness;

        // inside an operand that may not run: a write through an argument there has no one place in the order
        size_t _conditional = 0;
        std::vector<std::pair<Proof::Sort, Proof::function_id_t>> _unreachable;
        std::vector<SequenceModel> _sequences;
        std::vector<FixedModel> _fixed;
        std::vector<WindowModel> _windows;
        std::vector<CursorModel> _cursors;
        std::optional<TextModel> _text;
    };
};

#endif
