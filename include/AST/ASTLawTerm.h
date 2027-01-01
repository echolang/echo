#ifndef ASTLAWTERM_H
#define ASTLAWTERM_H

#pragma once

#include "AST/ASTBorrowQuestions.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTReadCache.h"
#include "AST/ASTStorageAudit.h"
#include "AST/ASTNodeReference.h"
#include "AST/ASTValueType.h"
#include "Proof/ProofTerm.h"
#include "Token.h"

#include <array>
#include <cstdint>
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
    class Collector;
    class ComplexType;
    class ExprNode;
    class TemporaryBindExprNode;
    class FunctionRegistry;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class MatchExprNode;
    class Node;
    class ScopeNode;
    class StaticPropertyExprNode;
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

        // a stop every build of the program makes, `die` and its kin: a debug-only check, an `assert` and a
        // `law::` step are not, so a release build goes on past them
        bool every_build = false;

        // what an invariant states, as written
        std::optional<TokenSpan> stated;

        // a `t_loop_round`'s loop, for a failure to name which of its obligations a round may not keep
        std::shared_ptr<const LoopRound> round;
    };

    // what each round of a loop owes, over the loop's own parameters: never a verdict, only what a
    // failure of its folded condition is put into words from
    struct LoopRound
    {
        // the loop's function, whose stages say which invariant a round was shown to keep
        Proof::function_id_t function = 0;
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

        // the types whose invariants its parameters were taken to keep, a field's included: what it
        // rests on beyond its own premises
        std::vector<const ComplexType *> assumed;

        // how many of the last premises only say where what it is about answers: a law holds nowhere
        // else, so those owe no showing that they have a value
        size_t answered = 0;

        // how many of the first premises say only what its parameters are handed with: that each sequence
        // fits, and each invariant holds
        size_t handed = 0;
    };

    // **the provable fragment, and its one owner.** reads the resolved tree of a law and of every
    // function it reaches into terms the kernel reasons about, or says what stood in the way
    class LawTranslator
    {
    public:
        typedef std::unordered_map<const VarDeclNode *, Proof::term_id_t> Bindings;

        // `opaque` is the intrinsics an axiom vouched for, read as functions nothing is known of but the axioms.
        // the collector's functions say whether a call in a body read over a law's carrier chooses its callee
        // the same way at every type
        LawTranslator(Proof::TermStore &store, std::unordered_set<const FunctionDeclNode *> opaque, Collector &collector);

        // does this term, or a body it reaches, compare values holding a law's carrier as values: what
        // a constraint's law may not do and still be assumed of a carrier, which stands for every type
        bool compares_carriers(Proof::term_id_t term);

        // every function a law of this run speaks of, which no producer lends a `$this` it has broken
        void speaks_of(std::unordered_set<const FunctionDeclNode *> stated) { _stated = std::move(stated); }

        // null with `refusal()` set when the law reaches something outside the fragment
        std::optional<LawTerms> translate(const FunctionDeclNode &law);

        // why a value of this type is not one a law reads, a class or a struct holding a handle among them,
        // or none
        std::optional<std::string> type_refusal(const ValueType &type);

        // why a law could not read this function, a write to shared state among them, or none
        std::optional<std::string> function_refusal(FunctionDeclNode &decl);

        // why the zero-filled value of this type is no value a law reads, an enum no case of which is
        // discriminant 0 among them, or none
        std::optional<std::string> zero_refusal(const ValueType &type);

        // what a law read of its carriers: the answers it reaches, and whether a carrier's zero
        struct CarrierReach
        {
            std::vector<const FunctionDeclNode *> answers;
            bool zero = false;
        };

        CarrierReach carrier_reach(const LawTerms &terms);

        // what a call writes and which types borrow, for whoever asks beside the laws
        BorrowQuestions &borrows() { return _borrows; }

        // one expression of a proof body, under what its locals and parameters stand for. what keeps
        // it defined is `take_conditions()`
        std::optional<Proof::term_id_t> term_of(ExprNode *expr, Bindings &env);
        std::vector<DefinednessCondition> take_conditions() { return std::move(_loose); }

        // the temporaries a step of a proof body was made over, in the order they run, for its body to read from
        // `env`. false where one cannot be read, and `refusal()` says why
        bool bind_step_temporaries(TemporaryBindExprNode &bind, Bindings &env);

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
            Proof::function_id_t grow = 0;
            std::optional<Proof::function_id_t> take;
            std::optional<Proof::function_id_t> drop;
            std::optional<Proof::function_id_t> cat;
            std::optional<Proof::function_id_t> less;
        };

        std::vector<SequenceShape> sequence_shapes() const;

        // what a loop's function hands back wherever its invariants hold on entry, over its own
        // parameters: what the builder proves by induction on one of `measures`, then uses at every call
        // one round keeping one invariant, from the invariants up to it: wherever the round goes on, the
        // next one starts with it holding. a loop with several invariants proves each before its lemma
        struct LoopStage
        {
            std::vector<Proof::term_id_t> premises;
            Proof::term_id_t claim = Proof::k_no_term;
        };

        struct LoopLemma
        {
            Proof::function_id_t function;
            std::vector<Proof::term_id_t> premises;
            Proof::term_id_t claim = Proof::k_no_term;
            std::vector<Proof::term_id_t> measures;

            // what holds of the values it reads on every path to the loop
            std::vector<Proof::term_id_t> entry;

            // one per invariant, in the order written, when there is more than one
            std::vector<LoopStage> stages;

            // what each invariant states as written, and the function the loop is in
            std::vector<std::optional<TokenSpan>> stated;
            std::string in;
        };

        const std::vector<LoopLemma> &loop_lemmas() const { return _loop_lemmas; }

        // **the bodies the compiler wrote that are not read**, each with why passing over it loses nothing.
        // whatever is not named here is read from its resolved tree, or refused
        enum class PassedOver
        {
            t_nothing,

            // an end. a type whose destructor somebody wrote is no datatype (datatype_of), so all it
            // does is give storage back
            t_teardown,

            // field by field, the value it copies: a type whose copy somebody wrote is no datatype either
            t_copy,

            // an enum's `value()`, a table over its cases
            t_discriminant,

            // a case over its fields
            t_case,

            // an enum's `from`, the same table the other way round
            t_from,

            // the struct over its fields. one that runs an `init` is read
            t_memberwise,
        };

        static PassedOver passed_over(const FunctionDeclNode &decl);

        // what a call of a function is handed with, over its own parameters: each parameter as a law's
        // is, and what the answer then holds, every sequence fitting and below half the address space
        // and every invariant kept at any depth, or only that each sequence fits. none where the function
        // was not read, or the answer holds nothing to say. untrusted: each is a lemma the kernel proves
        struct Handed
        {
            std::vector<Proof::term_id_t> parameters;
            std::vector<Proof::term_id_t> premises;
            std::vector<Proof::term_id_t> handed;
            std::vector<Proof::term_id_t> fitting;
        };

        std::optional<Handed> handed(const FunctionDeclNode &producer);

        // a law bounding the length of what its target answers, or of a field of it, `count(f(...)) <= E`,
        // `== E` or `< E`, read as the lemma that the answer is handed as a law's argument is wherever the
        // bound lies below half the address space: the law's premises and that bound, then what the call
        // holds. over the law's own parameters. none for a claim of any other shape. untrusted, as
        // `handed` is
        struct Bounded
        {
            std::vector<Proof::term_id_t> premises;
            std::vector<Proof::term_id_t> handed;
        };

        std::optional<Bounded> bounded(const FunctionDeclNode &target, const LawTerms &terms);

        // what a parameter of a law over `value` is handed with, as its premises
        std::vector<Proof::term_id_t> handed_of(Proof::term_id_t value) { return window_invariant(value); }

        // the kernel function a declaration was read as, when a translation reached it
        std::optional<Proof::function_id_t> function_id(const FunctionDeclNode *decl) const {
            const auto known = _functions.find(decl);
            return known != _functions.end() ? std::optional(known->second) : std::nullopt;
        }

        // the datatype a type was read as, when a translation reached it
        std::optional<Proof::datatype_id_t> datatype_id(const ComplexType *type) const {
            const auto known = _datatypes.find(type);
            return known != _datatypes.end() ? std::optional(known->second) : std::nullopt;
        }

        // the sort a value of this type reads as, or none where a law cannot read one
        std::optional<Proof::Sort> sort_for(const ValueType &type);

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

        // **a place, resolved once.** the local it is in and the way from there, each index the term it was where
        // the place was reached. every write goes through one and never through the expression, so nothing
        // can work an index out again. made by `resolve` alone
        class Place
        {
            friend class LawTranslator;

            // one field of a struct, or one element of a container
            struct Step
            {
                ValueType whole;
                size_t field = 0;
                FunctionCallExprNode *element = nullptr;
                Proof::term_id_t index = Proof::k_no_term;

                // what was read here, and what the local held then: the same read while it still does
                Proof::term_id_t held = Proof::k_no_term;
                Proof::term_id_t read = Proof::k_no_term;
            };

            explicit Place(ExprNode &written) : written(&written) {};

            // the place as written, for what it says of itself: never evaluated again
            ExprNode *written;
            const VarDeclNode *root = nullptr;
            std::vector<Step> steps;
        };

        // a call's arguments: each one's value, and the place of each that is lent one
        struct Arguments
        {
            std::vector<Proof::term_id_t> values;
            std::vector<std::optional<Place>> places;
        };

        // where an expression is read: whether the program may not run it, or may leave it out altogether
        struct Reading
        {
            // an operand that may not run, whose writes have no one place in the order
            bool conditional = false;

            // the condition this is inside that a program leaves out, and which: `assert`, a `law::` step
            std::optional<std::string> left_out;

            // the temporaries bound inside it, which it may write as it likes
            std::vector<const VarDeclNode *> own;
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
            std::vector<std::pair<Proof::term_id_t, Proof::term_id_t>> returned_when;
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

            // where the caller was reading: a body runs whole wherever it is called
            Reading saved_reading {};

            // it calls itself through another function still being read
            bool in_cycle = false;

            // the sort of what this function hands back, and of what its `decl` does, which a loop's
            // function carries out of itself where a `return` leaves from inside it
            Proof::Sort result;
            Proof::Sort answer;

            // the parameters the function writes through, handed back after its own result in `out`
            std::vector<const VarDeclNode *> written;
            std::optional<Proof::datatype_id_t> out;

            // set for a loop's function, which shares its function's `decl`, `written` and `out`
            Loop *loop = nullptr;

            // set for a `const` static's initializer, whose write of that static is its answer
            const StaticPropertyExprNode *seats = nullptr;

            // the caller's evaluated values, given back when this body is read
            std::vector<Proof::term_id_t> saved_established;

            // what each call and operation here made that may lack a value, and the path it was made on:
            // whatever that path goes on to works all of it out, or owes it
            struct Made
            {
                Proof::term_id_t term;
                const Node *at;
                std::vector<Proof::term_id_t> path;
            };

            std::vector<Made> made;
        };

        [[noreturn]] void refuse(const std::string &what, const Node *at);

        // a law's terms as they are handed on. refused where the kernel would be handed something read only
        // in part, an error in this class: a function begun and never defined, or a type of no values
        LawTerms whole(LawTerms terms);

        Proof::Sort sort_of(const ValueType &type, const Node *at);
        Proof::datatype_id_t datatype_of(ComplexType *type, const Node *at);
        [[nodiscard]] Proof::term_id_t parameter(const VarDeclNode &decl, const std::string &name);

        Proof::function_id_t function_of(FunctionDeclNode *decl, const Node *at);

        // the same, none where the body cannot be read, the translation going on
        std::optional<Proof::function_id_t> read_if_readable(FunctionDeclNode *decl);

        // a `const` static: its initializer read as a function of nothing, the value it seats
        [[nodiscard]] Proof::term_id_t constant_static(StaticPropertyExprNode &node);
        [[nodiscard]] Proof::term_id_t sequence(const NodeReferenceList &list, size_t index, const Continuation *rest, Bindings env);
        [[nodiscard]] Proof::term_id_t resume(const Continuation *rest, const Bindings &env, const Node *at);

        // the function's definition once its body is read: recursion facts and its `defined$` predicate
        void close_frame(Frame &frame, Proof::term_id_t body, std::vector<DefinednessCondition> &conditions);

        // what the function being read answers from here: its result, with its written parameters as
        // `env` holds them, carried out of every loop it is inside. `result` is none for a `void` one
        [[nodiscard]] Proof::term_id_t give_back(Proof::term_id_t result, const Bindings &env, const Node *at);

        // a whole answer of the function, out of the loop being read when it is in one
        [[nodiscard]] Proof::term_id_t pass_up(Proof::term_id_t answer);

        // a loop's exit record: how it ended, the carried locals, and the function's answer
        [[nodiscard]] Proof::term_id_t exit_of(const Loop &loop, uint64_t how, const std::vector<Proof::term_id_t> &carried, Proof::term_id_t answer);

        // a loop statement and the statements after it
        [[nodiscard]] Proof::term_id_t loop(Node &statement, const NodeReferenceList &list, size_t index, const Continuation *rest, Bindings env);

        // the loop's own function, minted the first time a path reaches it
        Loop &loop_function(Node &statement, ExprNode *condition, ScopeNode *body, ScopeNode *step, const Bindings &env);

        // a `break` or `continue` of the loop being read
        [[nodiscard]] Proof::term_id_t leave(const Node &control, Bindings &env);

        // `assert` and `law::invariant`: the rest where it holds, nothing where it does not
        [[nodiscard]] Proof::term_id_t assertion(FunctionCallExprNode &call, const NodeReferenceList &list, size_t index, const Continuation *rest, Bindings env);

        // the places a call writes through, assigned what it handed back for each, and what it answers
        [[nodiscard]] Proof::term_id_t write_back(
            FunctionCallExprNode &node,
            Proof::term_id_t applied,
            std::vector<std::optional<Place>> &places,
            Bindings &env
        );

        // a call's arguments in the order codegen works them out: a value where it stands, a place resolved
        // where it stands and read once every argument is, since the callee sees what it holds then
        [[nodiscard]] Arguments arguments_of(FunctionCallExprNode &node, Bindings &env);

        // does this expression name a local, or a field or a modelled element of one
        bool names_place(ExprNode *expr) const;

        // the place an expression names, its indices worked out here and nowhere else
        [[nodiscard]] Place resolve(ExprNode *expr, Bindings &env, const Node *at);

        // what a place holds now, or what its first `depth` steps lead to
        [[nodiscard]] Proof::term_id_t read(Place &place, const Bindings &env, const Node *at);
        [[nodiscard]] Proof::term_id_t read(Place &place, size_t depth, const Bindings &env, const Node *at);

        // `place = arriving`, as what `env` binds afterwards. **every write a body makes comes through here**:
        // refused where the place goes through an address held inside a value (`AST::held_address_in`), whose
        // storage is another value's to change. `lent` for the place of an argument a call writes through
        void write(Place &place, Proof::term_id_t arriving, Bindings &env, const Node *at, bool lent = false);
        void write(Place &place, size_t depth, Proof::term_id_t arriving, Bindings &env, const Node *at);

        // why nothing here may write this local, or none: what may not run has no place in the order, and
        // what a program leaves out must leave nothing behind
        std::optional<std::string> unwritable(const VarDeclNode &root) const;

        // an operand read where `when` holds, which may not run otherwise
        [[nodiscard]] Proof::term_id_t where_run(Proof::term_id_t when, const std::function<Proof::term_id_t()> &operand);

        // a condition the program leaves out, or some build of it does: read, and refused where it writes
        [[nodiscard]] Proof::term_id_t left_out(FunctionCallExprNode &step, Bindings &env);

        // `read` outside of any function, its conditions in `take_conditions()`. false where it was refused
        bool read_loose(ExprNode &expr, const std::function<void()> &read);

        // what `bind` binds and fills, in the order it runs
        void seat_temporaries(TemporaryBindExprNode &bind, Bindings &env);

        // the temporaries of `bind` bound while `body` is read, and those names alone gone after it
        [[nodiscard]] Proof::term_id_t with_temporaries(
            TemporaryBindExprNode &bind,
            Bindings &env,
            const std::function<Proof::term_id_t()> &body
        );

        // what a loop with this condition may make smaller each round, for the builder to try
        std::vector<Proof::term_id_t> measure_candidates(Proof::term_id_t test);
        // a sum or difference with a literal, read as its other side
        [[nodiscard]] Proof::term_id_t without_constant_addend(Proof::term_id_t term) const;
        bool total_over(Proof::term_id_t term, const std::set<Proof::term_id_t> &vars) const;
        std::vector<Proof::term_id_t> entry_facts_at(const Loop &loop, const Bindings &env) const;

        // a round of `loop` with `holds` in place of each call to its next round and `true` wherever it
        // ends or stops: what a stage claims. none where a call to the next round is not where a round ends
        std::optional<Proof::term_id_t> kept_by_round(Proof::term_id_t round, const Loop &loop, Proof::term_id_t holds);

        [[nodiscard]] Proof::term_id_t value(ExprNode *expr, Bindings &env);

        // `path -> guard` into the current sink. a guard that is already true costs nothing
        void require(
            Proof::term_id_t guard,
            const Node *at,
            const std::string &what,
            DefinednessKind kind = DefinednessKind::t_operation,
            std::optional<TokenSpan> stated = std::nullopt
        );
        void require(DefinednessCondition condition);
        [[nodiscard]] Proof::term_id_t path_term() const;

        // what keeps `/ % << >>` defined over these operands, required where it is reached
        void require_defined(Proof::Op op, Proof::term_id_t left, Proof::term_id_t right, const Node *at);

        // is a count, read at its own type, below the width of the value it shifts
        static constexpr const char *k_shift_too_far = "a shift by the width of the value or more";
        Proof::term_id_t shift_in_range(Proof::term_id_t count, const Proof::Sort &shifted);

        // a value of nothing, for a path that stops the program
        [[nodiscard]] Proof::term_id_t unreachable(const Proof::Sort &sort);

        // a value whose evaluation may not end or may stop: it reaches a loop, a recursion nothing
        // bounds, a stop, or a function still being read
        bool may_lack_value(Proof::term_id_t term);
        bool function_may_lack_value(Proof::function_id_t function);
        bool operation_may_lack_value(const Proof::Term &node) const;

        // does this reach a function that may lack a value where no condition of it says so, one of a cycle among
        // them: nothing may be concluded from such a term having none
        bool lacks_unsaid(Proof::term_id_t term) const;

        // a value's case, by its constructor
        typedef std::pair<Proof::term_id_t, size_t> Case;

        // the case a condition holding, or not holding, leaves the value it matches
        std::optional<Case> case_of(Proof::term_id_t condition, bool holds = true) const;

        // the cases whose fields `term` reads outside an arm or a branch that has already found them: a
        // field of another case has no value
        const std::set<Case> &open_cases(Proof::term_id_t term);

        // the fields of the case `term` is a field of, which have a value where it has one: `term` alone
        // where it is none
        std::vector<Proof::term_id_t> valued_with(Proof::term_id_t term);

        // the same, less those `path` found
        bool reads_open_case(Proof::term_id_t term, const std::vector<Proof::term_id_t> &path);

        // `rest` with `evaluated` owed a value where the rest might not read it: the program
        // evaluated it, so a value it lacks is the rest's too
        [[nodiscard]] Proof::term_id_t owing(Proof::term_id_t evaluated, Proof::term_id_t rest);

        // `result` with each argument owed a value it may not read
        [[nodiscard]] Proof::term_id_t owing_all(const std::vector<Proof::term_id_t> &evaluated, Proof::term_id_t result);

        // a term made in the body being read, which `close_frame` refuses to see dropped
        [[nodiscard]] Proof::term_id_t made_here(Proof::term_id_t term, const Node *at);
        // is `wanted` worked out on every way through `in` that begins with `path`. a way that ends in a stop
        // has no value to lose
        bool worked_out_after(Proof::term_id_t in, Proof::term_id_t wanted, const std::vector<Proof::term_id_t> &path);
        void refuse_dropped(const Frame &frame, Proof::term_id_t body);
        std::vector<Proof::term_id_t> changed_bindings(const Bindings &before, const Bindings &after) const;
        [[nodiscard]] Proof::term_id_t owing_values(const std::vector<Proof::term_id_t> &evaluated, const std::function<Proof::term_id_t()> &rest);

        // what is left of `count` past `from`, `count` itself from the start
        [[nodiscard]] Proof::term_id_t left_after(Proof::term_id_t count, Proof::term_id_t from);

        // `value` where `holds`, no value elsewhere: a model operation's bound, which the kernel then owes
        // as it owes a divisor
        [[nodiscard]] Proof::term_id_t guarded(Proof::term_id_t holds, Proof::term_id_t value, const Node *at, const std::string &what);

        // a value of a datatype nothing is known of, the same one at each read
        [[nodiscard]] Proof::term_id_t unknown_value(const Proof::Sort &sort);

        // what codegen zero-fills a struct with
        [[nodiscard]] Proof::term_id_t zero_of(const Proof::Sort &sort, const Node *at);

        // a path that reaches a call stopping the program in every build: a value of none, owed false
        void require_stop(const Node *at);

        // the call that does, what it is handed read as any expression is: that runs before it stops
        [[nodiscard]] Proof::term_id_t stop(FunctionCallExprNode &call, Bindings env, const Proof::Sort &answer);

        // an expression that runs where nobody asks what it makes: refused where it could reach a value but
        // through what it is handed, and a message of any shape but that is fine
        void worked_out(ExprNode *expr, Bindings &env);

        // a value that names storage is read as what it named where it was made: refused where a write to
        // that storage comes before its last read, which `AST::LiveBorrows` answers for the whole body
        void refuse_stale_borrows(const FunctionDeclNode &decl);

        // a value at a destination of another integer type, widened or narrowed as codegen's coerce_value does
        [[nodiscard]] Proof::term_id_t arrive(Proof::term_id_t term, const ValueType &destination, const Node *at);
        [[nodiscard]] Proof::term_id_t call(FunctionCallExprNode &node, Bindings &env);

        // `law::defined(e)`: a carrier's domain predicate where `e` calls one, else `e` equal to itself
        [[nodiscard]] Proof::term_id_t defined_of(FunctionCallExprNode &node, Bindings &env);
        [[nodiscard]] Proof::term_id_t match(MatchExprNode &node, Bindings &env);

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

            // one element appended, below the top of the length's sort: what `push` is
            Proof::function_id_t grow = 0;
        };

        // what holds of a sequence: as handed, the same without what a type states of itself, `fits` where
        // every round keeps it, or nothing
        enum class Held
        {
            t_as_handed,
            t_in_memory,
            t_fitting,
            t_nothing,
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
        Proof::function_id_t first_function();
        const CursorModel &cursor_model(const Proof::Sort &element);
        const SequenceModel &sequence_model(const Proof::Sort &element);
        const FixedModel &fixed_model(const Proof::Sort &element, uint64_t length, const Node *at);
        const WindowModel &window_model(const Proof::Sort &element);

        // what every sequence, slice and cursor a program holds satisfies, as premises over a law's or a loop's
        // parameter, through every field of a struct: what `held` says of it. a value handed as it was also
        // keeps its struct's invariants
        std::vector<Proof::term_id_t> window_invariant(Proof::term_id_t window, Held held = Held::t_as_handed);

        // what `law::fits` states of a value: every sequence in it is one a program can hold
        [[nodiscard]] Proof::term_id_t fits_in_memory(Proof::term_id_t term, const Node *at);

        // an invariant at `value`: its claim read over `$this`, each `&&` of it a term of its own. `owed`
        // requires what keeps it defined, for a claim, and refuses where it cannot be read; otherwise
        // none there
        std::vector<Proof::term_id_t> invariant_terms(FunctionDeclNode &invariant, Proof::term_id_t value, bool owed);

        // what the memberwise constructor builds from its arguments: the struct of those fields
        [[nodiscard]] Proof::term_id_t memberwise(const FunctionDeclNode &decl, const std::vector<Proof::term_id_t> &args, const Node *at);

        // what a producer owes its type's invariant: its parameters, handed as any law's, what keeps it
        // defined as premises, and the invariant of the value it makes or leaves its receiver as
        LawTerms obligation(const FunctionDeclNode &law);
        LawTerms totality(const FunctionDeclNode &law);

        // is every sequence of `after` built from `before`'s by what keeps `fits`: `push`, `pop`, a cut, a write
        bool keeps_fits(Proof::term_id_t after, Proof::term_id_t before);
        Proof::Sort length_sort() const;

        // a call of a modelled operation that leaves its container as it was
        [[nodiscard]] Proof::term_id_t model_call(FunctionCallExprNode &node, ModelOperation operation, std::vector<Proof::term_id_t> &args);

        // the call, when `expr` is one that changes its container: the statements that may hold one
        FunctionCallExprNode *effect_call(ExprNode *expr) const;

        // the container written back with the change, and what the call answers
        [[nodiscard]] Proof::term_id_t effect(FunctionCallExprNode &node, Bindings &env);

        // a long integer literal, planted as one copy of its folded elements into the array being built: the
        // pushes it was written as. false for any other call
        [[nodiscard]] bool constant_fill(FunctionCallExprNode &node, Bindings &env);

        // a `reserve` statement: the value as it was, room being memory a law is not about
        [[nodiscard]] Proof::term_id_t reserve(FunctionCallExprNode &call, const NodeReferenceList &list, size_t index, const Continuation *rest, Bindings env);

        // `whole` with the element at an index replaced, for a container that owns its elements
        [[nodiscard]] Proof::term_id_t element_replaced(
            const Place::Step &step,
            Proof::term_id_t whole,
            Proof::term_id_t arriving,
            const Node *at
        );

        // the element operator read as its container's model, refused where it could be another one
        void refuse_unstable_element(FunctionCallExprNode &element, const Node *at);

        // a modelled container's own surface that has no operation behind it: read through its body,
        // refused by name where the body cannot be read
        void refuse_unmodelled(FunctionDeclNode &decl, const Node *at);

        // the same refusal without reading: for a surface a law cannot use whatever its body does
        void refuse_unread(const FunctionDeclNode &decl, const Node *at);

        // a call in a body read over a law's carrier: refused unless it chooses its callee the same way
        // whatever type stands in the parameter's place
        void refuse_unstable_call(const FunctionCallExprNode &call, const Node *at);

        // an operation a law reads as its container's model and never through its body: refused where that
        // body calls something the container's module did not write, or could at another type
        void refuse_unstable_operation(const FunctionDeclNode &decl, const Node *at);

        // a body read over a law's carrier that asks what its type is, which differs from type to type
        void refuse_type_question(const FunctionDeclNode &decl, const Node *at);

        bool sort_holds_carrier(const Proof::Sort &sort);

        // `size<T>()` and the other type questions asked of a carrier: one value per question and carrier,
        // nothing known of it. none for any other call
        std::optional<Proof::term_id_t> carrier_query(const FunctionDeclNode &decl, const Node *at);
        ReadCache<std::string, Proof::function_id_t> _carrier_queries;

        // each modelled operation asked of, by what stands in the way of reading it so
        std::unordered_map<const FunctionDeclNode *, std::string> _unstable_operations;

        Proof::TermStore *_store;
        std::unordered_set<const FunctionDeclNode *> _opaque;
        std::unordered_set<const FunctionDeclNode *> _stated;
        ContainerModels _models;
        const CoreTypes *_core = nullptr;
        const FunctionRegistry *_registry;

        // the bodies the storage audit is in doubt of, which no law reads
        const StorageDoubts *_doubts;
        BorrowQuestions _borrows;

        // **a refusal takes back everything read since the refused thing was begun.** a type, a function or a loop
        // is entered before what is inside it is read, so that it finds itself; whatever was read meanwhile
        // may name it, and to the kernel it is then a type of no values or a function nobody knows. so one
        // begins by taking this, and one that is not `finish`ed forgets every `ReadCache` and every model since
        //
        // kept: what is asked of the program and names no term (`_written`, `_write_summaries`, the borrowing
        // types, `_unstable_operations`), the refusals themselves, and what is keyed by the id of a term, a
        // datatype or a function (`_carriers`, `_holds_carrier`, `_lacks_value`, `_function_lacks_value`,
        // `_open_cases`, `_unsaid`), since the store never gives one out again
        typedef std::array<size_t, 18> ReadMarks;

        class Beginning
        {
        public:
            explicit Beginning(LawTranslator &of);
            ~Beginning();
            Beginning(const Beginning &) = delete;
            Beginning &operator=(const Beginning &) = delete;

            void finish() { _finished = true; }

        private:
            LawTranslator &_of;
            ReadMarks _marks;
            std::optional<TextModel> _text;
            std::optional<Proof::function_id_t> _first;
            bool _finished = false;
        };

        // how far each cache of what was read has got, in one order
        ReadMarks read_marks() const;
        void forget_since(const ReadMarks &marks);

        // each carrier's datatype, and the datatypes known to hold one or not
        std::set<Proof::datatype_id_t> _carriers;
        std::unordered_map<Proof::datatype_id_t, bool> _holds_carrier;
        std::optional<LawRefusal> _refusal;
        ReadCache<const ComplexType *, Proof::datatype_id_t> _datatypes;
        ReadCache<Proof::datatype_id_t, const ComplexType *> _owners;

        // the law being read: the types it took invariants of at its parameters
        std::vector<const ComplexType *> *_assumed = nullptr;
        ReadCache<const FunctionDeclNode *, Proof::function_id_t> _functions;
        std::unordered_map<const FunctionDeclNode *, LawRefusal> _refused;

        // the static each initializer read by constant_static seats
        ReadCache<const FunctionDeclNode *, const StaticPropertyExprNode *> _seats;
        std::unordered_map<const ComplexType *, std::string> _refused_types;

        // how many types datatype_of is in the middle of
        size_t _types_begun = 0;
        std::vector<Frame> _frames;

        std::vector<Proof::term_id_t> _path;
        std::vector<DefinednessCondition> *_sink = nullptr;
        std::vector<DefinednessCondition> _loose;
        size_t _premises_in_force = 0;

        // the premises of the law being read, filled as its body's walk reaches each one
        std::vector<Proof::term_id_t> *_law_premises = nullptr;

        // what keeps each function defined, over its own parameters. a loop's function is keyed by its statement
        ReadCache<const Node *, std::vector<DefinednessCondition>> _conditions;
        ReadCache<const Node *, Loop> _loops;
        ReadCache<const FunctionDeclNode *, size_t> _loops_minted;
        std::vector<LoopLemma> _loop_lemmas;

        // each `defined$` predicate, and the function it is about
        ReadCache<Proof::function_id_t, Proof::function_id_t> _definedness;

        Reading _reading;
        std::vector<std::pair<Proof::Sort, Proof::function_id_t>> _unreachable;
        std::unordered_map<Proof::term_id_t, bool> _lacks_value;
        std::unordered_map<Proof::function_id_t, bool> _function_lacks_value;
        std::unordered_map<Proof::term_id_t, std::set<Case>> _open_cases;
        std::unordered_set<Proof::function_id_t> _unsaid;

        // the functions whose answer is being asked, outermost first, and the outermost one an answer
        // below read as provisionally total: what rests on that is not kept
        std::vector<Proof::function_id_t> _lacks_asking;
        size_t _lacks_provisional = SIZE_MAX;
        // the values the path so far evaluated whatever follows, so a value made of them owes nothing more
        std::vector<Proof::term_id_t> _established;

        // a carrier's answer its constraint says is answered only somewhere: the predicate that says where
        ReadCache<const FunctionDeclNode *, Proof::function_id_t> _domains;

        // the zero of each carrier's datatype, and of a type no value of which is zero
        ReadCache<Proof::datatype_id_t, Proof::function_id_t> _unknown_values;
        ReadCache<Proof::function_id_t, const FunctionDeclNode *> _carrier_answer_of;

        // the next call read is `law::defined`'s: its answer and what it writes, nothing put back
        bool _answer_only = false;
        std::vector<SequenceModel> _sequences;
        std::vector<FixedModel> _fixed;
        std::vector<WindowModel> _windows;
        std::vector<CursorModel> _cursors;
        std::optional<TextModel> _text;
        std::optional<Proof::function_id_t> _first;
    };
};

#endif
