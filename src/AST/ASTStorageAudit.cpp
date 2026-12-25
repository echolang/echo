#include "AST/ASTStorageAudit.h"

#include "AST/ASTBuiltin.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCast.h"
#include "AST/ASTConstFold.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTCopy.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTFile.h"
#include "AST/ASTFunctionEmission.h"
#include "AST/ASTLawCarrier.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTOperandKind.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRegion.h"
#include "AST/ASTReturnedPlace.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTSourceToken.h"
#include "AST/ASTVariadic.h"
#include "AST/ASTVisitor.h"
#include "AST/ASTZeroValue.h"
#include "AST/AssignNode.h"
#include "AST/ConstantDataExprNode.h"
#include "AST/ConstDeclNode.h"
#include "AST/ConstExprNode.h"
#include "AST/ConstIfNode.h"
#include "AST/ConstRefExprNode.h"
#include "AST/ExprNode.h"
#include "AST/ForeachNode.h"
#include "AST/ForStatementNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GenericValueExprNode.h"
#include "AST/GuardNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/LoopControlNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/NullNode.h"
#include "AST/OperatorNode.h"
#include "AST/ReleaseNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/StringInterpolationNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"
#include "Compiler/CompilerException.h"
#include "Compiler/JobCount.h"

#include <fmt/core.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{
    // what may be in a piece of storage, one bit per way of getting here
    typedef uint8_t Mask;

    constexpr Mask k_unborn = 1;
    constexpr Mask k_zero = 2;
    constexpr Mask k_whole = 4;

    // there where a tag beside it says so
    constexpr Mask k_tagged = 8;
    constexpr Mask k_moved = 16;
    constexpr Mask k_ended = 32;

    constexpr Mask k_empty = k_unborn | k_moved | k_ended;
    constexpr Mask k_owning = k_whole | k_tagged;

    // the parts of a type that are no property of it
    constexpr uint32_t k_self_part = UINT32_MAX;
    constexpr uint32_t k_every_element = UINT32_MAX - 1;
    constexpr uint32_t k_some_element = UINT32_MAX - 2;

    // an array longer than this is followed as one
    constexpr uint64_t k_followed_elements = 64;

    // how often a loop's head may grow before the audit is what is wrong
    constexpr size_t k_loop_rounds = 32;

    enum class StepKind
    {
        t_part,

        // what a borrow names, or the object behind a handle
        t_through,
    };

    struct Step
    {
        StepKind kind = StepKind::t_part;
        uint32_t part = 0;

        bool operator==(const Step &) const = default;
    };

    // a variable, or one static of a type
    struct Root
    {
        const AST::VarDeclNode *decl = nullptr;
        const AST::ComplexType *owner = nullptr;

        // a static's own, its declaration being the template's
        AST::ValueType static_type = AST::ValueType::make_unknown();

        AST::ValueType type() const {
            return owner == nullptr && decl->has_type() ? decl->type() : static_type;
        }

        bool operator==(const Root &other) const {
            return decl == other.decl && owner == other.owner;
        }
    };

    struct Place
    {
        Root root;
        std::vector<Step> steps;

        // the type of the storage it names
        AST::ValueType type = AST::ValueType::make_unknown();

        bool is_known() const { return root.decl != nullptr; }
    };

    struct CellPart;

    struct Cell
    {
        Mask mask = k_whole;

        // filled once they stopped being alike
        std::vector<CellPart> parts;

        // the storage behind it, where something was done to that
        std::vector<Cell> beyond;

        // the statement that emptied it
        uint32_t emptied_at = 0;

        Cell *part(uint32_t id);
        const Cell *part(uint32_t id) const { return const_cast<Cell *>(this)->part(id); }

        void set(Mask now);
    };

    // a pair would need `Cell` whole while it is being declared
    struct CellPart
    {
        uint32_t id;
        Cell cell;
    };

    Cell *Cell::part(uint32_t id)
    {
        for (CellPart &one : parts) {
            if (one.id == id) {
                return &one.cell;
            }
        }

        return nullptr;
    }

    void Cell::set(Mask now)
    {
        mask = now;
        parts.clear();
        beyond.clear();
    }

    // a cell per root there is, found by the number the audit gave it. a branch copies it, so what no way
    // touched is shared
    class State
    {
    public:
        const Cell *find(size_t slot) const
        {
            const size_t page = slot / k_page_cells;
            return page < _pages.size() && _pages[page] != nullptr && (*_pages[page])[slot % k_page_cells].has_value()
                ? &*(*_pages[page])[slot % k_page_cells]
                : nullptr;
        }

        // the cell to write to, made where there is none
        std::optional<Cell> &at(size_t slot)
        {
            const size_t page = slot / k_page_cells;

            if (page >= _pages.size()) {
                _pages.resize(page + 1);
            }

            if (_pages[page] == nullptr) {
                _pages[page] = std::make_shared<Page>();
            }
            else if (_pages[page].use_count() > 1) {
                _pages[page] = std::make_shared<Page>(*_pages[page]);
            }

            return (*_pages[page])[slot % k_page_cells];
        }

        size_t slots() const { return _pages.size() * k_page_cells; }

        // the first slot behind `slot` whose page is another one in `other`
        size_t next_apart(const State &other, size_t slot) const
        {
            while (slot % k_page_cells == 0 && slot < std::max(slots(), other.slots())
                && page_of(slot) == other.page_of(slot)) {
                slot += k_page_cells;
            }

            return slot;
        }

    private:
        static constexpr size_t k_page_cells = 16;
        typedef std::array<std::optional<Cell>, k_page_cells> Page;

        const Page *page_of(size_t slot) const
        {
            return slot / k_page_cells < _pages.size() ? _pages[slot / k_page_cells].get() : nullptr;
        }

        std::vector<std::shared_ptr<Page>> _pages;
    };

    enum class ValueKind
    {
        t_none,

        // nothing anybody has to end
        t_plain,

        // a literal or a `null` of a type that owns
        t_free,

        // an owner nobody has yet
        t_owned,

        // the bytes of an owner that stays where it is
        t_lent,

        // the same, whose owner is gone by now
        t_stale,

        t_address,
    };

    struct Value
    {
        ValueKind kind = ValueKind::t_none;
        Place place;
        AST::ExprNode *origin = nullptr;

        // the place an owner was handed over from
        Place from = {};
    };

    // a path that leaves, and what it carries out
    struct LoopExits
    {
        size_t locals = 0;
        size_t in_flight = 0;
        std::optional<State> broke;
        std::optional<State> continued;
    };

    // a literal of any width, as the bits it is written with
    std::optional<uint64_t> written_number(const AST::ExprNode &expr)
    {
        if (expr.get_node_type() != AST::NodeType::n_literal_int) {
            return std::nullopt;
        }

        const AST::ConstFoldResult folded = AST::const_fold(&expr);
        return folded.is_folded() ? std::optional<uint64_t>(folded.bits) : std::nullopt;
    }

    bool is_emitted(const AST::FunctionDeclNode &fn)
    {
        return fn.body != nullptr && AST::emission_has_body(AST::function_emission_kind(&fn)) && !AST::body_is_dormant(fn);
    }

    class StorageAudit : public AST::Visitor
    {
    public:
        AST::StorageAccount account;

        StorageAudit(const AST::CoreTypes &core, AST::StorageDoubt doubt) : _core(core), _doubt(doubt) {}

        void run_function(AST::FunctionDeclNode &fn);
        void run_root(AST::ScopeNode &root, AST::File &file, AST::Module &module);

        void visitScope(AST::ScopeNode &node) override;
        void visitTypeCast(AST::TypeCastNode &node) override;
        void visitVarDecl(AST::VarDeclNode &node) override;
        void visitVarRef(AST::VarRefNode &node) override { read_place(node); }
        void visitLiteralFloatExpr(AST::LiteralFloatExprNode &) override { answer(ValueKind::t_plain); }
        void visitLiteralIntExpr(AST::LiteralIntExprNode &) override { answer(ValueKind::t_plain); }
        void visitLiteralBoolExpr(AST::LiteralBoolExprNode &) override { answer(ValueKind::t_plain); }
        void visitLiteralStringExpr(AST::LiteralStringExprNode &) override { answer(ValueKind::t_free); }
        void visit_static_property(AST::StaticPropertyExprNode &node) override { read_place(node); }
        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override;
        void visit_addr_of_expr(AST::AddrOfExprNode &node) override;
        void visit_deref_expr(AST::DerefExprNode &node) override;
        void visit_class_alloc_expr(AST::ClassAllocExprNode &) override { answer(ValueKind::t_owned); }
        void visit_retain_expr(AST::RetainExprNode &node) override;
        void visit_strong_expr(AST::StrongExprNode &node) override;
        void visit_guard(AST::GuardNode &node) override;
        void visit_null_coalesce(AST::NullCoalesceExprNode &node) override;
        void visit_optional_chain(AST::OptionalChainExprNode &node) override;
        void visit_chain_base(AST::ChainBaseNode &node) override { read_place(node); }
        void visit_closure_expr(AST::ClosureExprNode &node) override;
        void visit_indirect_call_expr(AST::IndirectCallExprNode &node) override;
        void visit_function_ref_expr(AST::FunctionRefExprNode &) override { answer(ValueKind::t_free); }
        void visit_constant_data_expr(AST::ConstantDataExprNode &) override { answer(ValueKind::t_plain); }
        void visit_instanceof_expr(AST::InstanceOfExprNode &node) override;
        void visit_temporary_bind(AST::TemporaryBindExprNode &node) override;
        void visit_match(AST::MatchExprNode &node) override;
        void visit_release(AST::ReleaseNode &node) override;
        void visit_index_expr(AST::IndexExprNode &node) override { read_place(node); }
        void visitBinaryExpr(AST::BinaryExprNode &node) override;
        void visitUnaryExpr(AST::UnaryExprNode &node) override;
        void visitNull(AST::NullNode &) override { answer(ValueKind::t_free); }
        void visitReturn(AST::ReturnNode &node) override;
        void visitIfStatement(AST::IfStatementNode &node) override;
        void visitWhileStatement(AST::WhileStatementNode &node) override;
        void visit_for_statement(AST::ForStatementNode &node) override;
        void visit_loop_control(AST::LoopControlNode &node) override;
        void visit_assign(AST::AssignNode &node) override;
        void visitMemberAccess(AST::MemberAccessNode &node) override { read_place(node); }

        // what codegen passes over
        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}
        void visitNamespaceDecl(AST::NamespaceDeclNode &) override {}
        void visit_use_decl(AST::UseDeclNode &) override {}
        void visit_type_alias(AST::TypeAliasDeclNode &) override {}
        void visitNamespace(AST::NamespaceNode &) override {}
        void visitAttribute(AST::AttributeNode &) override {}
        void visitType(AST::TypeNode &) override {}

        // what no pass may leave behind
        void visit_const_decl(AST::ConstDeclNode &node) override { unknown_node(node); }
        void visit_string_interpolation(AST::StringInterpolationExprNode &node) override { unknown_node(node); }
        void visit_pointer_value(AST::PointerValueNode &node) override { unknown_node(node); }
        void visit_move_expr(AST::MoveExprNode &node) override { unknown_node(node); }
        void visit_const_ref(AST::ConstRefExprNode &node) override { unknown_node(node); }
        void visit_generic_value(AST::GenericValueExprNode &node) override { unknown_node(node); }
        void visit_array_literal_expr(AST::ArrayLiteralExprNode &node) override { unknown_node(node); }
        void visit_map_literal_expr(AST::MapLiteralExprNode &node) override { unknown_node(node); }
        void visitOperator(AST::OperatorNode &node) override { unknown_node(node); }
        void visit_const_if(AST::ConstIfNode &node) override { unknown_node(node); }
        void visit_const_expr(AST::ConstExprNode &node) override { unknown_node(node); }
        void visit_foreach(AST::ForeachNode &node) override { unknown_node(node); }
        void visitVar(AST::VarNode &node) override { unknown_node(node); }

    private:
        // no state where control does not get to
        std::optional<State> _state;
        std::optional<Value> _value;

        // the roots of this body, by their slot in a state
        std::vector<Root> _roots;
        std::unordered_map<const void *, std::vector<size_t>> _slots;

        std::vector<const AST::VarDeclNode *> _locals;
        std::unordered_set<const AST::VarDeclNode *> _subjects;
        std::vector<LoopExits> _loops;

        // an owner that is the caller's: the environment of a closure
        std::vector<const AST::VarDeclNode *> _lent;
        std::unordered_map<const AST::ChainBaseNode *, Place> _chains;

        // the place an operand seated in a borrow of its own names
        std::unordered_map<const AST::VarDeclNode *, Place> _seats;
        std::unordered_map<const AST::VarDeclNode *, const AST::VarDeclNode *> _made_by_flag;

        // the owners made for a reader that did not run yet
        size_t _in_flight = 0;

        // the counters of the loops that go over every element of an array, and of how many
        std::vector<std::pair<const AST::VarDeclNode *, uint64_t>> _sweeps;

        const AST::CoreTypes &_core;
        AST::FunctionDeclNode *_function = nullptr;
        const AST::File *_file = nullptr;
        uint32_t _statement = 0;

        // moves on with every call that runs a body of the program's, or one of the library's that may write to
        // a container it is lent
        uint32_t _clock = 0;

        // when a `?->` asked, and does what it found lie behind an address
        struct Asked
        {
            uint32_t at = 0;
            bool is_behind = false;
        };

        std::unordered_map<const AST::ChainBaseNode *, Asked> _asked;

        // a body somebody wrote. what the library does with its own blocks is its own
        bool _is_written = false;

        const AST::StorageDoubt _doubt;

        // what a statement made for itself, which no program has a name for
        std::unordered_set<const AST::VarDeclNode *> _made;

        std::unordered_map<const AST::ComplexType *, bool> _owns;
        std::unordered_map<AST::ValueType, std::vector<uint32_t>> _parts;

        // --- the types ---

        bool owns(const AST::ValueType &type);

        // the pieces of a value that end apart from each other, empty for one that ends in one step
        const std::vector<uint32_t> &parts_of(const AST::ValueType &type);
        std::vector<uint32_t> find_parts(const AST::ValueType &type);
        static AST::ValueType type_of_part(const AST::ValueType &type, uint32_t part);
        static AST::ValueType type_through(const AST::ValueType &type);
        static bool is_guarded(const AST::ValueType &type);

        // --- the state ---

        Mask missing_mask(const Root &root);
        size_t slot_of(const Root &root);
        const Cell *find(const State &state, const Root &root) { return state.find(slot_of(root)); }
        Cell &cell_of(const Root &root);
        void erase(State &state, const Root &root);

        // what may be at a place, every part of it counted. `at` is when it was emptied
        Mask mask_at(const Place &place, uint32_t *emptied_at = nullptr);
        // of all of a value, whose own tag says of its payloads whether they are there
        static bool lies_in(const Place &place, const Place &whole);
        static Mask whole_mask(const Cell &cell, const AST::ValueType &type);
        static void fill_zeroes(Cell &cell);
        static uint32_t first_emptied(const Cell &cell);
        static void forget_unborn(Cell &cell);

        // what is done to a cell, its type, and whether it is sure to be this one
        typedef std::function<void(Cell &, const AST::ValueType &, bool)> Change;

        void change(const Place &place, const Change &apply);
        void change_from(Cell &cell, const AST::ValueType &type, const std::vector<Step> &steps, size_t at, const Change &apply);

        void unfold(Cell &cell, const AST::ValueType &type);
        static Mask inherited(Mask mask, const AST::ValueType &type, const Step &step);

        static void join_cells(Cell &into, const Cell &other, StorageAudit &audit, const AST::ValueType &type);
        void join(std::optional<State> &into, const std::optional<State> &other);
        static bool same(const State &a, const State &b);
        static bool same(const Cell &a, const Cell &b);

        // --- the effects ---

        void look(const Place &place, const AST::Node &at);
        void take(const Place &place, const AST::Node &at);
        void end(const Place &place, const AST::Node &at);
        void fill(const Place &place, const AST::Node &at);

        // the storage of a local goes, or its scope does
        void leave(const AST::VarDeclNode &decl, const AST::Node *at, bool forget = true);
        // the locals behind `from` that end here, those of a match that end further out set before them
        size_t keep_subjects(size_t from);
        void leave_all(size_t from, const AST::Node *at, bool forget);

        void leave_function(const AST::Node *at);

        // a way out in the middle of an expression has nobody to end what was made for the rest of it
        void expect_none_waiting(size_t from, const AST::Node &at);

        // what a borrow or a handle still names has to be there
        void expect_nothing_missing(const Cell &cell, const AST::ValueType &type, const std::string &spelled, const AST::Node *at);

        // --- the walk ---

        void run(AST::ScopeNode &body, const std::vector<AST::VarDeclNode *> &parameters);

        void answer(ValueKind kind) { _value = Value{kind, {}, nullptr}; }
        void answer_of_type(const AST::ValueType &answered);
        Value evaluate(AST::ExprNode *expr);

        // the storage an expression names. no root where it is nobody's this body knows
        Place locate(AST::ExprNode &expr);
        Place behind(Place place);
        void read_place(AST::ExprNode &expr);

        // the place a chain of calls answered a borrow of, by what their bodies return
        Place place_a_call_named(AST::ExprNode &expr);

        // the reader keeps the value, or only looks at it
        void keep(const Value &value, const AST::ValueType &type, const AST::Node &at);
        void only_look(const Value &value, const AST::Node &at, bool compares_bytes = false);

        // may the storage this names move, or end, while other code runs: it is an element, or a field of an object
        bool was_behind(const AST::ChainBaseNode &marker) const;
        bool lies_behind(AST::ExprNode *expr) const;
        bool may_be_replaced(AST::ExprNode &callee, const std::vector<AST::ExprNode *> &arguments);
        uint32_t asked_at(AST::ExprNode *expr, uint32_t otherwise) const;
        void run_code(const AST::FunctionDeclNode &callee);

        // it was found at `since`, and is gone through now
        void expect_still_there(AST::ExprNode &expr, uint32_t since);

        void call_arguments(AST::ExprNode &call, std::vector<AST::ExprNode *> &arguments, size_t held_before);
        void statements(AST::NodeReferenceList &list);
        void statement(AST::Node &node);
        void declare(AST::VarDeclNode &node, bool is_seat = false);

        // what its storage starts as, where its scope begins
        void seat(const AST::VarDeclNode &node);
        void loop(AST::ExprNode *condition, AST::ScopeNode *body, AST::ScopeNode *step);
        bool sweep(AST::ExprNode &condition, AST::ScopeNode &body);
        void assume(AST::ExprNode &condition, bool holds);

        // that a value is, or is not, in this case, and an optional there or not
        void choose_case(const Place &holder, std::optional<int64_t> discriminant, bool holds);

        void unknown_node(AST::Node &node);
        void fault(const std::string &what, const AST::Node *at);

        // what may be wrong, and need not be
        void doubt(const std::string &what, const AST::ExprNode &at);

        // storage only this statement's own temporary leads to, so nothing that runs beside it can move it
        bool is_out_of_reach(AST::ExprNode &place, bool with_its_elements = false) const;
        enum class Through
        {
            // its own bytes, and what a container in them keeps
            t_itself,

            // a field in the bytes of an object, which stay where they are for as long as the slot holds it
            t_field,
            t_object,
            t_window,
        };

        bool is_only_there(const AST::VarDeclNode &made, Through through) const;
        bool keeps_its_elements(const AST::ValueType &type) const;
        std::string spell(const Place &place) const;
        static const char *describe(Mask mask);
    };
}

// ----------------------------------------------------------------------------
// the types

bool StorageAudit::owns(const AST::ValueType &type)
{
    if (type.is_inline_array()) {
        // one of no elements holds nothing
        return type.bound_array_length() != uint64_t{0} && owns(type.array_element());
    }

    if (!type.has_complex_type()) {
        return AST::needs_destruction(type);
    }

    if (const auto found = _owns.find(type.get_complex_type()); found != _owns.end()) {
        return found->second;
    }

    const bool answer = AST::needs_destruction(type);
    _owns.emplace(type.get_complex_type(), answer);
    return answer;
}

bool StorageAudit::is_guarded(const AST::ValueType &type)
{
    const AST::ComplexType *layout = type.has_complex_type() ? type.get_complex_type() : nullptr;
    return layout != nullptr && (layout->is_optional || layout->is_enum_kind());
}

const std::vector<uint32_t> &StorageAudit::parts_of(const AST::ValueType &type)
{
    const auto known = _parts.find(type);
    return known != _parts.end() ? known->second : _parts.emplace(type, find_parts(type)).first->second;
}

std::vector<uint32_t> StorageAudit::find_parts(const AST::ValueType &type)
{
    std::vector<uint32_t> parts;

    if (type.is_inline_array()) {
        const std::optional<uint64_t> length = type.bound_array_length();

        if (length.has_value() && *length <= k_followed_elements) {
            for (uint32_t i = 0; i < *length; i++) {
                parts.push_back(i);
            }
        }

        return parts;
    }

    const AST::ComplexType *layout = type.has_complex_type() ? type.get_complex_type() : nullptr;

    if (layout == nullptr || type.is_interface()) {
        return parts;
    }

    for (size_t i = 0; i < layout->property_count(); i++) {
        if (owns(layout->get_property_type(i))) {
            parts.push_back(static_cast<uint32_t>(i));
        }
    }

    // a payload in a cell of its own is one more thing to give back, whatever is in it
    for (const AST::ComplexType::EnumCase &entry : layout->enum_cases()) {
        const auto is_in_it = [&](uint32_t part) {
            return part >= entry.first_payload_property && part < entry.first_payload_property + entry.payload_field_count;
        };

        if (entry.is_indirect && std::none_of(parts.begin(), parts.end(), is_in_it)) {
            parts.push_back(static_cast<uint32_t>(entry.first_payload_property));
        }
    }

    // a destructor with nothing beside it is the whole of the teardown
    if (AST::find_destructor(layout) != nullptr && AST::properties_need_destruction(layout)) {
        parts.push_back(k_self_part);
    }

    return parts;
}

AST::ValueType StorageAudit::type_of_part(const AST::ValueType &type, uint32_t part)
{
    if (part == k_self_part) {
        return AST::ValueType::make_unknown();
    }

    if (type.is_inline_array()) {
        return type.array_element();
    }

    return type.has_complex_type() && type.get_complex_type()->has_property(part)
        ? type.get_complex_type()->get_property_type(part)
        : AST::ValueType::make_unknown();
}

AST::ValueType StorageAudit::type_through(const AST::ValueType &type)
{
    return type.is_pointer() ? type.pointee() : type;
}

// ----------------------------------------------------------------------------
// the state

Mask StorageAudit::missing_mask(const Root &root)
{
    if (root.owner != nullptr || !root.decl->has_type() || !owns(root.decl->type())) {
        return k_whole;
    }

    return k_unborn;
}

size_t StorageAudit::slot_of(const Root &root)
{
    std::vector<size_t> &known = _slots[root.decl];

    for (const size_t slot : known) {
        if (_roots[slot] == root) {
            return slot;
        }
    }

    known.push_back(_roots.size());
    _roots.push_back(root);
    return known.back();
}

Cell &StorageAudit::cell_of(const Root &root)
{
    std::optional<Cell> &cell = _state->at(slot_of(root));

    if (!cell.has_value()) {
        cell.emplace();
        cell->mask = missing_mask(root);
    }

    return *cell;
}

void StorageAudit::erase(State &state, const Root &root)
{
    if (find(state, root) != nullptr) {
        state.at(slot_of(root)).reset();
    }
}

Mask StorageAudit::whole_mask(const Cell &cell, const AST::ValueType &type)
{
    if (cell.parts.empty()) {
        return cell.mask;
    }

    Mask found = 0;

    for (const auto &[id, part] : cell.parts) {
        found |= whole_mask(part, type_of_part(type, id));
    }

    return is_guarded(type) && (found & k_tagged) != 0 ? (found & ~k_tagged) | k_whole : found;
}

void StorageAudit::fill_zeroes(Cell &cell)
{
    if ((cell.mask & k_zero) != 0) {
        cell.mask |= k_whole;
    }

    for (auto &[id, part] : cell.parts) {
        fill_zeroes(part);
    }
}

void StorageAudit::forget_unborn(Cell &cell)
{
    cell.mask &= ~k_unborn;

    for (auto &[id, part] : cell.parts) {
        forget_unborn(part);
    }
}

Mask StorageAudit::inherited(Mask mask, const AST::ValueType &type, const Step &step)
{
    if (step.kind == StepKind::t_through) {
        const Mask gone = mask & k_empty;
        return gone != 0 ? gone : k_whole;
    }

    return is_guarded(type) && (mask & k_whole) != 0 ? (mask & ~k_whole) | k_tagged : mask;
}

uint32_t StorageAudit::first_emptied(const Cell &cell)
{
    uint32_t when = (cell.mask & k_empty) != 0 ? cell.emptied_at : UINT32_MAX;

    for (const auto &[id, part] : cell.parts) {
        when = std::min(when, first_emptied(part));
    }

    return when;
}

Mask StorageAudit::mask_at(const Place &place, uint32_t *emptied_at)
{
    std::vector<const Cell *> cells;
    const Cell *root = find(*_state, place.root);
    Mask mask = root != nullptr ? root->mask : missing_mask(place.root);
    uint32_t when = root != nullptr ? root->emptied_at : 0;
    AST::ValueType type = place.root.type();

    if (root != nullptr) {
        cells.push_back(root);
    }

    for (const Step &step : place.steps) {
        std::vector<const Cell *> next;
        Mask reached = 0;
        bool is_part = false;

        for (const Cell *cell : cells) {
            if (step.kind == StepKind::t_through) {
                if (!cell->beyond.empty()) {
                    next.push_back(&cell->beyond.front());
                    is_part = true;
                    continue;
                }
            }
            else if (!cell->parts.empty()) {
                is_part = true;

                for (const auto &[id, part] : cell->parts) {
                    if (id == step.part || (type.is_inline_array() && step.part >= k_some_element && step.part != k_self_part)) {
                        next.push_back(&part);
                    }
                }

                continue;
            }

            reached |= cell->mask;
            when = std::max(when, cell->emptied_at);
        }

        for (const Cell *cell : next) {
            when = std::max(when, cell->emptied_at);
        }

        // a part that owns nothing has no cell, and is there with whatever holds it
        if (is_part && next.empty() && reached == 0) {
            if (emptied_at != nullptr) {
                *emptied_at = 0;
            }

            return k_whole;
        }

        const Mask above = is_part ? reached : mask;
        mask = above != 0 || !is_part ? inherited(above, type, step) : 0;

        for (const Cell *cell : next) {
            mask |= cell->mask;
        }

        cells = std::move(next);
        type = step.kind == StepKind::t_through ? type_through(type) : type_of_part(type, step.part);
    }

    if (emptied_at != nullptr) {
        uint32_t first = UINT32_MAX;

        for (const Cell *cell : cells) {
            first = std::min(first, first_emptied(*cell));
        }

        *emptied_at = first != UINT32_MAX ? first : when;
    }

    Mask found = 0;

    for (const Cell *cell : cells) {
        found |= whole_mask(*cell, type);
    }

    return cells.empty() ? mask : found;
}

void StorageAudit::unfold(Cell &cell, const AST::ValueType &type)
{
    if (!cell.parts.empty()) {
        return;
    }

    for (const uint32_t id : parts_of(type)) {
        Cell part;
        part.mask = id == k_self_part ? cell.mask : inherited(cell.mask, type, Step{StepKind::t_part, id});
        part.emptied_at = cell.emptied_at;
        cell.parts.push_back({ id, std::move(part) });
    }
}

void StorageAudit::change_from(
    Cell &cell,
    const AST::ValueType &type,
    const std::vector<Step> &steps,
    size_t at,
    const Change &apply
)
{
    if (at == steps.size()) {
        apply(cell, type, true);
        return;
    }

    const Step &step = steps[at];

    if (step.kind == StepKind::t_through) {
        if (cell.beyond.empty()) {
            Cell behind;
            behind.mask = inherited(cell.mask, type, step);
            cell.beyond.push_back(std::move(behind));
        }

        change_from(cell.beyond.front(), type_through(type), steps, at + 1, apply);
        return;
    }

    if (type.is_inline_array() && parts_of(type).empty()) {
        // followed as one, so nothing is sure of any
        if (step.part == k_every_element) {
            change_from(cell, type.array_element(), steps, at + 1, apply);
        }

        return;
    }

    unfold(cell, type);

    for (auto &[id, part] : cell.parts) {
        if (type.is_inline_array() && step.part == k_some_element) {
            Cell changed = part;
            change_from(changed, type_of_part(type, id), steps, at + 1, [&](Cell &one, const AST::ValueType &of, bool) {
                apply(one, of, false);
            });
            join_cells(part, changed, *this, type_of_part(type, id));
        }
        else if (id == step.part || (type.is_inline_array() && step.part == k_every_element)) {
            change_from(part, type_of_part(type, id), steps, at + 1, apply);
        }
    }

    // alike again
    const bool alike = std::all_of(cell.parts.begin(), cell.parts.end(), [&](const auto &entry) {
        return entry.cell.parts.empty() && entry.cell.beyond.empty() && entry.cell.mask == cell.parts.front().cell.mask;
    });

    // a struct that lost every owner in it still has its other fields
    if (alike && type.is_inline_array() && !cell.parts.empty()) {
        const Mask now = cell.parts.front().cell.mask;

        cell.emptied_at = cell.parts.front().cell.emptied_at;
        cell.mask = now;
        cell.parts.clear();
    }
}

void StorageAudit::change(const Place &place, const Change &apply)
{
    change_from(cell_of(place.root), place.root.type(), place.steps, 0, apply);
}

void StorageAudit::join_cells(Cell &into, const Cell &other, StorageAudit &audit, const AST::ValueType &type)
{
    if (into.parts.empty() && other.parts.empty()) {
        into.mask |= other.mask;
    }
    else {
        Cell unfolded;
        const Cell *right = &other;

        if (other.parts.empty()) {
            unfolded.mask = other.mask;
            unfolded.emptied_at = other.emptied_at;
            audit.unfold(unfolded, type);
            right = &unfolded;
        }

        audit.unfold(into, type);

        for (auto &[id, part] : into.parts) {
            if (const Cell *twin = right->part(id)) {
                join_cells(part, *twin, audit, type_of_part(type, id));
            }
        }
    }

    // a hole on one way is a hole
    if (into.emptied_at != other.emptied_at) {
        into.emptied_at = 0;
    }

    if (!into.beyond.empty() || !other.beyond.empty()) {
        const AST::ValueType behind = type_through(type);
        Cell left;
        Cell right;
        left.mask = inherited(into.mask, type, Step{StepKind::t_through, 0});
        right.mask = inherited(other.mask, type, Step{StepKind::t_through, 0});

        if (!into.beyond.empty()) {
            left = into.beyond.front();
        }

        if (!other.beyond.empty()) {
            right = other.beyond.front();
        }

        join_cells(left, right, audit, behind);
        into.beyond.assign(1, std::move(left));
    }
}

void StorageAudit::join(std::optional<State> &into, const std::optional<State> &other)
{
    if (!other.has_value()) {
        return;
    }

    if (!into.has_value()) {
        into = other;
        return;
    }

    const size_t slots = std::max(into->slots(), other->slots());

    for (size_t slot = into->next_apart(*other, 0); slot < slots; slot = into->next_apart(*other, slot + 1)) {
        const Cell *left = into->find(slot);
        const Cell *right = other->find(slot);

        if (left == right || (left != nullptr && right != nullptr && same(*left, *right))) {
            continue;
        }

        Cell absent;
        absent.mask = missing_mask(_roots[slot]);
        const Cell twin = right != nullptr ? *right : absent;
        std::optional<Cell> &cell = into->at(slot);

        if (!cell.has_value()) {
            cell = std::move(absent);
        }

        join_cells(*cell, twin, *this, _roots[slot].type());
    }
}

bool StorageAudit::same(const Cell &a, const Cell &b)
{
    if (a.parts.empty() != b.parts.empty() || a.beyond.size() != b.beyond.size() || a.emptied_at != b.emptied_at
        || (a.parts.empty() && a.mask != b.mask)) {
        return false;
    }

    for (const auto &[id, part] : a.parts) {
        const Cell *twin = b.part(id);

        if (twin == nullptr || !same(part, *twin)) {
            return false;
        }
    }

    return a.beyond.empty() || same(a.beyond.front(), b.beyond.front());
}

bool StorageAudit::same(const State &a, const State &b)
{
    const size_t slots = std::max(a.slots(), b.slots());

    for (size_t slot = a.next_apart(b, 0); slot < slots; slot = a.next_apart(b, slot + 1)) {
        const Cell *left = a.find(slot);
        const Cell *right = b.find(slot);

        if (left != right && (left == nullptr || right == nullptr || !same(*left, *right))) {
            return false;
        }
    }

    return true;
}

// ----------------------------------------------------------------------------
// the effects

const char *StorageAudit::describe(Mask mask)
{
    if ((mask & k_moved) != 0) {
        return "was handed over";
    }

    if ((mask & k_ended) != 0) {
        return "was ended";
    }

    if ((mask & k_unborn) != 0) {
        return "was never filled";
    }

    return "is there only where its tag says so";
}

void StorageAudit::look(const Place &place, const AST::Node &at)
{
    if (!_state.has_value() || !place.is_known()) {
        return;
    }

    uint32_t emptied_at = 0;
    const Mask mask = mask_at(place, &emptied_at);

    if ((mask & k_empty) == 0) {
        return;
    }

    // the bytes a value was handed over from are there until the statement is done
    if (!owns(place.type) && emptied_at == _statement && (mask & k_empty) == k_moved) {
        return;
    }

    fault(fmt::format("'{}' is read and {}", spell(place), describe(mask & k_empty)), &at);
}

void StorageAudit::take(const Place &place, const AST::Node &at)
{
    if (!_state.has_value()) {
        return;
    }

    if (!place.is_known()) {
        fault("something is handed over out of storage this body does not know", &at);
        return;
    }

    if (const Mask bad = mask_at(place) & (k_empty | k_tagged)) {
        fault(fmt::format("'{}' is handed over and {}", spell(place), describe(bad)), &at);
    }

    change(place, [&](Cell &cell, const AST::ValueType &, bool is_sure) {
        cell.set(is_sure ? k_moved : cell.mask | k_moved);
        cell.emptied_at = _statement;
    });
}

void StorageAudit::end(const Place &place, const AST::Node &at)
{
    if (!_state.has_value() || !place.is_known()) {
        return;
    }

    if (const Mask bad = mask_at(place) & (k_empty | k_tagged)) {
        fault(fmt::format("'{}' is ended and {}", spell(place), describe(bad)), &at);
    }

    change(place, [&](Cell &cell, const AST::ValueType &type, bool is_sure) {
        if (!cell.beyond.empty()) {
            expect_nothing_missing(cell.beyond.front(), type_through(type), spell(place), &at);
        }

        cell.set(is_sure ? k_ended : cell.mask | k_ended);
        cell.emptied_at = _statement;
    });
}

void StorageAudit::fill(const Place &place, const AST::Node &at)
{
    if (!_state.has_value() || !place.is_known()) {
        return;
    }

    if ((mask_at(place) & k_owning) != 0) {
        fault(fmt::format("'{}' is filled again while it owns something", spell(place)), &at);
    }

    change(place, [&](Cell &cell, const AST::ValueType &, bool) {
        cell.set(k_whole);
        cell.emptied_at = 0;
    });
}

void StorageAudit::expect_nothing_missing(
    const Cell &cell,
    const AST::ValueType &type,
    const std::string &spelled,
    const AST::Node *at
)
{
    if (const Mask bad = whole_mask(cell, type) & k_empty) {
        fault(fmt::format("a part of what '{}' names {} and stays behind", spelled, describe(bad)), at);
    }

    const auto behind = [&](const Cell &one, const AST::ValueType &of) {
        if (!one.beyond.empty()) {
            expect_nothing_missing(one.beyond.front(), type_through(of), spelled, at);
        }
    };

    behind(cell, type);

    for (const auto &[id, part] : cell.parts) {
        behind(part, type_of_part(type, id));
    }
}

void StorageAudit::leave(const AST::VarDeclNode &decl, const AST::Node *at, bool forget)
{
    const Root root{&decl, nullptr};
    const Cell *cell = find(*_state, root);

    if (cell == nullptr || !decl.has_type()) {
        return;
    }

    if (owns(decl.type()) && (whole_mask(*cell, decl.type()) & k_owning) != 0) {
        fault(fmt::format("'{}' still owns something where its storage goes", decl.name_full()), at);
    }

    if (!cell->beyond.empty()) {
        expect_nothing_missing(cell->beyond.front(), type_through(decl.type()), decl.name_full(), at);
    }

    if (forget) {
        erase(*_state, root);
    }
}

size_t StorageAudit::keep_subjects(size_t from)
{
    if (!_state.has_value()) {
        return from;
    }

    // the subject of a match is the frame's where nothing here ended it
    const auto kept = std::stable_partition(
        _locals.begin() + static_cast<std::ptrdiff_t>(from), _locals.end(),
        [&](const AST::VarDeclNode *local) {
            const Cell *cell = _subjects.count(local) > 0 ? find(*_state, Root{local}) : nullptr;
            return cell != nullptr && (cell->mask & k_ended) == 0;
        }
    );

    return static_cast<size_t>(kept - _locals.begin());
}

void StorageAudit::leave_all(size_t from, const AST::Node *at, bool forget)
{
    if (!_state.has_value()) {
        return;
    }

    for (size_t i = _locals.size(); i-- > from;) {
        leave(*_locals[i], at, forget);
    }
}

void StorageAudit::expect_none_waiting(size_t from, const AST::Node &at)
{
    if (_in_flight > from) {
        fault("a value made for a reader that has not run is left behind by a way out", &at);
    }
}

void StorageAudit::leave_function(const AST::Node *at)
{
    if (!_state.has_value()) {
        return;
    }

    const bool is_static_end = _function != nullptr && _function->is_implicitly_generated
        && _function->func_name().rfind("$static_deinit", 0) == 0;
    const bool is_deinit = _function != nullptr && _function->is_implicitly_generated && _function->func_name() == "$deinit";
    const bool has_receiver = _function != nullptr && _function->has_receiver() && !_function->args.empty()
        && _function->args[0] != nullptr;
    const AST::VarDeclNode *self = has_receiver ? _function->args[0] : nullptr;

    leave_all(0, at, false);

    for (const AST::VarDeclNode *lent : _lent) {
        expect_nothing_missing(*find(*_state, Root{lent}), lent->type(), lent->name_full(), at);
    }

    for (size_t slot = 0; slot < _roots.size(); slot++) {
        const Root &root = _roots[slot];
        const Cell *cell = root.owner != nullptr ? _state->find(slot) : nullptr;

        if (cell != nullptr) {
            if (const Mask mask = whole_mask(*cell, root.type()); is_static_end ? (mask & k_owning) != 0 : (mask & k_empty) != 0) {
                fault(is_static_end
                    ? fmt::format("the static '{}' still owns something at the end of its teardown", root.decl->name_full())
                    : fmt::format("the static '{}' {} and stays behind", root.decl->name_full(), describe(mask & k_empty)), at);
            }
        }
    }

    if (self == nullptr || self->takes_ownership || !self->type().is_pointer()) {
        return;
    }

    Place receiver = behind(Place{Root{self}, {}, self->type()});

    if (is_deinit) {
        if (receiver.type.is_class()) {
            receiver = behind(std::move(receiver));
        }

        if ((mask_at(receiver) & k_owning) != 0) {
            fault("a part of '$this' still owns something at the end of its teardown", at);
        }

        return;
    }

    // what a method hands out of its receiver is what its caller was told
    const Cell *cell = find(*_state, receiver.root);
    std::vector<Place> told;

    for (const auto &path : _function->receiver_consumed_paths) {
        Place part = receiver;

        for (const std::string &name : path) {
            const AST::ComplexType *layout = part.type.has_complex_type() ? part.type.get_complex_type() : nullptr;
            const AST::ComplexType::Property *property = layout != nullptr ? layout->find_property(name) : nullptr;

            if (property == nullptr) {
                fault(fmt::format("the receiver is told to lose '{}', which it has not got", name), at);
                return;
            }

            part.steps.push_back(Step{StepKind::t_part, static_cast<uint32_t>(property->index)});
            part.type = property->type;
        }

        if (owns(part.type)) {
            if ((mask_at(part) & ~k_moved) != 0) {
                fault(fmt::format("'{}' is not handed out on every way, and the caller is told it is", spell(part)), at);
            }

            told.push_back(std::move(part));
        }
    }

    if (cell == nullptr || cell->beyond.empty()) {
        return;
    }

    const State before = *_state;

    for (const Place &part : told) {
        change(part, [](Cell &one, const AST::ValueType &, bool) { one.set(k_whole); });
    }

    expect_nothing_missing(find(*_state, receiver.root)->beyond.front(), receiver.type, "$this", at);
    _state = before;
}

// ----------------------------------------------------------------------------
// the walk

void StorageAudit::fault(const std::string &what, const AST::Node *at)
{
    const TokenReference *token = at != nullptr ? AST::source_token_of(*at) : nullptr;

    if (token == nullptr && _function != nullptr && _function->name_token.has_value()) {
        token = &_function->name_token.value();
    }

    AST::StorageFault found;
    found.what = what;
    found.function = _function != nullptr ? _function->func_name() : "the program's own statements";
    found.file = token != nullptr && token->file() != nullptr ? token->file() : _file;

    if (_function != nullptr && _function->owner_type != nullptr) {
        found.function = fmt::format("{}::{}", _function->owner_type->name.value_or("<anonymous>"), found.function);
    }

    if (token != nullptr) {
        found.location = fmt::format(
            "{}:{}",
            token->file() != nullptr ? token->file()->get_path().string() : "", token->line()
        );
    }

    account.faults.push_back(std::move(found));
}

void StorageAudit::doubt(const std::string &what, const AST::ExprNode &at)
{
    if (_doubt == AST::StorageDoubt::t_fault) {
        fault(what, &at);
        return;
    }

    for (const AST::FunctionDeclNode *fn = _function; fn != nullptr; fn = fn->template_ref) {
        account.doubts[fn] = &at;
    }
}

void StorageAudit::unknown_node(AST::Node &node)
{
    _value = Value{};
    fault(fmt::format("a node nobody accounts for: {}", node.node_description()), &node);
}

std::string StorageAudit::spell(const Place &place) const
{
    std::string spelled = place.root.decl->name_full();
    AST::ValueType type = place.root.type();

    for (const Step &step : place.steps) {
        if (step.kind == StepKind::t_through) {
            type = type_through(type);
            continue;
        }

        if (step.part == k_self_part) {
            return spelled + "'s own destructor";
        }

        if (type.is_inline_array()) {
            spelled += step.part >= k_some_element ? "[..]" : fmt::format("[{}]", step.part);
            type = type.array_element();
            continue;
        }

        if (!type.has_complex_type()) {
            return spelled;
        }

        const AST::ComplexType::Property &property = type.get_complex_type()->get_property(step.part);
        spelled += "->" + property.name;
        type = property.type;
    }

    return spelled;
}

Value StorageAudit::evaluate(AST::ExprNode *expr)
{
    if (expr == nullptr || !_state.has_value()) {
        return {};
    }

    _value.reset();
    expr->accept(*this);

    if (!_value.has_value()) {
        unknown_node(*expr);
    }

    Value value = std::move(*_value);
    _value.reset();
    value.origin = expr;
    return value;
}

Place StorageAudit::behind(Place place)
{
    // an operand seated ahead of the ones after it names what it was given
    if (place.steps.empty()) {
        if (const auto seat = _seats.find(place.root.decl); seat != _seats.end()) {
            return seat->second;
        }
    }

    if (place.is_known()) {
        // what a raw address names is nobody's, and a borrow that lies in a field is no part of its value
        const bool is_in_a_field = !place.steps.empty() && place.steps.back().kind == StepKind::t_part;

        if (place.type.is_pointer() && (place.type.is_nullable() || is_in_a_field)) {
            return Place{{}, {}, place.type.pointee()};
        }

        place.steps.push_back(Step{StepKind::t_through, 0});
    }

    place.type = type_through(place.type);
    return place;
}

Place StorageAudit::locate(AST::ExprNode &expr)
{
    const auto through_value = [&](AST::ExprNode &made) {
        const Value value = evaluate(&made);

        if (value.kind == ValueKind::t_owned) {
            fault("an owner nobody has is reached into", &made);
        }

        Place place = value.place;

        if (value.kind != ValueKind::t_address && place.is_known()) {
            return place;
        }

        if (value.kind == ValueKind::t_address && made.result_type().is_pointer()) {
            // the address is a value here, so the place is the slot nobody has
            return Place{{}, {}, made.result_type()};
        }

        return Place{{}, {}, made.result_type()};
    };

    switch (expr.get_node_type()) {
        case AST::NodeType::n_varref: {
            auto &node = static_cast<AST::VarRefNode &>(expr);

            if (!node.is_var()) {
                unknown_node(expr);
                return Place{{}, {}, expr.result_type()};
            }

            const AST::VarDeclNode &decl = node.get_var().decl();
            return Place{Root{&decl}, {}, decl.has_type() ? decl.type() : expr.result_type()};
        }

        case AST::NodeType::n_expr_static_property: {
            auto &node = static_cast<AST::StaticPropertyExprNode &>(expr);
            return Place{Root{node.decl, node.owner.get_complex_type(), expr.result_type()}, {}, expr.result_type()};
        }

        case AST::NodeType::n_expr_chain_base: {
            const auto found = _chains.find(static_cast<AST::ChainBaseNode *>(&expr));
            return found != _chains.end() ? found->second : Place{{}, {}, expr.result_type()};
        }

        case AST::NodeType::n_type_cast: {
            auto &cast = static_cast<AST::TypeCastNode &>(expr);

            if (cast.expr != nullptr && AST::is_place_expression(*cast.expr) && cast.is_implcit) {
                return locate(*cast.expr);
            }

            return through_value(expr);
        }

        case AST::NodeType::n_expr_deref: {
            AST::ExprNode *operand = static_cast<AST::DerefExprNode &>(expr).operand;

            if (AST::is_place_expression(*operand)) {
                return behind(locate(*operand));
            }

            const Value value = evaluate(operand);

            if (value.kind == ValueKind::t_address && value.place.is_known()) {
                return value.place;
            }

            return Place{{}, {}, expr.result_type()};
        }

        case AST::NodeType::n_member_access: {
            auto &access = static_cast<AST::MemberAccessNode &>(expr);
            AST::NodeReference &base_ref = access.get_base_node();

            if (!base_ref.has() || !base_ref.is_expression_node()) {
                unknown_node(expr);
                return Place{{}, {}, expr.result_type()};
            }

            AST::ExprNode &base = *base_ref.unsafe_ptr<AST::ExprNode>();
            Place place;

            if (AST::is_place_expression(base)) {
                place = locate(base);

                while (place.type.is_pointer()) {
                    place = behind(std::move(place));
                }
            }
            else {
                const Value value = evaluate(&base);

                if (value.kind == ValueKind::t_owned) {
                    fault("an owner nobody has is reached into", &base);
                }

                place = value.place;
                place.type = AST::value_type_of(base.result_type());
            }

            if (place.type.is_class() || place.type.is_interface()) {
                place = behind(std::move(place));
            }

            const AST::ComplexType *layout = place.type.has_complex_type() ? place.type.get_complex_type() : nullptr;
            const AST::ComplexType::Property *property = layout != nullptr
                ? layout->find_property(access.get_member_name().value())
                : nullptr;

            if (property == nullptr || !place.is_known()) {
                return Place{{}, {}, expr.result_type()};
            }

            place.steps.push_back(Step{StepKind::t_part, static_cast<uint32_t>(property->index)});
            place.type = property->type;
            return place;
        }

        case AST::NodeType::n_expr_index: {
            auto &index = static_cast<AST::IndexExprNode &>(expr);

            if (index.element_call != nullptr) {
                evaluate(index.element_call);
                return Place{{}, {}, expr.result_type()};
            }

            Place place;

            if (AST::is_place_expression(*index.base)) {
                place = locate(*index.base);
            }
            else {
                const Value value = evaluate(index.base);

                if (value.kind == ValueKind::t_owned) {
                    fault("an owner nobody has is reached into", index.base);
                }

                place = Place{{}, {}, index.base->result_type()};
            }

            for (AST::ExprNode *at : index.indices) {
                evaluate(at);
            }

            while (place.type.is_pointer() && !place.type.is_nullable()) {
                place = behind(std::move(place));
            }

            if (!place.is_known() || !place.type.is_inline_array() || index.indices.size() != 1 || index.indices[0] == nullptr) {
                return Place{{}, {}, expr.result_type()};
            }

            uint32_t part = k_some_element;
            const AST::ExprNode *at = AST::strip_implicit_casts(index.indices[0]);
            const std::optional<uint64_t> length = place.type.bound_array_length();

            if (const std::optional<uint64_t> written = written_number(*at)) {
                part = length.has_value() && *written < *length ? static_cast<uint32_t>(*written) : k_some_element;
            }
            else if (std::any_of(_sweeps.begin(), _sweeps.end(), [&](const auto &sweep) {
                return AST::place_root_of(index.indices[0]) == sweep.first && length == sweep.second;
            })) {
                part = k_every_element;
            }

            place.steps.push_back(Step{StepKind::t_part, part});
            place.type = place.type.array_element();
            return place;
        }

        default:
            return through_value(expr);
    }
}

void StorageAudit::read_place(AST::ExprNode &expr)
{
    const Place place = locate(expr);

    if (!_state.has_value()) {
        answer(ValueKind::t_none);
        return;
    }

    if (place.type.is_pointer()) {
        look(place, expr);
        _value = Value{ValueKind::t_address, behind(place), &expr};
        return;
    }

    if (!owns(place.type)) {
        look(place, expr);
        _value = Value{ValueKind::t_plain, place, &expr};
        return;
    }

    if (expr.hands_over) {
        take(place, expr);
        _value = Value{ValueKind::t_owned, {}, &expr, place};
        return;
    }

    look(place, expr);
    _value = Value{ValueKind::t_lent, place, &expr};
}

void StorageAudit::visit_deref_expr(AST::DerefExprNode &node)
{
    // a `match` over places whose one is handed over is the value by now
    if (node.operand->get_node_type() == AST::NodeType::n_expr_match && node.operand->hands_over) {
        node.operand->accept(*this);
        return;
    }

    read_place(node);

    // a call that answered a borrow of one case came back, so that case is there
    if (_state.has_value() && node.operand->get_node_type() == AST::NodeType::n_expr_call && !owns(node.result_type())) {
        place_a_call_named(*node.operand);
    }
}

Place StorageAudit::place_a_call_named(AST::ExprNode &expr)
{
    const std::optional<AST::BorrowChain> chain = AST::borrow_chain_of(&expr);
    AST::VarDeclNode *root = chain.has_value() && chain->root != nullptr ? AST::place_root_of(chain->root) : nullptr;

    if (root == nullptr || !root->has_type() || root->type().is_pointer()) {
        return {};
    }

    Place place{Root{root}, {}, root->type()};

    for (const std::string &name : chain->path) {
        if (place.type.is_class()) {
            place = behind(std::move(place));
        }

        const AST::ComplexType::Property *property = place.type.has_complex_type()
            ? place.type.get_complex_type()->find_property(name)
            : nullptr;

        if (property == nullptr) {
            return {};
        }

        // what answered the borrow stops where its case is not the one that is there
        if (is_guarded(place.type)) {
            const AST::ComplexType::EnumCase *owner = place.type.get_complex_type()->case_owning_property(property->index);
            choose_case(place, owner != nullptr ? std::optional<int64_t>(owner->discriminant) : std::nullopt, true);
        }

        place.steps.push_back(Step{StepKind::t_part, static_cast<uint32_t>(property->index)});
        place.type = property->type;
    }

    return place;
}

void StorageAudit::keep(const Value &value, const AST::ValueType &type, const AST::Node &at)
{
    if (!_state.has_value() || !owns(type)) {
        if (_state.has_value() && value.kind == ValueKind::t_owned) {
            fault("an owner is kept as something that ends nothing", &at);
        }

        return;
    }

    switch (value.kind) {
        case ValueKind::t_owned:
        case ValueKind::t_free:
            return;

        case ValueKind::t_none:
        case ValueKind::t_plain:
        case ValueKind::t_address:
            fault(fmt::format("a '{}' is kept that is none", type.get_type_desciption()), &at);
            return;

        case ValueKind::t_lent:
        case ValueKind::t_stale:
            break;
    }

    // read through the borrow a call answered: what it names is taken out of what the call was lent
    if (value.kind == ValueKind::t_lent && !value.place.is_known() && value.origin != nullptr) {
        if (const Place place = place_a_call_named(*value.origin); place.is_known()) {
            take(place, at);
            return;
        }
    }

    fault(value.place.is_known()
        ? fmt::format("'{}' gets a second owner", spell(value.place))
        : "something that is lent gets a second owner", &at);
}

void StorageAudit::only_look(const Value &value, const AST::Node &at, bool compares_bytes)
{
    if (!_state.has_value()) {
        return;
    }

    switch (value.kind) {
        case ValueKind::t_owned:
            fault("an owner is made and nobody ends it", &at);
            return;

        case ValueKind::t_stale:
            if (!compares_bytes) {
                fault("a value is read after what it was read from ended", &at);
            }

            return;

        // read where it is, once whatever stands beside it ran
        case ValueKind::t_lent:
            if (!compares_bytes) {
                look(value.place, at);
            }

            return;

        case ValueKind::t_address:
        case ValueKind::t_none:
        case ValueKind::t_plain:
        case ValueKind::t_free:
            return;
    }
}

void StorageAudit::statement(AST::Node &node)
{
    if (!_state.has_value()) {
        return;
    }

    if (AST::make_ref(&node).is_expression_node()) {
        const Value value = evaluate(static_cast<AST::ExprNode *>(&node));

        if (value.kind == ValueKind::t_owned) {
            fault("an owner is made and nobody ends it", &node);
        }

        return;
    }

    node.accept(*this);
}

void StorageAudit::statements(AST::NodeReferenceList &list)
{
    for (AST::NodeReference &child : list) {
        if (child.has()) {
            statement(*child.node());
        }
    }
}

void StorageAudit::visitScope(AST::ScopeNode &node)
{
    const size_t from = _locals.size();
    const uint32_t outside = _statement;

    for (const AST::VarDeclNode *decl : node.named_declarations()) {
        if (decl != nullptr) {
            seat(*decl);
        }
    }

    for (AST::NodeReference &child : node.children) {
        if (!_state.has_value()) {
            break;
        }

        if (child.has()) {
            _statement++;
            statement(*child.node());
        }
    }

    leave_all(from, &node, true);
    _locals.resize(from);
    _statement = std::max(_statement, outside) + 1;
}

void StorageAudit::declare(AST::VarDeclNode &node, bool is_seat)
{
    const Root root{&node, nullptr};
    const bool is_owner = node.has_type() && owns(node.type());

    seat(node);

    if (node.init_expr != nullptr) {
        const Value value = evaluate(node.init_expr);

        if (!_state.has_value()) {
            return;
        }

        if (is_owner) {
            keep(value, node.type(), node);

            const bool is_fresh = AST::strip_implicit_casts(node.init_expr)->get_node_type() == AST::NodeType::n_expr_class_alloc;
            fill(Place{root, {}, node.type()}, node);

            if (is_fresh && node.type().is_class()) {
                Cell object;
                object.mask = k_zero;
                cell_of(root).beyond.assign(1, std::move(object));
            }
        }
        else {
            if (value.kind == ValueKind::t_owned) {
                fault(fmt::format("'{}' is given an owner and ends nothing", node.name_full()), &node);
            }

            // a borrow names something whole
            if (value.kind == ValueKind::t_address && value.place.is_known()) {
                look(value.place, node);

                if (is_seat && node.has_type() && node.type().is_pointer() && !node.type().is_nullable()) {
                    _seats.insert_or_assign(&node, value.place);
                }
            }

            // read out of a case, so that is the one that is there
            if (value.kind == ValueKind::t_plain && !value.place.is_known()
                && node.init_expr->get_node_type() == AST::NodeType::n_expr_deref) {
                place_a_call_named(*node.init_expr);
            }

            erase(*_state, root);
        }

        return;
    }

}

void StorageAudit::seat(const AST::VarDeclNode &node)
{
    if (!_state.has_value() || !node.has_type() || !owns(node.type())) {
        return;
    }

    const bool is_cleared = node.init_expr == nullptr || node.lent_to_its_initializer
        || (node.binds_unwrapped && !node.type().is_weak());

    if (is_cleared && find(*_state, Root{&node}) == nullptr) {
        cell_of(Root{&node}).mask = k_zero;
    }
}

void StorageAudit::visitVarDecl(AST::VarDeclNode &node)
{
    if (node.statement_temp) {
        _made.insert(&node);
    }

    declare(node);
    _locals.push_back(&node);
}

void StorageAudit::visitTypeCast(AST::TypeCastNode &node)
{
    const Value value = evaluate(node.expr);

    if (!_state.has_value()) {
        answer(ValueKind::t_none);
        return;
    }

    const AST::ValueType to = node.result_type();
    const AST::ValueType from = node.expr->result_type();

    if (to.is_pointer()) {
        _value = Value{ValueKind::t_address, value.kind == ValueKind::t_address ? value.place : Place{}, &node};
        return;
    }

    if (!owns(to)) {
        if (value.kind == ValueKind::t_owned) {
            fault("an owner is turned into something that ends nothing", &node);
        }

        answer(ValueKind::t_plain);
        return;
    }

    if (!node.is_implcit) {
        const AST::CastLookup lookup = AST::cast_plan_for(*node.expr, to);

        // one that may miss counts only where it hits
        if (lookup.result == AST::CastLookup::Result::t_ok && lookup.plan.kind == AST::CastKind::t_interface_recast
            && to.is_nullable()) {
            only_look(value, node);
            answer(ValueKind::t_owned);
            return;
        }
    }

    if (!owns(from) && value.kind != ValueKind::t_free) {
        fault(fmt::format(
            "a '{}' is made of a '{}', which owns nothing",
            to.get_type_desciption(), from.get_type_desciption()
        ), &node);
    }

    _value = value;
}

void StorageAudit::visit_addr_of_expr(AST::AddrOfExprNode &node)
{
    if (node.denotes_weak_reference()) {
        Place place = locate(*node.operand);

        while (place.type.is_pointer()) {
            place = behind(std::move(place));
        }

        look(place, node);
        answer(ValueKind::t_owned);
        return;
    }

    if (AST::is_place_expression(*node.operand)) {
        Place place = locate(*node.operand);
        const AST::ValueType type = node.operand->result_type();

        // the address of a borrow is the one it holds
        if (type.is_pointer() && !type.is_nullable()) {
            place = behind(std::move(place));
        }

        _value = Value{ValueKind::t_address, std::move(place), &node};
        return;
    }

    const Value value = evaluate(node.operand);

    if (value.kind == ValueKind::t_owned) {
        fault("the address of an owner nobody has is taken", &node);
    }

    _value = Value{ValueKind::t_address, value.kind == ValueKind::t_plain ? Place{} : value.place, &node};
}

void StorageAudit::visit_retain_expr(AST::RetainExprNode &node)
{
    only_look(evaluate(node.operand), node);
    answer(ValueKind::t_owned);
}

void StorageAudit::visit_strong_expr(AST::StrongExprNode &node)
{
    only_look(evaluate(node.operand), node);
    answer(ValueKind::t_owned);
}

void StorageAudit::visit_instanceof_expr(AST::InstanceOfExprNode &node)
{
    only_look(evaluate(node.operand), node);
    answer(ValueKind::t_plain);
}

void StorageAudit::visitUnaryExpr(AST::UnaryExprNode &node)
{
    only_look(evaluate(node.expr), node);
    answer(ValueKind::t_plain);
}

void StorageAudit::visitBinaryExpr(AST::BinaryExprNode &node)
{
    const Value left = evaluate(node.lhs);
    const Token::Type op = node.op_node->op->type;

    if (op == Token::Type::t_logical_and || op == Token::Type::t_logical_or) {
        only_look(left, node);
        std::optional<State> skipped = _state;
        only_look(evaluate(node.rhs), node);
        join(_state, skipped);
        answer(ValueKind::t_plain);
        return;
    }

    const uint32_t found_at = _clock;
    const Value right = evaluate(node.rhs);

    if (_clock != found_at && owns(AST::value_type_of(node.lhs->result_type())) && AST::is_place_expression(*node.lhs)) {
        expect_still_there(*node.lhs, found_at);
    }

    // two handles are compared by their own bytes
    only_look(left, node, true);
    only_look(right, node, true);
    answer(ValueKind::t_plain);
}

void StorageAudit::visit_closure_expr(AST::ClosureExprNode &node)
{
    const size_t held = _in_flight;

    for (size_t i = 0; i < node.captured_values.size(); i++) {
        AST::ExprNode *captured = node.captured_values[i];
        const Value value = evaluate(captured);

        if (!_state.has_value()) {
            break;
        }

        if (node.environment_type != nullptr) {
            keep(value, node.environment_type->get_property_type(i), *captured);
        }

        if (value.kind == ValueKind::t_owned) {
            _in_flight++;
        }
    }

    _in_flight = held;
    answer(node.environment_type != nullptr ? ValueKind::t_owned : ValueKind::t_free);
}

bool StorageAudit::was_behind(const AST::ChainBaseNode &marker) const
{
    const auto asked = _asked.find(&marker);
    return asked != _asked.end() && asked->second.is_behind;
}

bool StorageAudit::lies_behind(AST::ExprNode *expr) const
{
    return AST::lies_behind_an_address(*expr, [this](const AST::ChainBaseNode &marker) { return was_behind(marker); });
}

bool StorageAudit::may_be_replaced(AST::ExprNode &callee, const std::vector<AST::ExprNode *> &arguments)
{
    struct Finder : public AST::RecursiveVisitor
    {
        const AST::VarDeclNode *root = nullptr;
        bool found = false;

        void visit_addr_of_expr(AST::AddrOfExprNode &node) override
        {
            found = found || AST::place_root_of(node.operand) == root;
            AST::RecursiveVisitor::visit_addr_of_expr(node);
        }
    };

    Finder finder;
    finder.root = AST::place_root_of(&callee);

    if (finder.root == nullptr || lies_behind(&callee)) {
        return callee.get_node_type() == AST::NodeType::n_expr_static_property || lies_behind(&callee);
    }

    for (AST::ExprNode *argument : arguments) {
        argument->accept(finder);
    }

    return finder.found;
}

uint32_t StorageAudit::asked_at(AST::ExprNode *expr, uint32_t otherwise) const
{
    struct Finder : public AST::RecursiveVisitor
    {
        const AST::ChainBaseNode *found = nullptr;
        void visit_chain_base(AST::ChainBaseNode &node) override { found = &node; }
    };

    if (_asked.empty()) {
        return otherwise;
    }

    Finder finder;
    expr->accept(finder);
    const auto asked = _asked.find(finder.found);
    return asked != _asked.end() ? std::min(asked->second.at, otherwise) : otherwise;
}

void StorageAudit::run_code(const AST::FunctionDeclNode &callee)
{
    if (!AST::RunningCode::is_supplied(callee)) {
        _clock += callee.is_implicitly_generated || callee.body == nullptr ? 0 : 1;
        return;
    }

    // a method of the library that may push, replace or clear
    const bool may_write = callee.has_receiver() && !callee.args.empty() && callee.args[0]->type().is_pointer()
        && !callee.args[0]->type().pointee().is_const() && owns(callee.args[0]->type().pointee());

    _clock += may_write && !callee.get_return_type().is_pointer() ? 1 : 0;
}

void StorageAudit::expect_still_there(AST::ExprNode &expr, uint32_t since)
{
    if (_doubt != AST::StorageDoubt::t_unasked && _is_written && _state.has_value() && asked_at(&expr, since) != _clock
        && AST::may_move_under(expr, [this](const AST::ChainBaseNode &marker) { return was_behind(marker); }) && !is_out_of_reach(expr)) {
        doubt("an address was worked out, and what ran before it is used may have moved what it names", expr);
    }
}

bool StorageAudit::is_only_there(const AST::VarDeclNode &made, Through through) const
{
    AST::ExprNode *init = made.init_expr != nullptr ? AST::strip_implicit_casts(made.init_expr) : nullptr;
    const AST::ValueType type = made.has_type() ? made.type() : AST::ValueType::make_unknown();

    if (_made.count(&made) == 0 || init == nullptr || !(type.is_struct() || type.is_enum() || type.is_class())) {
        return false;
    }

    if (through == Through::t_itself || through == Through::t_field) {
        return through == Through::t_itself || type.is_class();
    }

    if (init->get_node_type() != AST::NodeType::n_expr_call) {
        return false;
    }

    const auto &call = static_cast<const AST::FunctionCallExprNode &>(*init);

    if (call.decl == nullptr) {
        return false;
    }

    // somebody else may hold the object, unless it was built here by a constructor that shows it to nobody
    if (through == Through::t_object) {
        return type.is_class() && call.decl->is_constructor() && !AST::is_copy_function(call.decl)
            && (AST::RunningCode::is_supplied(*call.decl)
                || (call.decl->is_implicitly_generated && AST::find_init(type.get_complex_type()) == nullptr));
    }

    // a window of the library's names what it was made of
    return type.is_struct() && !AST::needs_destruction(type) && AST::RunningCode::is_supplied(*call.decl)
        && std::all_of(call.arguments.begin(), call.arguments.end(), [&](AST::ExprNode *argument) {
            return argument != nullptr && (argument->result_type().is_primitive() || is_out_of_reach(*argument, true));
        });
}

bool StorageAudit::keeps_its_elements(const AST::ValueType &type) const
{
    if (type.is_enum()) {
        return true;
    }

    if (!type.is_struct() || !AST::RunningCode::is_supplied_type(*type.get_complex_type()) || !AST::needs_destruction(type)) {
        return false;
    }

    const AST::ComplexType &layout = *type.get_complex_type();

    for (size_t i = 0; i < layout.property_count(); i++) {
        const AST::ValueType &held = layout.get_property_type(i);

        if (AST::needs_destruction(held) && !keeps_its_elements(held)) {
            return false;
        }
    }

    return true;
}

bool StorageAudit::is_out_of_reach(AST::ExprNode &place, bool with_its_elements) const
{
    Through through = Through::t_itself;

    // no element, and no payload of a case or an optional, whose bytes are another value's by then
    bool is_field = !with_its_elements;

    for (AST::ExprNode *expr = &place; expr != nullptr;) {
        const AST::OperandNode node = AST::operand_node(*expr);

        if (node.shape == AST::OperandShape::t_variable) {
            const AST::VarDeclNode *root = AST::place_root_of(expr);
            return root != nullptr && is_only_there(*root, through);
        }

        if (node.inner == nullptr || (node.shape != AST::OperandShape::t_step && node.shape != AST::OperandShape::t_element)) {
            return false;
        }

        // an object, or a window, is known by the slot it stands in alone
        if (through != Through::t_itself && expr->get_node_type() != AST::NodeType::n_expr_addrof && expr->get_node_type() != AST::NodeType::n_type_cast) {
            return false;
        }

        AST::ExprNode *inner = AST::strip_implicit_casts(node.inner);
        const AST::NodeType kind = inner->get_node_type();
        const bool is_address = kind == AST::NodeType::n_expr_addrof;

        // an address a field or an element holds leads anywhere
        if (inner->result_type().is_pointer() && !is_address && kind != AST::NodeType::n_expr_call && kind != AST::NodeType::n_varref
            && !(kind == AST::NodeType::n_expr_index && AST::operand_node(*inner).shape == AST::OperandShape::t_element)) {
            return false;
        }

        const AST::ValueType holder = AST::value_type_of(inner->result_type());

        is_field = is_field && (expr->get_node_type() == AST::NodeType::n_expr_addrof
            || (expr->get_node_type() == AST::NodeType::n_member_access && !holder.is_enum() && !holder.is_wrapped_optional()));

        if (node.shape == AST::OperandShape::t_element || expr->get_node_type() == AST::NodeType::n_member_access) {
            if (holder.is_class()) {
                through = is_field ? Through::t_field : Through::t_object;
            }
            else if (node.shape == AST::OperandShape::t_element && !keeps_its_elements(holder)) {
                through = Through::t_window;
            }
        }

        expr = node.inner;
    }

    return false;
}

bool StorageAudit::lies_in(const Place &place, const Place &whole)
{
    return whole.is_known() && place.root == whole.root && place.steps.size() >= whole.steps.size()
        && std::equal(whole.steps.begin(), whole.steps.end(), place.steps.begin());
}

void StorageAudit::call_arguments(AST::ExprNode &call, std::vector<AST::ExprNode *> &arguments, size_t held_before)
{
    std::vector<Value> values;
    std::vector<uint32_t> found_at;

    for (size_t i = 0; i < arguments.size(); i++) {
        AST::ExprNode *argument = arguments[i];

        if (!_state.has_value()) {
            break;
        }

        if (AST::ArrayLiteralExprNode *pack = AST::variadic_pack_of(argument)) {
            for (AST::ExprNode *element : pack->elements) {
                only_look(evaluate(element), *element);
            }

            values.emplace_back();
            found_at.push_back(_clock);
            continue;
        }

        const AST::ValueType wanted = AST::called_parameter_type(call, i);
        Value value = evaluate(argument);

        if (!_state.has_value()) {
            break;
        }

        if (!wanted.is_pointer() && owns(wanted)) {
            keep(value, wanted, *argument);

            if (value.kind == ValueKind::t_owned || value.kind == ValueKind::t_lent) {
                _in_flight++;
            }
        }
        else if (value.kind == ValueKind::t_owned) {
            fault("an owner is lent and nobody ends it", argument);
        }

        values.push_back(std::move(value));
        found_at.push_back(_clock);
    }

    _in_flight = held_before;

    for (size_t i = 0; i < values.size() && _is_written && _state.has_value(); i++) {
        if (found_at[i] == _clock && _asked.empty()) {
            continue;
        }

        const bool is_view = !owns(arguments[i]->result_type())
            && AST::strip_implicit_casts(arguments[i])->get_node_type() == AST::NodeType::n_expr_call;

        if (is_view || AST::called_parameter_type(call, i).is_pointer()) {
            expect_still_there(*arguments[i], found_at[i]);
        }
    }

    const auto arrives_with_another = [&](const Place &place) {
        return std::any_of(values.begin(), values.end(), [&](const Value &value) { return lies_in(place, value.from); });
    };

    // an address is gone through once every argument is there
    for (size_t i = 0; i < values.size() && _state.has_value(); i++) {
        if (values[i].kind != ValueKind::t_address || !AST::called_parameter_type(call, i).is_pointer() || !values[i].place.is_known()) {
            continue;
        }

        uint32_t emptied_at = 0;
        const Mask mask = mask_at(values[i].place, &emptied_at);

        // into what another argument brings along, and that is there for as long as the callee keeps it
        if (!arrives_with_another(values[i].place) || (mask & k_empty) != k_moved || emptied_at != _statement) {
            look(values[i].place, *arguments[i]);
        }
    }

    // what is lent empty may come back full
    for (size_t i = 0; i < values.size() && _state.has_value(); i++) {
        const AST::ValueType wanted = AST::called_parameter_type(call, i);

        if (values[i].kind == ValueKind::t_address && values[i].place.is_known() && wanted.is_pointer()
            && !wanted.pointee().is_const() && (mask_at(values[i].place) & k_zero) != 0) {
            change(values[i].place, [](Cell &cell, const AST::ValueType &, bool) { fill_zeroes(cell); });
        }
    }
}

void StorageAudit::visitFunctionCallExpr(AST::FunctionCallExprNode &node)
{
    if (AST::is_print_call(node)) {
        for (AST::ExprNode *argument : node.arguments) {
            only_look(evaluate(argument), *argument);
        }

        answer(ValueKind::t_none);
        return;
    }

    AST::FunctionDeclNode *callee = node.decl;

    if (callee == nullptr) {
        unknown_node(node);
        return;
    }

    if (is_emitted(*callee) && callee->region_state != AST::RegionState::t_owned) {
        fault(fmt::format("'{}' is called and nobody planted what its body owes", callee->func_name()), &node);
    }

    const size_t held = _in_flight;

    // this one ends what it is lent, so it is asked about that and not about reading it
    const AST::ComplexType *owner = callee->owner_type;
    const bool is_destructor = callee->is_destructor();
    const bool is_deinit = callee->is_implicitly_generated && owner != nullptr && callee->func_name() == "$deinit";

    if ((is_destructor || is_deinit) && node.arguments.size() == 1) {
        const Value value = evaluate(node.arguments[0]);
        _clock += is_destructor && !AST::RunningCode::is_supplied(*callee) ? 1 : 0;

        if (_state.has_value() && value.place.is_known()) {
            Place place = value.place;

            if (place.type.is_class()) {
                place = behind(std::move(place));
            }

            if (is_destructor && place.type.has_complex_type() && AST::properties_need_destruction(place.type.get_complex_type())) {
                place.steps.push_back(Step{StepKind::t_part, k_self_part});
                place.type = AST::ValueType::make_unknown();
            }

            end(place, node);
        }

        answer(ValueKind::t_none);
        return;
    }

    const std::optional<AST::BuiltinKind> builtin = AST::builtin_kind_of(callee);

    // the cell of a case is made empty and given back empty
    if (builtin == AST::BuiltinKind::t_enum_indirect_alloc || builtin == AST::BuiltinKind::t_enum_indirect_free) {
        const Value value = evaluate(node.arguments[0]);

        if (builtin == AST::BuiltinKind::t_enum_indirect_free && _state.has_value() && value.place.is_known()) {
            for (const uint32_t part : parts_of(value.place.type)) {
                Place cell = value.place;
                cell.steps.push_back(Step{StepKind::t_part, part});

                // the owners in one were ended on their own
                if (!owns(type_of_part(value.place.type, part)) && (mask_at(cell) & k_whole) != 0) {
                    end(cell, node);
                }
            }
        }

        answer(ValueKind::t_none);
        return;
    }

    if (AST::arguments_may_not_run(node)) {
        const std::optional<State> skipped = _state;
        call_arguments(node, node.arguments, held);
        join(_state, skipped);
        answer(ValueKind::t_none);
        return;
    }

    call_arguments(node, node.arguments, held);

    if (!_state.has_value()) {
        answer(ValueKind::t_none);
        return;
    }

    if (!builtin.has_value()) {
        run_code(*callee);
    }

    if ((builtin.has_value() && AST::builtin_never_returns(*builtin)) || AST::expression_never_returns(node)) {
        _state.reset();
        answer(ValueKind::t_none);
        return;
    }

    // the caller's half of what a method hands out of its receiver
    if (!callee->receiver_consumed_paths.empty() && !node.arguments.empty() && !callee->args[0]->takes_ownership) {
        AST::ExprNode *lent = AST::strip_implicit_casts(node.arguments[0]);
        Place receiver;

        if (lent->get_node_type() == AST::NodeType::n_expr_addrof
            && AST::is_place_expression(*static_cast<AST::AddrOfExprNode *>(lent)->operand)) {
            receiver = locate(*static_cast<AST::AddrOfExprNode *>(lent)->operand);

            while (receiver.type.is_pointer()) {
                receiver = behind(std::move(receiver));
            }
        }
        else if (AST::is_place_expression(*lent)) {
            receiver = locate(*lent);

            while (receiver.type.is_pointer()) {
                receiver = behind(std::move(receiver));
            }
        }

        for (const auto &path : callee->receiver_consumed_paths) {
            Place part = receiver;
            AST::ValueType type = receiver.type.is_unknown() ? AST::value_type_of(callee->args[0]->type()) : receiver.type;

            for (const std::string &name : path) {
                const AST::ComplexType *layout = type.has_complex_type() ? type.get_complex_type() : nullptr;
                const AST::ComplexType::Property *property = layout != nullptr ? layout->find_property(name) : nullptr;

                if (property == nullptr) {
                    break;
                }

                part.steps.push_back(Step{StepKind::t_part, static_cast<uint32_t>(property->index)});
                type = property->type;
            }

            part.type = type;

            if (owns(type)) {
                take(part, node);
            }
        }
    }

    answer_of_type(node.result_type());
}

void StorageAudit::answer_of_type(const AST::ValueType &answered)
{
    if (answered.is_void()) {
        answer(ValueKind::t_none);
    }
    else if (answered.is_pointer()) {
        answer(ValueKind::t_address);
    }
    else {
        answer(owns(answered) ? ValueKind::t_owned : ValueKind::t_plain);
    }
}

void StorageAudit::visit_indirect_call_expr(AST::IndirectCallExprNode &node)
{
    const Value callee = evaluate(node.callee);
    const uint32_t found_at = _clock;
    call_arguments(node, node.arguments, _in_flight);
    only_look(callee, node);

    if (_doubt != AST::StorageDoubt::t_unasked && _is_written && _clock != found_at && _state.has_value() && AST::read_reaches_storage(*node.callee)
        && may_be_replaced(*node.callee, node.arguments)) {
        doubt("a function value is called, and what ran before it may have replaced it", *node.callee);
    }

    _clock++;

    answer_of_type(node.result_type());
}

void StorageAudit::visit_null_coalesce(AST::NullCoalesceExprNode &node)
{
    const AST::ValueType result = node.result_type();
    const Value left = evaluate(node.lhs);

    if (!_state.has_value()) {
        answer(ValueKind::t_none);
        return;
    }

    const bool is_owner = !result.is_pointer() && owns(result);

    if (is_owner) {
        keep(left, result, *node.lhs);
    }
    else {
        only_look(left, node);
    }

    const std::optional<State> present = _state;
    const Value right = evaluate(node.rhs);

    if (_state.has_value() && is_owner) {
        keep(right, result, *node.rhs);
    }

    join(_state, present);
    answer(is_owner ? ValueKind::t_owned : result.is_pointer() ? ValueKind::t_address : ValueKind::t_plain);
}

void StorageAudit::visit_optional_chain(AST::OptionalChainExprNode &node)
{
    const AST::ValueType held = AST::value_type_of(node.base->result_type());
    Place marker;

    if (AST::is_place_expression(*node.base) && held.is_wrapped_optional()) {
        marker = locate(*node.base);

        while (marker.type.is_pointer()) {
            marker = behind(std::move(marker));
        }

        look(marker, node);

        if (marker.is_known()) {
            marker.steps.push_back(Step{StepKind::t_part, AST::k_optional_value_index});
        }

        marker.type = held.optional_payload();
    }
    else {
        const Value value = evaluate(node.base);
        only_look(value, node);
        marker = value.place;
        marker.type = node.chain_base->result_type();

        if (value.kind == ValueKind::t_address) {
            marker = Place{{}, {}, node.chain_base->result_type()};
        }
        else if (held.is_wrapped_optional() && marker.is_known()) {
            marker.steps.push_back(Step{StepKind::t_part, AST::k_optional_value_index});
        }
    }

    if (!_state.has_value()) {
        answer(ValueKind::t_none);
        return;
    }

    const std::optional<State> absent = _state;
    const AST::ValueType result = node.result_type();

    _chains[node.chain_base] = marker;

    // a handle read out of a variable is as good as the object, one behind an address may be its only one
    if (_is_written) {
        _asked[node.chain_base] = Asked{asked_at(node.base, _clock), lies_behind(node.base)};
    }

    const Value reached = evaluate(node.continuation);
    _chains.erase(node.chain_base);
    _asked.erase(node.chain_base);

    const bool is_owner = !result.is_void() && !result.is_pointer() && owns(result);

    if (_state.has_value()) {
        if (is_owner) {
            keep(reached, result, *node.continuation);
        }
        else if (reached.kind == ValueKind::t_owned) {
            fault("an owner is made and nobody ends it", node.continuation);
        }
    }

    const std::optional<State> present = _state;
    _state = absent;
    statements(node.ended_if_absent);
    join(_state, present);
    answer(result.is_void() ? ValueKind::t_none
        : is_owner ? ValueKind::t_owned
        : result.is_pointer() ? ValueKind::t_address : ValueKind::t_plain);
}

void StorageAudit::visit_temporary_bind(AST::TemporaryBindExprNode &node)
{
    size_t from = _locals.size();

    for (AST::VarDeclNode *temporary : node.temporaries) {
        if (_state.has_value()) {
            _made.insert(temporary);
            declare(*temporary, true);
            _locals.push_back(temporary);
        }
    }

    statements(node.statements);

    if (!_state.has_value()) {
        _locals.resize(from);
        answer(ValueKind::t_none);
        return;
    }

    Value value = evaluate(node.body);

    if (!_state.has_value()) {
        _locals.resize(from);
        answer(ValueKind::t_none);
        return;
    }

    const bool is_held = value.kind == ValueKind::t_owned;

    if (is_held) {
        _in_flight++;
    }

    statements(node.teardown);

    if (is_held) {
        _in_flight--;
    }

    // read out of a temporary by a chain of calls. one nothing here ended was taken along
    if (value.kind == ValueKind::t_lent && !value.place.is_known() && _state.has_value()) {
        const Place place = place_a_call_named(*value.origin);
        const bool is_temporary = std::find(node.temporaries.begin(), node.temporaries.end(), place.root.decl) != node.temporaries.end();

        if (is_temporary && (mask_at(place) & k_owning) != 0) {
            take(place, node);
            value.kind = ValueKind::t_owned;
        }
        else if (is_temporary) {
            value.kind = ValueKind::t_stale;
        }
    }

    const auto own = _locals.begin() + static_cast<std::ptrdiff_t>(from);
    const bool is_of_this = value.place.is_known()
        && std::find(own, _locals.end(), value.place.root.decl) != _locals.end();

    if (is_of_this && value.kind == ValueKind::t_lent) {
        value.kind = ValueKind::t_stale;
        value.place = {};
    }
    else if (is_of_this) {
        value.place = {};
    }

    from = keep_subjects(from);
    leave_all(from, &node, true);
    _locals.resize(from);
    _value = std::move(value);
}

void StorageAudit::visit_match(AST::MatchExprNode &node)
{
    visitVarDecl(*node.subject);
    _subjects.insert(node.subject);

    if (node.subject->made_flag != nullptr) {
        _made_by_flag[node.subject->made_flag] = node.subject;
    }

    if (!_state.has_value()) {
        answer(ValueKind::t_none);
        return;
    }

    const AST::ValueType result = node.result_type();
    const bool is_owner = !result.is_void() && !result.is_pointer() && owns(result) && !node.yields_a_place;
    const std::optional<State> before = _state;
    std::optional<State> after;
    std::optional<Place> named;
    bool is_one_place = true;

    for (AST::MatchExprNode::Arm &arm : node.arms) {
        const size_t from = _locals.size();
        _state = before;

        if (arm.scope != nullptr) {
            // its locals are there for the value, and codegen has no scope around the two
            for (AST::NodeReference &child : arm.scope->children) {
                if (_state.has_value() && child.has()) {
                    statement(*child.node());
                }
            }
        }

        if (arm.value != nullptr && _state.has_value()) {
            if (AST::expression_never_returns(*arm.value)) {
                evaluate(arm.value);
                _state.reset();
            }
            else if (node.arm_yields_address(arm)) {
                Place place = AST::is_place_expression(*arm.value) ? locate(*arm.value) : evaluate(arm.value).place;

                while (place.type.is_pointer() && place.is_known()) {
                    place = behind(std::move(place));
                }

                is_one_place = is_one_place && place.is_known()
                    && (!named.has_value() || (named->root == place.root && named->steps == place.steps));
                named = std::move(place);
            }
            else {
                const Value value = evaluate(arm.value);

                if (_state.has_value() && is_owner) {
                    keep(value, result, *arm.value);
                }
                else if (_state.has_value() && value.kind == ValueKind::t_owned) {
                    fault("an owner is made and nobody ends it", arm.value);
                }
            }
        }

        const size_t own = keep_subjects(from);
        leave_all(own, arm.value, true);
        _locals.resize(own);
        join(after, _state);
    }

    _state = std::move(after);

    if (!_state.has_value() || result.is_void()) {
        answer(ValueKind::t_none);
    }
    else if (node.yields_a_place) {
        const Place place = named.has_value() && is_one_place ? *named : Place{{}, {}, AST::value_type_of(result)};

        if (node.hands_over) {
            take(place, node);
            answer(ValueKind::t_owned);
        }
        else {
            _value = Value{ValueKind::t_address, place, &node};
        }
    }
    else {
        answer(is_owner ? ValueKind::t_owned : result.is_pointer() ? ValueKind::t_address : ValueKind::t_plain);
    }
}

void StorageAudit::visit_guard(AST::GuardNode &node)
{
    AST::VarDeclNode *decl = node.decl;
    std::optional<State> absent;

    if (node.presence_test != nullptr) {
        only_look(evaluate(node.presence_test), node);
        absent = _state;

        if (decl != nullptr) {
            visitVarDecl(*decl);
        }
    }
    else {
        const Value value = evaluate(node.tested());

        // whether it is there was read before anything ended
        if (decl == nullptr) {
            only_look(value, node, true);
        }

        absent = _state;

        if (decl != nullptr && _state.has_value()) {
            if (owns(decl->type())) {
                keep(value, decl->type(), node);
                fill(Place{Root{decl}, {}, decl->type()}, node);
            }
            else if (value.kind == ValueKind::t_owned) {
                fault(fmt::format("'{}' is given an owner and ends nothing", decl->name_full()), &node);
            }

            _locals.push_back(decl);
        }
    }

    const std::optional<State> bound = std::exchange(_state, std::move(absent));
    const bool is_declared = decl != nullptr && bound.has_value();

    // the binding is not there on this side
    if (is_declared) {
        _locals.pop_back();
    }

    if (node.else_scope != nullptr && _state.has_value()) {
        visitScope(*node.else_scope);
    }

    if (is_declared) {
        _locals.push_back(decl);
    }

    join(_state, bound);
}

void StorageAudit::assume(AST::ExprNode &condition, bool holds)
{
    if (!_state.has_value()) {
        return;
    }

    AST::ExprNode *asked = AST::strip_implicit_casts(&condition);

    if (asked->get_node_type() == AST::NodeType::n_expr_deref) {
        asked = AST::strip_implicit_casts(static_cast<AST::DerefExprNode *>(asked)->operand);
    }

    // the flag beside a value an operand may never have made
    if (asked->get_node_type() == AST::NodeType::n_varref) {
        const auto made = _made_by_flag.find(AST::place_root_of(asked));

        if (made == _made_by_flag.end()) {
            return;
        }

        Cell &now = cell_of(Root{made->second, nullptr});

        if (!holds) {
            now.set(k_unborn);
            return;
        }

        // set where the value is made and nowhere else, so nobody gets here without one
        if (whole_mask(now, made->second->type()) == k_unborn) {
            _state.reset();
            return;
        }

        forget_unborn(now);
        return;
    }

    AST::ExprNode *tag = asked;
    std::optional<int64_t> discriminant;

    if (asked->get_node_type() == AST::NodeType::n_expr_binary) {
        auto &compared = static_cast<AST::BinaryExprNode &>(*asked);
        const std::optional<uint64_t> against = written_number(*AST::strip_implicit_casts(compared.rhs));

        if (compared.op_node->op->type != Token::Type::t_logical_eq || !against.has_value()) {
            return;
        }

        tag = AST::strip_implicit_casts(compared.lhs);
        discriminant = static_cast<int64_t>(*against);
    }

    if (tag->get_node_type() != AST::NodeType::n_member_access) {
        return;
    }

    auto &access = static_cast<AST::MemberAccessNode &>(*tag);
    const std::string &name = access.get_member_name().value();

    if (name != AST::k_optional_has_name && name != AST::k_enum_tag_name) {
        return;
    }

    Place holder = locate(*access.get_base_node().unsafe_ptr<AST::ExprNode>());

    while (holder.type.is_pointer()) {
        holder = behind(std::move(holder));
    }

    if (!holder.is_known() || !is_guarded(holder.type)) {
        return;
    }

    choose_case(holder, discriminant, holds);
}

void StorageAudit::choose_case(const Place &holder, std::optional<int64_t> discriminant, bool holds)
{
    const AST::ComplexType *layout = holder.type.get_complex_type();

    for (const uint32_t part : parts_of(holder.type)) {
        if (part == k_self_part) {
            continue;
        }

        bool is_there = holds;

        if (layout->is_enum_kind()) {
            const AST::ComplexType::EnumCase *owner = layout->case_owning_property(part);
            const bool is_asked = owner != nullptr && discriminant.has_value() && owner->discriminant == *discriminant;

            // that it is not this case says nothing of another
            if (!holds && !is_asked) {
                continue;
            }

            is_there = holds && is_asked;
        }

        Place payload = holder;
        payload.steps.push_back(Step{StepKind::t_part, part});

        change(payload, [&](Cell &cell, const AST::ValueType &, bool) {
            if (cell.parts.empty() && (cell.mask & k_tagged) != 0) {
                cell.mask = (cell.mask & ~k_tagged) | (is_there ? k_whole : k_zero);
            }
        });
    }
}

void StorageAudit::visitIfStatement(AST::IfStatementNode &node)
{
    only_look(evaluate(node.condition), node);

    if (!_state.has_value()) {
        return;
    }

    const std::optional<State> before = _state;
    assume(*node.condition, true);

    if (node.if_scope != nullptr) {
        visitScope(*node.if_scope);
    }

    std::optional<State> then = std::exchange(_state, before);
    assume(*node.condition, false);

    if (node.else_scope != nullptr) {
        visitScope(*node.else_scope);
    }

    join(_state, then);
}

bool StorageAudit::sweep(AST::ExprNode &condition, AST::ScopeNode &body)
{
    AST::ExprNode *asked = AST::strip_implicit_casts(&condition);

    if (asked->get_node_type() != AST::NodeType::n_expr_binary || body.children.size() < 2) {
        return false;
    }

    auto &compared = static_cast<AST::BinaryExprNode &>(*asked);
    const Token::Type op = compared.op_node->op->type;
    const AST::VarDeclNode *counter = AST::place_root_of(compared.lhs);
    const std::optional<uint64_t> to = written_number(*AST::strip_implicit_casts(compared.rhs));

    if (counter == nullptr || counter->name_full().rfind("$__i", 0) != 0 || counter->init_expr == nullptr || !to.has_value()) {
        return false;
    }

    const std::optional<uint64_t> from = written_number(*AST::strip_implicit_casts(counter->init_expr));

    if (!from.has_value()) {
        return false;
    }

    const bool counts_down = op == Token::Type::t_close_angle && *to == 0;
    const bool counts_up = op == Token::Type::t_open_angle && *from == 0;

    if (!counts_down && !counts_up) {
        return false;
    }

    // one step by one, ahead of every use where it counts down and behind them where it counts up
    const AST::NodeReference &step = counts_down ? body.children.front() : body.children.back();

    if (step.node() == nullptr || step.node()->get_node_type() != AST::NodeType::n_assign) {
        return false;
    }

    const auto &written = static_cast<const AST::AssignNode &>(*step.node());
    AST::ExprNode *next = AST::strip_implicit_casts(written.value_expr);

    if (AST::place_root_of(written.target) != counter || next->get_node_type() != AST::NodeType::n_expr_binary) {
        return false;
    }

    const auto &moved = static_cast<const AST::BinaryExprNode &>(*next);
    const Token::Type wanted = counts_down ? Token::Type::t_op_sub : Token::Type::t_op_add;

    if (moved.op_node->op->type != wanted || AST::place_root_of(moved.lhs) != counter
        || written_number(*AST::strip_implicit_casts(moved.rhs)) != uint64_t(1)) {
        return false;
    }

    const uint64_t length = counts_down ? *from : *to;
    _sweeps.emplace_back(counter, length);

    if (length > 0) {
        visitScope(body);
    }

    _sweeps.pop_back();
    return true;
}

void StorageAudit::loop(AST::ExprNode *condition, AST::ScopeNode *body, AST::ScopeNode *step)
{
    if (body == nullptr || condition == nullptr || (step == nullptr && sweep(*condition, *body))) {
        return;
    }

    const AST::ExprNode *asked = AST::strip_implicit_casts(condition);
    const bool never_ends = asked->get_node_type() == AST::NodeType::n_literal_bool
        && static_cast<const AST::LiteralBoolExprNode *>(asked)->get_bool_value();

    std::optional<State> head = _state;
    const size_t faults_before = account.faults.size();
    const uint32_t statement_before = _statement;

    for (size_t round = 0; round < k_loop_rounds; round++) {
        account.faults.resize(faults_before);
        _statement = statement_before;
        _state = head;

        only_look(evaluate(condition), *condition);
        std::optional<State> left = never_ends ? std::nullopt : _state;

        _loops.push_back(LoopExits{_locals.size(), _in_flight, std::nullopt, std::nullopt});

        if (_state.has_value()) {
            visitScope(*body);
        }

        LoopExits exits = std::move(_loops.back());
        _loops.pop_back();
        join(_state, exits.continued);

        if (step != nullptr && _state.has_value()) {
            visitScope(*step);
        }

        std::optional<State> next = head;
        join(next, _state);

        if (!next.has_value() || same(*next, *head)) {
            _state = std::move(left);
            join(_state, exits.broke);
            return;
        }

        head = std::move(next);
    }

    fault("a loop's storage never settles", condition);
}

void StorageAudit::visitWhileStatement(AST::WhileStatementNode &node)
{
    loop(node.condition, node.loop_scope, nullptr);
}

void StorageAudit::visit_for_statement(AST::ForStatementNode &node)
{
    loop(node.condition, node.loop_scope, node.step);
}

void StorageAudit::visit_loop_control(AST::LoopControlNode &node)
{
    if (_state.has_value() && !_loops.empty()) {
        expect_none_waiting(_loops.back().in_flight, node);
    }

    statements(node.unwind);

    if (!_state.has_value() || _loops.empty()) {
        return;
    }

    LoopExits &loop = _loops.back();

    leave_all(loop.locals, &node, true);
    join(node.kind == AST::LoopControlKind::t_break ? loop.broke : loop.continued, _state);
    _state.reset();
}

void StorageAudit::visitReturn(AST::ReturnNode &node)
{
    const Value value = evaluate(node.expr);

    if (!_state.has_value()) {
        return;
    }

    if (node.expr != nullptr) {
        const AST::ValueType wanted = _function != nullptr ? _function->get_return_type() : AST::ValueType::make_unknown();

        if (!wanted.is_pointer() && owns(wanted)) {
            keep(value, wanted, node);
        }
        else if (value.kind == ValueKind::t_owned) {
            fault("an owner is made and nobody ends it", &node);
        }
    }

    expect_none_waiting(0, node);
    statements(node.unwind);
    leave_function(&node);
    _state.reset();
}

void StorageAudit::visit_release(AST::ReleaseNode &node)
{
    const Place place = locate(*node.target);
    end(place, node);
}

void StorageAudit::visit_assign(AST::AssignNode &node)
{
    const Value value = evaluate(node.value_expr);

    if (!_state.has_value()) {
        return;
    }

    size_t from = _locals.size();
    const size_t held = _in_flight;

    // it waits while the place is worked out, and whatever leaves in there leaves it behind
    if (value.kind == ValueKind::t_owned) {
        _in_flight++;
    }

    if (node.target_bind != nullptr) {
        visitVarDecl(*node.target_bind);
    }

    const Place place = locate(*node.target);
    _in_flight = held;

    if (!_state.has_value()) {
        return;
    }

    if (place.type.is_pointer()) {
        if (value.kind == ValueKind::t_owned) {
            fault("an owner is stored where only its address goes", &node);
        }

        // the slot names something else from here on
        if (place.is_known()) {
            if (place.steps.empty()) {
                leave(*place.root.decl, &node);
            }
            else {
                change(place, [&](Cell &cell, const AST::ValueType &, bool) { cell.beyond.clear(); });
            }
        }
    }
    else if (!owns(place.type)) {
        if (value.kind == ValueKind::t_owned) {
            fault("an owner is stored where nothing ends it", &node);
        }

        // a field of what was emptied is no storage to write to
        if (place.is_known() && !place.steps.empty()) {
            uint32_t emptied_at = 0;
            const Mask gone = mask_at(place, &emptied_at) & k_empty;

            if (gone != 0 && emptied_at != _statement) {
                fault(fmt::format("'{}' is written and {}", spell(place), describe(gone)), &node);
            }
        }
    }
    else {
        keep(value, place.type, node);

        // the first write of a static, whose storage started out as zeroes, and is none of them where a function
        // the initializer calls wrote one
        if (node.target->get_node_type() == AST::NodeType::n_expr_static_property
            && static_cast<AST::StaticPropertyExprNode *>(node.target)->seats) {
            if (node.ends_what_was_written == nullptr && !AST::static_stops_in_flight(place.type)) {
                fault("a static is given its value, and what its initializer wrote there ends nowhere", &node);
            }

            cell_of(place.root).set(k_zero);
        }

        // and of a field `init` works out, which no argument filled
        if (node.is_initialization && _function != nullptr && _function->member_kind == AST::MemberKind::t_init
            && place.root.decl == _function->args[0]) {
            change(place, [](Cell &cell, const AST::ValueType &, bool) { cell.set(k_zero); });
        }

        // one element nobody can tell from the others, ended and filled in one step
        const bool is_some = std::any_of(place.steps.begin(), place.steps.end(), [](const Step &step) {
            return step.kind == StepKind::t_part && step.part == k_some_element;
        });
        const std::optional<Cell> before = is_some ? std::optional<Cell>(cell_of(place.root)) : std::nullopt;

        const bool replaces = node.teardown_old != nullptr || node.releases_old;

        // an entry of a literal goes into a slot that is new, unless one ahead of it was lent the slot
        if (replaces && node.fills_literal) {
            const Place slot = node.target_bind != nullptr ? evaluate(node.target_bind->init_expr).place : place;

            if (_state.has_value() && slot.is_known() && mask_at(slot) == k_zero) {
                fault(fmt::format("'{}' was given nothing yet, and what was never there is ended", spell(slot)), &node);
            }
        }

        // it goes on in a local, holes and all, and ends there once the place is whole
        if (node.replaced != nullptr) {
            Cell moved;

            if (place.is_known()) {
                change(place, [&](Cell &cell, const AST::ValueType &, bool is_sure) {
                    moved = cell;
                    cell.set(is_sure ? k_moved : cell.mask | k_moved);
                    cell.emptied_at = _statement;
                });
            }

            cell_of(Root{node.replaced}) = std::move(moved);
            _locals.push_back(node.replaced);
        }
        else if (node.teardown_old != nullptr) {
            if (AST::end_may_run_written_code(place.type, _core)) {
                fault("an old value ends ahead of the new one, and its end may reach the place", &node);
            }

            visitScope(*node.teardown_old);
        }

        if (node.releases_old) {
            end(place, node);
        }

        const bool is_ended = node.teardown_old != nullptr || node.releases_old || node.is_initialization;

        if (!place.is_known() && !is_ended) {
            fault("an owner is stored over one this body does not know and does not end", &node);
        }

        if (_state.has_value() && before.has_value() && (node.teardown_old != nullptr || node.releases_old)) {
            cell_of(place.root) = *before;
        }
        else if (_state.has_value()) {
            fill(place, node);
        }

        if (node.replaced != nullptr && _state.has_value()) {
            visitScope(*node.teardown_old);
        }
    }

    // the subject of a match on the way to the place ends with the scope around it
    from = keep_subjects(from);
    leave_all(from, &node, true);
    _locals.resize(from);
}

void StorageAudit::run(AST::ScopeNode &body, const std::vector<AST::VarDeclNode *> &parameters)
{
    _state.emplace();
    _roots.clear();
    _slots.clear();
    _value.reset();
    _locals.clear();
    _made.clear();
    _loops.clear();
    _chains.clear();
    _made_by_flag.clear();
    _in_flight = 0;
    _statement = 0;

    // the scope's own exit takes the body's locals, and the function's what is left
    for (AST::VarDeclNode *parameter : parameters) {
        if (parameter->has_type() && owns(parameter->type())) {
            cell_of(Root{parameter}).mask = k_whole;
            _locals.push_back(parameter);
        }
    }

    for (const AST::VarDeclNode *lent : _lent) {
        cell_of(Root{lent}).mask = k_whole;
    }

    visitScope(body);
    leave_function(&body);
}

void StorageAudit::run_function(AST::FunctionDeclNode &fn)
{
    _function = &fn;
    _file = fn.declared_in.file;
    _is_written = !AST::RunningCode::is_supplied(fn) && !fn.is_implicitly_generated;

    _lent.clear();
    std::vector<AST::VarDeclNode *> owned;

    for (size_t i = 0; i < fn.args.size(); i++) {
        AST::VarDeclNode *parameter = fn.args[i];

        if (parameter == nullptr) {
            continue;
        }

        if (i >= fn.implicit_arg_count() || parameter->takes_ownership) {
            owned.push_back(parameter);
        }
        else if (parameter->has_type() && owns(parameter->type())) {
            _lent.push_back(parameter);
        }
    }

    run(*fn.body, owned);
}

void StorageAudit::run_root(AST::ScopeNode &root, AST::File &file, AST::Module &module)
{
    _function = nullptr;
    _lent.clear();
    _file = &file;
    _is_written = !module.compiler_supplied;
    run(root, {});
}

namespace
{
    // a body to audit: a function, or the statements of a file
    struct AuditedBody
    {
        AST::FunctionDeclNode *function = nullptr;

        // read by a law at its carriers and by no program: only its doubt counts
        bool is_only_read = false;

        AST::ScopeNode *root = nullptr;
        AST::File *file = nullptr;
        AST::Module *module = nullptr;
    };

    // so many bodies are worth a thread
    constexpr size_t k_bodies_a_share = 128;

    std::vector<AuditedBody> audited_bodies(AST::Bundle &bundle, AST::StorageDoubt doubt)
    {
        std::vector<AuditedBody> bodies;

        for (auto &module : bundle.modules) {
            for (AST::FunctionDeclNode *fn : module->nodes.of_type<AST::FunctionDeclNode>()) {
                // one ownership left alone is no part of the program until something here calls it
                if (fn->region_state != AST::RegionState::t_owned) {
                    continue;
                }

                if (is_emitted(*fn)) {
                    bodies.push_back({ .function = fn });
                }
                else if (doubt == AST::StorageDoubt::t_answered && fn->body != nullptr && !AST::body_is_dormant(*fn) && AST::is_over_law_carrier(*fn)) {
                    bodies.push_back({ .function = fn, .is_only_read = true });
                }
            }

            AST::for_each_semantic_root(*module, [&](AST::File &file, AST::ScopeNode &root) {
                bodies.push_back({ .root = &root, .file = &file, .module = module.get() });
            });
        }

        return bodies;
    }

    void audit_body(StorageAudit &audit, const AuditedBody &body)
    {
        if (body.function == nullptr) {
            audit.run_root(*body.root, *body.file, *body.module);
            return;
        }

        const size_t known = audit.account.faults.size();
        audit.run_function(*body.function);

        if (body.is_only_read) {
            audit.account.faults.resize(known);
        }
    }
};

AST::StorageAccount AST::audit_storage(AST::Bundle &bundle, AST::StorageDoubt doubt)
{
    const std::vector<AuditedBody> bodies = audited_bodies(bundle, doubt);
    const size_t shares = Compiler::share_count(bodies.size(), k_bodies_a_share);

    // every body is audited on its own and nothing is written to the tree, so the shares run side by side.
    // they are put together in the order of the bodies, and the answer is the one a single walk gives
    std::vector<StorageAccount> accounts(shares);

    Compiler::run_shares(bodies.size(), shares, [&](size_t share, size_t first, size_t last) {
        StorageAudit audit(bundle.collector.core_types, doubt);

        for (size_t i = first; i < last; i++) {
            audit_body(audit, bodies[i]);
        }

        accounts[share] = std::move(audit.account);
    });

    StorageAccount whole;

    for (StorageAccount &account : accounts) {
        std::ranges::move(account.faults, std::back_inserter(whole.faults));

        for (const auto &[function, at] : account.doubts) {
            whole.doubts[function] = at;
        }
    }

    return whole;
}

AST::StorageDoubts AST::expect_sound_storage(AST::Bundle &bundle, AST::StorageDoubt doubt)
{
    StorageAccount account = audit_storage(bundle, doubt);

    if (account.faults.empty()) {
        return std::move(account.doubts);
    }

    const StorageFault &first = account.faults.front();

    throw Compiler::InternalCompilerException(
        fmt::format(
            "storage is not accounted for in '{}' ({}): {}. This is a compiler defect, not a source error.",
            first.function, first.location, first.what
        ),
        first.file
    );
}
