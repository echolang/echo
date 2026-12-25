#include "AST/ASTArgumentStorage.h"

#include "AST/ASTConstFold.h"
#include "AST/ASTCopy.h"
#include "AST/ASTHeldAddress.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTModule.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRunWalk.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"

#include <algorithm>
#include <unordered_set>

namespace
{
    typedef AST::Region Region;
    typedef AST::RegionKind RegionKind;
    typedef AST::Regions Regions;
    typedef AST::ValueType ValueType;

    // a path past this many steps names the storage it stopped in, and a type this deep is not followed
    constexpr size_t k_deepest = 8;

    // past this many regions the rest are said as unknown storage, and the set grows no more
    constexpr size_t k_most_regions = 32;

    ValueType plain(const ValueType &type)
    {
        return ValueType::make_mutable(type);
    }

    bool same_type(const ValueType &a, const ValueType &b)
    {
        // equal flags need no copies made to compare
        return a.is_const() == b.is_const() ? a == b : plain(a) == plain(b);
    }

    Region unknown_storage(const ValueType &type = ValueType::make_unknown())
    {
        Region region;
        region.base = region.type = type;
        return region;
    }

    Region rooted(RegionKind kind, const AST::VarDeclNode *root, const ValueType &type)
    {
        Region region;
        region.kind = kind;
        region.root = root;
        region.base = region.type = type;
        return region;
    }

    bool same_region(const Region &a, const Region &b)
    {
        return a.kind == b.kind && a.root == b.root && a.owner == b.owner && a.base == b.base && a.type == b.type
            && a.path == b.path;
    }

    void add(Regions &into, Region region)
    {
        if (into.size() > k_most_regions || std::any_of(into.begin(), into.end(), [&](const Region &known) { return same_region(known, region); })) {
            return;
        }

        into.push_back(into.size() < k_most_regions ? std::move(region) : unknown_storage());
    }

    void add_all(Regions &into, const Regions &from)
    {
        // `from` may be the set being grown
        const Regions copy = from;

        for (const Region &region : copy) {
            add(into, region);
        }
    }

    // one step into each region that is a `whole`; one that only contains it is as much as can be said
    Regions step_into(Regions regions, const ValueType &whole, const AST::Projection &step, const ValueType &type)
    {
        for (Region &region : regions) {
            if (region.type.is_unknown() || !same_type(region.type, whole) || region.path.size() >= k_deepest) {
                continue;
            }

            region.path.push_back(step);
            region.type = type;
        }

        return regions;
    }

    // an address moved or read as another type reaches anywhere in the storage it is in
    Regions coarsened(Regions regions)
    {
        for (Region &region : regions) {
            region.path.clear();
            region.type = region.base = ValueType::make_unknown();
        }

        return regions;
    }

    // a type of the library with a destructor owns what its raw addresses name, and one without only looks
    bool ends_what_it_holds(const AST::ComplexType &type)
    {
        return AST::find_destructor(&type) != nullptr;
    }

    bool lends(const AST::FunctionDeclNode &decl, size_t index)
    {
        return index < decl.args.size() && decl.args[index] != nullptr && decl.args[index]->has_type() && decl.args[index]->type().is_pointer();
    }
};

// everything a body does that gives a name to storage, collected once
struct AST::ArgumentStorage::Facts
{
    const AST::FunctionDeclNode *decl = nullptr;

    std::vector<AST::VarDeclNode *> locals;
    std::unordered_set<const AST::VarDeclNode *> declared;
    std::vector<AST::AssignNode *> assignments;
    std::vector<AST::FunctionCallExprNode *> calls;
    std::vector<AST::AddrOfExprNode *> addresses;
    std::vector<AST::GuardNode *> guards;
    std::vector<AST::ExprNode *> returned;

    // what a value nobody here can read is called with or captures
    std::vector<AST::ExprNode *> let_go;

    // the ones among them a callable is called with, which it may only read
    std::unordered_map<const AST::ExprNode *, const AST::IndirectCallExprNode *> called_with;
    std::unordered_map<const AST::Node *, AST::ExprNode *> chains;

    // what each local addresses or holds
    std::unordered_map<const AST::VarDeclNode *, Regions> given;

    // what was stored through storage that is no local's
    Regions elsewhere;

    // what something other than a local came to name: an object, a static, a closure's environment
    Regions escaped;

    // the ones among them the program's own code put there itself
    Regions kept;

    // what its answer addresses, or what the borrows in it name
    Regions answer;

    // everything but the answer is known, which a call of itself adds to
    bool answering = false;

    // read whole. a cycle asks before it is
    bool done = false;

    // a second round reads what is still given nothing as unknown
    bool settled = false;
    bool grew = false;

    void give(Regions &into, const Regions &names)
    {
        const size_t before = into.size();
        add_all(into, names);
        grew = grew || into.size() > before;
    }
};

namespace
{
    template <typename Facts>
    struct Collect : AST::RecursiveVisitor
    {
        Facts &facts;

        explicit Collect(Facts &facts) : facts(facts) {};

        void visitVarDecl(AST::VarDeclNode &node) override
        {
            facts.locals.push_back(&node);
            facts.declared.insert(&node);
            AST::RecursiveVisitor::visitVarDecl(node);
        }

        void visit_assign(AST::AssignNode &node) override
        {
            facts.assignments.push_back(&node);
            AST::RecursiveVisitor::visit_assign(node);
        }

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            facts.calls.push_back(&node);
            AST::RecursiveVisitor::visitFunctionCallExpr(node);
        }

        void visit_addr_of_expr(AST::AddrOfExprNode &node) override
        {
            facts.addresses.push_back(&node);
            AST::RecursiveVisitor::visit_addr_of_expr(node);
        }

        void visit_guard(AST::GuardNode &node) override
        {
            facts.guards.push_back(&node);
            AST::RecursiveVisitor::visit_guard(node);
        }

        void visit_optional_chain(AST::OptionalChainExprNode &node) override
        {
            facts.chains[node.chain_base] = node.base;
            AST::RecursiveVisitor::visit_optional_chain(node);
        }

        void visit_closure_expr(AST::ClosureExprNode &node) override
        {
            facts.let_go.insert(facts.let_go.end(), node.captured_values.begin(), node.captured_values.end());
            AST::RecursiveVisitor::visit_closure_expr(node);
        }

        void visit_indirect_call_expr(AST::IndirectCallExprNode &node) override
        {
            facts.let_go.insert(facts.let_go.end(), node.arguments.begin(), node.arguments.end());

            for (const AST::ExprNode *argument : node.arguments) {
                facts.called_with.emplace(argument, &node);
            }

            AST::RecursiveVisitor::visit_indirect_call_expr(node);
        }

        void visitReturn(AST::ReturnNode &node) override
        {
            if (node.expr != nullptr) {
                facts.returned.push_back(node.expr);
            }

            AST::RecursiveVisitor::visitReturn(node);
        }

        void visitFunctionDecl(AST::FunctionDeclNode &) override {}
        void visit_type_decl(AST::TypeDeclNode &) override {}
    };

    struct CollectCalls : AST::RunWalk
    {
        AST::ArgumentStorage::Body &body;

        explicit CollectCalls(AST::ArgumentStorage::Body &body) : body(body) {};

        void visitFunctionCallExpr(AST::FunctionCallExprNode &node) override
        {
            if (node.decl != nullptr) {
                body.calls.push_back(&node);
            }

            AST::RunWalk::visitFunctionCallExpr(node);
        }

        void visit_function_ref_expr(AST::FunctionRefExprNode &node) override
        {
            body.addresses_taken.push_back(&node);
            AST::RunWalk::visit_function_ref_expr(node);
        }

        void visit_closure_expr(AST::ClosureExprNode &node) override
        {
            body.closures.push_back(&node);
            AST::RunWalk::visit_closure_expr(node);
        }

    protected:
        // whoever is handed an address runs it, and that is a call or a type
        void runs(const AST::FunctionDeclNode *, const AST::Node &at, AST::RunBy by) override
        {
            if (by != AST::RunBy::t_address) {
                body.running.push_back(&at);
            }
        }

        void runs_by_type(const AST::Node &at) override { body.running.push_back(&at); }
    };

    void walk(const AST::NodeReferenceList &statements, AST::RecursiveVisitor &visitor)
    {
        for (const AST::NodeReference &child : statements) {
            if (child.has()) {
                child.node()->accept(visitor);
            }
        }
    }
};

AST::ArgumentStorage::ArgumentStorage(const AST::LiveBorrows::Questions &questions, AST::RunningCode &code) :
    _ask(questions), _code(code) {}

AST::ArgumentStorage::~ArgumentStorage() = default;

bool AST::ArgumentStorage::same(const AST::Region &a, const AST::Region &b)
{
    return same_region(a, b);
}

bool AST::ArgumentStorage::is_cut_off(const AST::Regions &regions)
{
    return regions.size() > k_most_regions;
}

AST::Region AST::ArgumentStorage::lent(const AST::VarDeclNode &param)
{
    return rooted(RegionKind::t_lent, &param, param.type().pointee());
}

AST::ArgumentStorage::Body &AST::ArgumentStorage::body_of(const AST::FunctionDeclNode *decl, const AST::NodeReferenceList &statements)
{
    std::unique_ptr<Body> &known = _bodies[&statements];

    if (known == nullptr) {
        known = std::make_unique<Body>();
        known->decl = decl;
        known->statements = &statements;

        CollectCalls calls(*known);
        walk(statements, calls);
    }

    return *known;
}

AST::ArgumentStorage::Facts &AST::ArgumentStorage::facts_of(AST::ArgumentStorage::Body &body)
{
    std::unique_ptr<Facts> &known = _facts[&body];

    if (known != nullptr) {
        return *known;
    }

    known = std::make_unique<Facts>();
    Facts &facts = *known;
    facts.decl = body.decl;

    Collect<Facts> collect(facts);
    walk(*body.statements, collect);

    const auto round = [&]() {
        for (VarDeclNode *local : facts.locals) {
            if (local->init_expr != nullptr && local->has_type()) {
                facts.give(facts.given[local], local->type().is_pointer() ? addressed(local->init_expr, facts) : held(local->init_expr, facts));
            }
        }

        for (AssignNode *assignment : facts.assignments) {
            ExprNode *target = AST::strip_implicit_casts(assignment->target);

            if (target == nullptr || assignment->value_expr == nullptr) {
                continue;
            }

            const ValueType type = target->result_type();
            const Regions names = type.is_pointer() ? addressed(assignment->value_expr, facts) : held(assignment->value_expr, facts);

            if (!names.empty()) {
                const Regions into = storage(target, facts);
                store(into, names, facts);

                if (std::any_of(into.begin(), into.end(), [](const Region &region) { return region.kind == RegionKind::t_static || region.kind == RegionKind::t_object; })) {
                    facts.give(facts.kept, names);
                }
            }
        }

        for (GuardNode *guard : facts.guards) {
            if (guard->failure != nullptr) {
                facts.give(facts.given[guard->failure], { unknown_storage() });
            }
        }

        // a pointer whose own slot is lent may be pointed anywhere
        for (AddrOfExprNode *taken : facts.addresses) {
            const ValueType type = taken->result_type();

            if (type.is_pointer() && type.pointee().is_pointer() && taken->operand != nullptr) {
                store(storage(taken->operand, facts), { unknown_storage() }, facts);
            }
        }

        for (FunctionCallExprNode *call : facts.calls) {
            effects(*call, facts);
        }

        for (ExprNode *gone : facts.let_go) {
            if (gone == nullptr) {
                continue;
            }

            const Regions named = held_through(gone->result_type().is_pointer() ? addressed(gone, facts) : held(gone, facts), facts);
            store(named, { unknown_storage() }, facts);

            const auto called = facts.called_with.find(gone);

            if (called == facts.called_with.end()) {
                facts.give(facts.kept, named);
            }

            if (called == facts.called_with.end() || any_keeps(_code.called_back(*called->second))) {
                facts.give(facts.escaped, named);
            }
        }
    };

    for (const bool settled : { false, true }) {
        facts.settled = settled;

        do {
            facts.grew = false;
            round();
        } while (facts.grew);
    }

    facts.answering = true;
    const bool address = facts.decl != nullptr && facts.decl->get_return_type().is_pointer();

    for (const bool settled : { false, true }) {
        facts.settled = settled;

        do {
            facts.grew = false;

            for (ExprNode *value : facts.returned) {
                facts.give(facts.answer, address ? addressed(value, facts) : held_through(held(value, facts), facts));
            }
        } while (facts.grew);
    }

    facts.done = true;
    return facts;
}

AST::ArgumentStorage::Facts *AST::ArgumentStorage::read_whole(const AST::FunctionDeclNode &callee)
{
    if (callee.body == nullptr || callee.is_generic() || AST::body_is_dormant(callee) || callee.is_interface_requirement()) {
        return nullptr;
    }

    Facts &facts = facts_of(body_of(&callee, callee.body->children));
    return facts.done ? &facts : nullptr;
}

AST::Regions AST::ArgumentStorage::said_by_caller(
    const AST::Regions &regions,
    const AST::FunctionDeclNode &callee,
    AST::FunctionCallExprNode &call,
    AST::ArgumentStorage::Facts &facts
)
{
    Regions found;

    for (const Region &region : regions) {
        if (region.kind != RegionKind::t_lent && region.kind != RegionKind::t_held) {
            // a frame that is gone
            add(found, region.kind == RegionKind::t_local ? unknown_storage() : region);
            continue;
        }

        const size_t index = static_cast<size_t>(std::find(callee.args.begin(), callee.args.end(), region.root) - callee.args.begin());

        if (index >= call.arguments.size() || call.arguments[index] == nullptr) {
            add(found, unknown_storage());
            continue;
        }

        add_all(found, from_argument(region, *call.arguments[index], facts));
    }

    return found;
}

// ------------------------------------------------------------------------------------------
// types

bool AST::ArgumentStorage::holds(const AST::ValueType &outer, const AST::ValueType &inner)
{
    auto &asked = _holds[outer];
    const auto known = asked.find(inner);

    if (known != asked.end()) {
        return known->second;
    }

    std::vector<const ComplexType *> seen;
    return asked.emplace(inner, holds(outer, inner, seen, 0)).first->second;
}

bool AST::ArgumentStorage::holds(
    const AST::ValueType &outer,
    const AST::ValueType &inner,
    std::vector<const AST::ComplexType *> &seen,
    size_t depth
)
{
    if (same_type(outer, inner)) {
        return true;
    }

    // deeper than it looks, it may
    if (depth > k_deepest) {
        return true;
    }

    if (outer.is_inline_array()) {
        return holds(outer.array_element(), inner, seen, depth + 1);
    }

    // a word that names storage is not that storage
    if (outer.is_pointer() || outer.is_weak() || outer.is_class() || outer.is_interface() || outer.is_callable()
        || !outer.has_complex_type() || outer.get_complex_type() == nullptr) {
        return false;
    }

    const ComplexType *complex = outer.get_complex_type();

    // a type inside itself holds nothing it was not asked for already
    if (std::find(seen.begin(), seen.end(), complex) != seen.end()) {
        return false;
    }

    seen.push_back(complex);
    const ContainerKind container = _ask.container(outer);

    if (container == ContainerKind::t_views) {
        return false;
    }

    // text owns bytes behind words of its own
    if (container == ContainerKind::t_owns && complex->instantiation_args.empty()
        && same_type(inner, ValueType(ValueTypePrimitive::t_uint8))) {
        return true;
    }

    for (const ValueType &argument : complex->instantiation_args) {
        if (holds(argument, inner, seen, depth + 1)) {
            return true;
        }
    }

    for (size_t i = 0; i < complex->property_count(); i++) {
        const ValueType property = complex->get_property_type(i);

        // storage a raw pointer names may be its own
        if (holds(property.is_pointer() && property.is_nullable() ? property.pointee() : property, inner, seen, depth + 1)) {
            return true;
        }
    }

    return false;
}

bool AST::ArgumentStorage::may_be_one(const AST::ValueType &a, const AST::ValueType &b)
{
    return a.is_unknown() || b.is_unknown() || a.is_void() || b.is_void() || holds(a, b) || holds(b, a);
}

std::vector<AST::ValueType> AST::ArgumentStorage::read_types(const AST::ValueType &type, const AST::HeldAddressReading &reading) const
{
    std::vector<ValueType> found;

    visit_held_addresses(type, reading, _ask.models, [&](HeldAddress, const ValueType &named) {
        if (std::ranges::any_of(found, [&](const ValueType &known) { return same_type(known, named); })) {
            return HeldStep::t_known;
        }

        found.push_back(plain(named));
        return HeldStep::t_go_on;
    });

    return found;
}

const std::vector<AST::ValueType> &AST::ArgumentStorage::held_types(const AST::ValueType &type)
{
    const auto known = _held_types.find(type);
    return known != _held_types.end() ? known->second : _held_types.emplace(type, read_types(type, k_reads_held_types)).first->second;
}

const std::vector<AST::ValueType> &AST::ArgumentStorage::borrowed_types(const AST::ValueType &type)
{
    const auto known = _borrowed_types.find(type);
    return known != _borrowed_types.end() ? known->second : _borrowed_types.emplace(type, read_types(type, k_reads_borrowed_types)).first->second;
}

bool AST::ArgumentStorage::ends_a_borrower(const AST::ValueType &type)
{
    std::vector<const ComplexType *> seen;
    return ends_a_borrower(type, seen);
}

bool AST::ArgumentStorage::ends_a_borrower(const AST::ValueType &type, std::vector<const AST::ComplexType *> &seen)
{
    if (type.is_inline_array()) {
        return ends_a_borrower(type.array_element(), seen);
    }

    const ComplexType *complex = !type.is_pointer() && type.has_complex_type() ? type.get_complex_type() : nullptr;

    if (complex == nullptr || std::find(seen.begin(), seen.end(), complex) != seen.end()) {
        return false;
    }

    // the outermost one's own runs first, with everything still there
    if (!seen.empty() && !RunningCode::is_supplied_type(*complex) && ends_what_it_holds(*complex) && !borrowed_types(type).empty()) {
        return true;
    }

    seen.push_back(complex);
    const std::vector<ValueType> &arguments = complex->instantiation_args;

    if (std::any_of(arguments.begin(), arguments.end(), [&](const ValueType &one) { return ends_a_borrower(one, seen); })) {
        return true;
    }

    for (size_t i = 0; i < complex->property_count(); i++) {
        if (ends_a_borrower(complex->get_property_type(i), seen)) {
            return true;
        }
    }

    return false;
}

void AST::ArgumentStorage::collect_heap(const AST::ValueType &type, std::vector<AST::ValueType> &into, std::vector<const AST::ComplexType *> &seen)
{
    const auto note = [&](const ValueType &kept) {
        if (std::none_of(into.begin(), into.end(), [&](const ValueType &known) { return same_type(known, kept); })) {
            into.push_back(plain(kept));
        }

        collect_heap(kept, into, seen);
    };

    if (type.is_inline_array()) {
        collect_heap(type.array_element(), into, seen);
        return;
    }

    // a handle moved leaves its object where it is
    if (type.is_pointer() || type.is_class() || type.is_interface() || type.is_weak() || type.is_callable()
        || !type.has_complex_type() || type.get_complex_type() == nullptr) {
        return;
    }

    const ComplexType *complex = type.get_complex_type();

    if (std::find(seen.begin(), seen.end(), complex) != seen.end()) {
        return;
    }

    seen.push_back(complex);
    const ContainerKind container = _ask.container(type);

    if (container == ContainerKind::t_views) {
        return;
    }

    if (container == ContainerKind::t_owns && complex->instantiation_args.empty()) {
        note(ValueType(ValueTypePrimitive::t_uint8));
        return;
    }

    for (size_t i = 0; i < complex->property_count(); i++) {
        const ValueType property = complex->get_property_type(i);

        // a raw address may be of an allocation of its own
        if (property.is_pointer() && property.is_nullable()) {
            if (!RunningCode::is_supplied_type(*complex) || ends_what_it_holds(*complex)) {
                note(property.pointee());
            }
        }
        else if (complex->property_is_heap_payload(i)) {
            note(property);
        }
        else {
            collect_heap(property, into, seen);
        }
    }
}

const std::vector<AST::ValueType> &AST::ArgumentStorage::heap_types(const AST::ValueType &type)
{
    const auto known = _heap_types.find(type);

    if (known != _heap_types.end()) {
        return known->second;
    }

    std::vector<ValueType> found;
    std::vector<const ComplexType *> seen;
    collect_heap(type, found, seen);
    return _heap_types.emplace(type, std::move(found)).first->second;
}

AST::Regions AST::ArgumentStorage::narrowed(AST::Regions regions, const AST::ValueType &pointee)
{
    Regions kept;

    for (const Region &region : regions) {
        if (may_be_one(region.type, pointee)) {
            kept.push_back(region);
        }
    }

    return kept.empty() ? coarsened(std::move(regions)) : kept;
}

// ------------------------------------------------------------------------------------------
// what an expression names

AST::Regions AST::ArgumentStorage::storage(AST::ExprNode *place, AST::ArgumentStorage::Facts &facts)
{
    place = AST::strip_implicit_casts(place);

    if (place == nullptr) {
        return { unknown_storage() };
    }

    const ValueType type = place->result_type();

    switch (place->get_node_type()) {
        case NodeType::n_varref: {
            auto &read = static_cast<VarRefNode &>(*place);

            if (!read.is_var()) {
                return { unknown_storage(type) };
            }

            const VarDeclNode &decl = read.get_var().decl();
            const bool param = facts.decl != nullptr && std::find(facts.decl->args.begin(), facts.decl->args.end(), &decl) != facts.decl->args.end();

            // a closure's environment is shared by every copy of it
            if ((!param && !facts.declared.contains(&decl)) || (param && facts.decl->is_closure && facts.decl->args.front() == &decl)) {
                return { unknown_storage() };
            }

            return { rooted(RegionKind::t_local, &decl, type) };
        }

        case NodeType::n_expr_static_property: {
            const VarDeclNode *decl = static_cast<StaticPropertyExprNode &>(*place).decl;
            return { decl != nullptr ? rooted(RegionKind::t_static, decl, type) : unknown_storage(type) };
        }

        case NodeType::n_expr_deref:
            return addressed(static_cast<DerefExprNode &>(*place).operand, facts);

        case NodeType::n_expr_addrof:
            return storage(static_cast<AddrOfExprNode &>(*place).operand, facts);

        case NodeType::n_expr_peel:
            return storage(static_cast<PointerValueNode &>(*place).operand, facts);

        case NodeType::n_expr_move:
            return storage(static_cast<MoveExprNode &>(*place).operand, facts);

        case NodeType::n_expr_retain:
            return storage(static_cast<RetainExprNode &>(*place).operand, facts);

        case NodeType::n_member_access: {
            ExprNode *base = static_cast<MemberAccessNode *>(place)->base_expr();

            if (base == nullptr) {
                return { unknown_storage(type) };
            }

            const ValueType base_type = base->result_type();
            const ValueType owner = AST::value_type_of(base_type);

            if (!owner.has_complex_type() || owner.get_complex_type() == nullptr || owner.is_interface() || owner.is_weak()) {
                return { unknown_storage(type) };
            }

            const auto *property = owner.get_complex_type()->find_property(static_cast<MemberAccessNode &>(*place).get_member_name().value());

            if (property == nullptr) {
                return { unknown_storage(type) };
            }

            const Projection step = Projection::of_field(property->name);

            // a class's field is in the object, whichever handle reached it
            if (owner.is_class()) {
                Region object;
                object.kind = RegionKind::t_object;
                object.owner = owner.get_complex_type();
                object.base = object.type = plain(owner);
                return step_into({ object }, owner, step, owner.get_complex_type()->get_property_type(property->index));
            }

            return step_into(
                base_type.is_pointer() ? addressed(base, facts) : storage(base, facts),
                owner,
                step,
                owner.get_complex_type()->get_property_type(property->index)
            );
        }

        case NodeType::n_expr_index: {
            auto &index = static_cast<IndexExprNode &>(*place);

            if (index.element_call != nullptr) {
                return addressed(index.element_call, facts);
            }

            if (index.base == nullptr) {
                return { unknown_storage(type) };
            }

            const ValueType base_type = index.indexed_base_type();

            if (base_type.is_inline_array()) {
                return step_into(
                    index.base->result_type().is_pointer() ? addressed(index.base, facts) : storage(index.base, facts),
                    base_type,
                    element_step(index.indices.size() == 1 ? index.indices[0] : nullptr),
                    base_type.array_element()
                );
            }

            return coarsened(addressed(index.base, facts));
        }

        case NodeType::n_expr_temp_bind:
            return storage(static_cast<TemporaryBindExprNode &>(*place).body, facts);

        case NodeType::n_expr_chain_base: {
            const auto base = facts.chains.find(place);

            if (base == facts.chains.end() || base->second == nullptr) {
                return { unknown_storage(type) };
            }

            // the payload of what is chained through
            return base->second->result_type().is_pointer() ? addressed(base->second, facts) : coarsened(storage(base->second, facts));
        }

        case NodeType::n_expr_match: {
            auto &matched = static_cast<MatchExprNode &>(*place);
            Regions found;

            for (const MatchExprNode::Arm &arm : matched.arms) {
                if (arm.value != nullptr) {
                    add_all(found, storage(arm.value, facts));
                }
            }

            return found;
        }

        default:
            // an address is not storage of its own, and anything else is a value just made
            return { type.is_pointer() || AST::storage_of(*place) == StorageClass::t_place ? unknown_storage(type) : rooted(RegionKind::t_fresh, nullptr, type) };
    }
}

AST::Regions AST::ArgumentStorage::addressed(AST::ExprNode *address, AST::ArgumentStorage::Facts &facts)
{
    address = AST::strip_implicit_casts(address);

    if (address == nullptr) {
        return { unknown_storage() };
    }

    const ValueType type = address->result_type();
    Regions found;

    switch (address->get_node_type()) {
        case NodeType::n_expr_addrof: {
            ExprNode *operand = static_cast<AddrOfExprNode &>(*address).operand;
            const bool through = operand != nullptr && operand->result_type().is_pointer() && !(type.is_pointer() && type.pointee().is_pointer());
            return through ? addressed(operand, facts) : storage(operand, facts);
        }

        case NodeType::n_expr_peel:
            return addressed(static_cast<PointerValueNode &>(*address).operand, facts);

        case NodeType::n_expr_move:
            return addressed(static_cast<MoveExprNode &>(*address).operand, facts);

        case NodeType::n_expr_retain:
            return addressed(static_cast<RetainExprNode &>(*address).operand, facts);

        case NodeType::n_expr_temp_bind:
            return addressed(static_cast<TemporaryBindExprNode &>(*address).body, facts);

        case NodeType::n_null:
            return {};

        // a table of the program's, which nothing writes
        case NodeType::n_expr_constant_data:
            return {};

        case NodeType::n_type_cast: {
            ExprNode *cast = static_cast<TypeCastNode &>(*address).expr;

            if (cast == nullptr || !cast->result_type().is_pointer()) {
                return { unknown_storage() };
            }

            const bool alike = type.is_pointer() && same_type(type.pointee(), cast->result_type().pointee());
            return alike ? addressed(cast, facts) : coarsened(addressed(cast, facts));
        }

        case NodeType::n_expr_binary:
            add_all(found, coarsened(addressed(static_cast<BinaryExprNode &>(*address).lhs, facts)));
            return found;

        case NodeType::n_expr_null_coalesce:
            add_all(found, addressed(static_cast<NullCoalesceExprNode &>(*address).lhs, facts));
            add_all(found, addressed(static_cast<NullCoalesceExprNode &>(*address).rhs, facts));
            return found;

        case NodeType::n_expr_optional_chain:
            return addressed(static_cast<OptionalChainExprNode &>(*address).continuation, facts);

        case NodeType::n_expr_match:
            for (const MatchExprNode::Arm &arm : static_cast<MatchExprNode &>(*address).arms) {
                if (arm.value != nullptr) {
                    add_all(found, arm.value->result_type().is_pointer() ? addressed(arm.value, facts) : storage(arm.value, facts));
                }
            }

            return found;

        case NodeType::n_expr_call:
            found = answered(static_cast<FunctionCallExprNode &>(*address), facts);
            break;

        case NodeType::n_varref:
        case NodeType::n_member_access:
        case NodeType::n_expr_index:
        case NodeType::n_expr_deref:
        case NodeType::n_expr_static_property:
        case NodeType::n_expr_chain_base:
            // a place that is no address is the storage itself
            if (!type.is_pointer()) {
                return storage(address, facts);
            }

            found = held(address, facts);
            break;

        default:
            return { unknown_storage() };
    }

    if (found.empty()) {
        return facts.settled ? Regions { unknown_storage() } : Regions {};
    }

    return type.is_pointer() ? narrowed(std::move(found), type.pointee()) : found;
}

AST::Regions AST::ArgumentStorage::held(AST::ExprNode *value, AST::ArgumentStorage::Facts &facts)
{
    value = AST::strip_implicit_casts(value);

    if (value == nullptr) {
        return { unknown_storage() };
    }

    const ValueType type = value->result_type();
    const std::vector<ValueType> &named = held_types(type);

    if (named.empty() && !type.is_unknown()) {
        return {};
    }

    Regions found;

    switch (value->get_node_type()) {
        case NodeType::n_varref:
        case NodeType::n_expr_static_property:
        case NodeType::n_expr_deref:
        case NodeType::n_expr_chain_base:
            found = held_in(storage(value, facts), facts);
            break;

        case NodeType::n_member_access:
        case NodeType::n_expr_index: {
            const bool member = value->get_node_type() == NodeType::n_member_access;
            ExprNode *base = member ? static_cast<MemberAccessNode *>(value)->base_expr() : static_cast<IndexExprNode *>(value)->base;
            const bool called = !member && static_cast<IndexExprNode *>(value)->element_call != nullptr;

            // a field of a value just made holds what the value was made with
            if (!called && base != nullptr && !base->result_type().is_pointer() && !base->result_type().is_class()
                && AST::storage_of(*base) != StorageClass::t_place) {
                found = held(base, facts);
                break;
            }

            found = held_in(storage(value, facts), facts);

            // a raw word of the library's names storage its owner has, or was made over
            if (member && base != nullptr && type.is_pointer() && type.is_nullable()) {
                const ValueType owner = AST::value_type_of(base->result_type());

                if (owner.is_struct() && RunningCode::is_supplied_type(*owner.get_complex_type())) {
                    add_all(found, base->result_type().is_pointer() ? addressed(base, facts) : storage(base, facts));
                }
            }

            break;
        }

        case NodeType::n_expr_move:
            return held(static_cast<MoveExprNode &>(*value).operand, facts);

        case NodeType::n_expr_retain:
            return held(static_cast<RetainExprNode &>(*value).operand, facts);

        case NodeType::n_expr_peel:
            return held(static_cast<PointerValueNode &>(*value).operand, facts);

        case NodeType::n_expr_temp_bind:
            return held(static_cast<TemporaryBindExprNode &>(*value).body, facts);

        case NodeType::n_null:
            return {};

        case NodeType::n_expr_null_coalesce:
            add_all(found, held(static_cast<NullCoalesceExprNode &>(*value).lhs, facts));
            add_all(found, held(static_cast<NullCoalesceExprNode &>(*value).rhs, facts));
            return found;

        case NodeType::n_expr_optional_chain:
            return held(static_cast<OptionalChainExprNode &>(*value).continuation, facts);

        case NodeType::n_expr_match:
            for (const MatchExprNode::Arm &arm : static_cast<MatchExprNode &>(*value).arms) {
                if (arm.value != nullptr) {
                    add_all(found, arm.value->result_type().is_pointer() ? held_in(addressed(arm.value, facts), facts) : held(arm.value, facts));
                }
            }

            return found;

        case NodeType::n_expr_call:
            found = answered(static_cast<FunctionCallExprNode &>(*value), facts);
            break;

        // text written in the program, which nothing writes
        case NodeType::n_literal_string:
            return {};

        // the payload wrapped in a `T?`, or a borrow of one
        case NodeType::n_type_cast: {
            ExprNode *cast = static_cast<TypeCastNode &>(*value).expr;
            return cast != nullptr && cast->result_type().is_pointer() ? addressed(cast, facts) : held(cast, facts);
        }

        default:
            return { unknown_storage() };
    }

    // only what a borrow in a value of this type can name
    Regions kept;

    for (const Region &region : found) {
        if (type.is_unknown() || std::any_of(named.begin(), named.end(), [&](const ValueType &one) { return may_be_one(region.type, one); })) {
            kept.push_back(region);
        }
    }

    return kept.empty() ? coarsened(std::move(found)) : kept;
}

AST::Regions AST::ArgumentStorage::held_in(const AST::Regions &regions, AST::ArgumentStorage::Facts &facts)
{
    Regions found;

    for (const Region &region : regions) {
        const std::vector<ValueType> &named = held_types(region.type);

        if (named.empty() && !region.type.is_unknown()) {
            continue;
        }

        switch (region.kind) {
            case RegionKind::t_fresh:
                break;

            case RegionKind::t_local: {
                const auto given = facts.given.find(region.root);

                const bool param = facts.decl != nullptr
                    && std::find(facts.decl->args.begin(), facts.decl->args.end(), region.root) != facts.decl->args.end();

                if (given != facts.given.end()) {
                    add_all(found, given->second);
                }
                else if (!param && facts.settled) {
                    add(found, unknown_storage());
                }

                if (param && region.root->type().is_pointer()) {
                    add(found, lent(*region.root));
                }
                else if (param) {
                    for (const ValueType &one : named.empty() ? held_types(region.root->type()) : named) {
                        add(found, rooted(RegionKind::t_held, region.root, one));
                    }
                }

                break;
            }

            case RegionKind::t_lent:
            case RegionKind::t_held:
                for (const ValueType &one : named) {
                    add(found, rooted(RegionKind::t_held, region.root, one));
                }

                if (named.empty()) {
                    add(found, unknown_storage());
                }

                add_all(found, facts.elsewhere);
                break;

            case RegionKind::t_unknown:
            case RegionKind::t_static:
            case RegionKind::t_object:
                for (const ValueType &one : named) {
                    add(found, unknown_storage(one));
                }

                if (named.empty()) {
                    add(found, unknown_storage());
                }

                break;
        }
    }

    return found;
}

AST::Regions AST::ArgumentStorage::held_through(AST::Regions regions, AST::ArgumentStorage::Facts &facts)
{
    for (size_t before = 0; before != regions.size();) {
        before = regions.size();
        add_all(regions, held_in(regions, facts));
    }

    return regions;
}

// ------------------------------------------------------------------------------------------
// calls

AST::Regions AST::ArgumentStorage::handed(AST::FunctionCallExprNode &call, AST::ArgumentStorage::Facts &facts, const AST::ExprNode *into)
{
    Regions found;

    for (ExprNode *argument : call.arguments) {
        if (argument == nullptr) {
            continue;
        }

        const ValueType type = argument->result_type();
        Regions named = type.is_pointer() ? addressed(argument, facts) : held(argument, facts);
        add_all(found, held_through(argument == into && type.is_pointer() ? held_in(named, facts) : std::move(named), facts));
    }

    return found;
}

void AST::ArgumentStorage::collect_shared(const AST::ValueType &type, AST::Regions &into, std::vector<const AST::ComplexType *> &seen)
{
    if (type.is_pointer()) {
        collect_shared(type.pointee(), into, seen);
        return;
    }

    if (type.is_inline_array()) {
        collect_shared(type.array_element(), into, seen);
        return;
    }

    if (type.is_interface()) {
        add(into, unknown_storage());
        return;
    }

    // what it answers may name whatever it captured
    if (type.is_callable()) {
        for (const ValueType &one : held_types(type.signature().return_type)) {
            add(into, unknown_storage(one));
        }

        return;
    }

    const ValueType whole = type.is_weak() ? type.weak_target() : type;

    if (!whole.has_complex_type() || whole.get_complex_type() == nullptr) {
        return;
    }

    const ComplexType *complex = whole.get_complex_type();

    if (std::find(seen.begin(), seen.end(), complex) != seen.end()) {
        return;
    }

    seen.push_back(complex);

    if (whole.is_class()) {
        Region object;
        object.kind = RegionKind::t_object;
        object.owner = complex;
        add(into, object);
    }

    const auto inside = [&](const ValueType &one) {
        // another handle may have changed what a borrow in the object names
        if (whole.is_class()) {
            for (const ValueType &named : held_types(one)) {
                add(into, unknown_storage(named));
            }
        }

        collect_shared(one, into, seen);
    };

    for (const ValueType &argument : complex->instantiation_args) {
        inside(argument);
    }

    // a container's elements are its own, however it keeps them
    for (size_t i = 0; i < complex->property_count() && _ask.container(whole) == ContainerKind::t_none; i++) {
        inside(complex->get_property_type(i));
    }
}

AST::Regions AST::ArgumentStorage::handed_to_library(
    AST::FunctionCallExprNode &call,
    AST::ArgumentStorage::Facts &facts,
    const AST::ExprNode *into
)
{
    Regions found = handed(call, facts, into);
    std::vector<const ComplexType *> seen;

    for (ExprNode *argument : call.arguments) {
        if (argument != nullptr) {
            collect_shared(argument->result_type(), found, seen);
        }
    }

    // a copy, an operator or a destructor of the program's own may point a borrow anywhere
    for (const FunctionDeclNode *run : _code.called_back(call)) {
        add_all(found, _callbacks[run].elsewhere);
    }

    return found;
}

bool AST::ArgumentStorage::library_keeps(AST::FunctionCallExprNode &call)
{
    if (any_keeps(_code.called_back(call))) {
        return true;
    }

    // one that ends a value, or only reads or walks a container
    if (RunningCode::is_teardown(*call.decl) || (_ask.is_operation(*call.decl) && !_ask.stores_values(*call.decl))) {
        return false;
    }

    Regions shared;
    std::vector<const ComplexType *> seen;

    collect_shared(call.result_type(), shared, seen);

    for (ExprNode *argument : call.arguments) {
        if (argument != nullptr) {
            collect_shared(argument->result_type(), shared, seen);
        }
    }

    // storage of no known object: an interface's, or what a borrow in a shared object names
    return std::any_of(shared.begin(), shared.end(), [](const Region &region) { return region.kind == RegionKind::t_unknown; });
}

AST::Regions AST::ArgumentStorage::answered(AST::FunctionCallExprNode &call, AST::ArgumentStorage::Facts &facts)
{
    const FunctionDeclNode *callee = call.decl;
    const ValueType type = call.result_type();

    if (callee == nullptr) {
        return { unknown_storage() };
    }

    // the library's functions, whose answers name only what they were handed
    if (RunningCode::is_supplied(*callee)) {
        Regions found = handed_to_library(call, facts);

        // an element of a container is a slot of its own
        if (type.is_pointer() && call.arguments.size() == 2 && lends(*callee, 0) && call.arguments[0] != nullptr) {
            const ValueType container = callee->args[0]->type().pointee();

            if (_ask.container(container) == ContainerKind::t_owns && call.arguments[1]->result_type().is_integer_type()) {
                return step_into(addressed(call.arguments[0], facts), container, element_step(call.arguments[1]), type.pointee());
            }
        }

        return found.empty() && type.is_pointer() && facts.settled ? Regions { unknown_storage() } : found;
    }

    // what each `return` names, over the parameters. never read again from inside itself
    if (const Facts *told = facts.answering && facts.decl == callee ? &facts : read_whole(*callee)) {
        return said_by_caller(Regions(told->answer), *callee, call, facts);
    }

    Regions found = handed(call, facts);
    add(found, unknown_storage());
    return found;
}

void AST::ArgumentStorage::store(const AST::Regions &into, const AST::Regions &names, AST::ArgumentStorage::Facts &facts)
{
    for (const Region &region : into) {
        switch (region.kind) {
            case RegionKind::t_fresh:
                break;

            case RegionKind::t_local:
                facts.give(facts.given[region.root], names);
                break;

            // it may be a local's whose address got there
            case RegionKind::t_unknown:
                for (const VarDeclNode *local : facts.declared) {
                    if (local->has_type() && may_be_one(region.type, local->type()) && !held_types(local->type()).empty()) {
                        facts.give(facts.given[local], names);
                    }
                }

                facts.give(facts.elsewhere, names);
                break;

            // read back as unknown whatever is stored there
            case RegionKind::t_static:
            case RegionKind::t_object:
                facts.give(facts.escaped, names);
                break;

            case RegionKind::t_lent:
            case RegionKind::t_held:
                facts.give(facts.elsewhere, names);
                break;
        }
    }
}

void AST::ArgumentStorage::effects(AST::FunctionCallExprNode &call, AST::ArgumentStorage::Facts &facts)
{
    const FunctionDeclNode *callee = call.decl;

    if (callee == nullptr) {
        return;
    }

    Regions names;

    if (RunningCode::is_supplied(*callee)) {
        names = handed_to_library(call, facts);

        if (library_keeps(call)) {
            facts.give(facts.escaped, handed(call, facts));
        }
    }
    else if (Facts *told = read_whole(*callee)) {
        names = said_by_caller(told->elsewhere, *callee, call, facts);
        facts.give(facts.escaped, said_by_caller(told->escaped, *callee, call, facts));
        facts.give(facts.kept, said_by_caller(told->kept, *callee, call, facts));
    }
    else {
        names = handed(call, facts);
        facts.give(facts.escaped, names);
        add(names, unknown_storage());
    }

    // a borrow inside anything it may write to may come to name whatever it was handed
    for (size_t i = 0; i < call.arguments.size() && !names.empty(); i++) {
        ExprNode *argument = call.arguments[i];

        if (argument == nullptr) {
            continue;
        }

        // lent as storage no borrow fits in
        if (lends(*callee, i)) {
            const ValueType pointee = callee->args[i]->type().pointee();

            if (!pointee.is_unknown() && !pointee.is_void() && held_types(pointee).empty()) {
                continue;
            }
        }

        const bool address = argument->result_type().is_pointer();
        const bool only_read = address && lends(*callee, i) && callee->args[i]->type().pointee().is_const();

        // only what it holds a borrow of may be written, and no borrow fits in that
        if (only_read || !address) {
            const std::vector<ValueType> named = held_types(address ? argument->result_type().pointee() : argument->result_type());

            if (!named.empty() && std::all_of(named.begin(), named.end(), [&](const ValueType &one) {
                return !one.is_unknown() && !one.is_void() && !one.has_complex_type() && !one.is_callable() && held_types(one).empty();
            })) {
                continue;
            }
        }

        Regions reached = address ? addressed(argument, facts) : held(argument, facts);
        reached = held_through(only_read ? held_in(reached, facts) : reached, facts);
        reached.erase(std::remove_if(reached.begin(), reached.end(), [&](const Region &region) {
            return !region.type.is_unknown() && held_types(region.type).empty();
        }), reached.end());

        if (!reached.empty()) {
            // what the library keeps of a value inside it is reached through that value's own methods alone
            store(reached, RunningCode::is_supplied(*callee) ? handed_to_library(call, facts, argument) : names, facts);
        }
    }
}

AST::Regions AST::ArgumentStorage::from_argument(const AST::Region &region, AST::ExprNode &argument, AST::ArgumentStorage::Facts &facts)
{
    const bool address = argument.result_type().is_pointer();
    Regions named;

    if (region.kind == RegionKind::t_lent) {
        named = address ? addressed(&argument, facts) : storage(&argument, facts);
    }
    else {
        named = held_through(address ? held_in(addressed(&argument, facts), facts) : held(&argument, facts), facts);
    }

    Regions found;

    for (Region &one : narrowed(std::move(named), region.base)) {
        if (!one.type.is_unknown() && same_type(one.type, region.base) && one.path.size() + region.path.size() <= k_deepest) {
            one.path.insert(one.path.end(), region.path.begin(), region.path.end());
            one.type = region.type;
        }

        add(found, one);
    }

    return found;
}

std::vector<AST::Region> AST::ArgumentStorage::named_through(const AST::VarDeclNode &param)
{
    Regions found;

    if (!param.has_type()) {
        return { unknown_storage() };
    }

    if (param.type().is_pointer()) {
        found.push_back(lent(param));
    }

    for (const ValueType &one : held_types(param.type().is_pointer() ? param.type().pointee() : param.type())) {
        add(found, rooted(RegionKind::t_held, &param, one));
    }

    return found;
}

AST::Regions AST::ArgumentStorage::at_call(
    const AST::Region &region,
    const AST::FunctionDeclNode &callee,
    const std::vector<AST::ExprNode *> &arguments,
    AST::ArgumentStorage::Body &body
)
{
    if (region.kind != RegionKind::t_lent && region.kind != RegionKind::t_held) {
        return { region };
    }

    const size_t index = static_cast<size_t>(std::find(callee.args.begin(), callee.args.end(), region.root) - callee.args.begin());

    if (index >= arguments.size() || arguments[index] == nullptr) {
        return { unknown_storage() };
    }

    return from_argument(region, *arguments[index], facts_of(body));
}

AST::Regions AST::ArgumentStorage::place_of(AST::ExprNode &place, AST::ArgumentStorage::Body &body)
{
    Facts &facts = facts_of(body);
    return place.result_type().is_pointer() ? addressed(&place, facts) : storage(&place, facts);
}

AST::Regions AST::ArgumentStorage::names_of(AST::ExprNode &expr, AST::ArgumentStorage::Body &body)
{
    Facts &facts = facts_of(body);
    return named_by(expr.result_type(), expr.result_type().is_pointer() ? addressed(&expr, facts) : held(&expr, facts), facts);
}

AST::Regions AST::ArgumentStorage::names_of(const AST::VarDeclNode &local, AST::ArgumentStorage::Body &body)
{
    if (!local.has_type()) {
        return { unknown_storage() };
    }

    Facts &facts = facts_of(body);
    return named_by(local.type(), held_in({ rooted(RegionKind::t_local, &local, local.type()) }, facts), facts);
}

AST::Regions AST::ArgumentStorage::named_by(const AST::ValueType &type, AST::Regions regions, AST::ArgumentStorage::Facts &facts)
{
    // where nothing a borrow in it names can hold another, a cast's unknown storage hides none
    const std::vector<ValueType> named = held_types(type);
    const bool deeper = std::any_of(named.begin(), named.end(), [&](const ValueType &one) {
        return one.is_unknown() || one.is_void() || !held_types(one).empty();
    });

    return deeper || type.is_unknown() ? held_through(std::move(regions), facts) : regions;
}

AST::Regions AST::ArgumentStorage::held_behind(AST::ExprNode &address, AST::ArgumentStorage::Body &body)
{
    Facts &facts = facts_of(body);
    return held_through(held_in(addressed(&address, facts), facts), facts);
}

AST::Regions AST::ArgumentStorage::left_lent(AST::ArgumentStorage::Body &body)
{
    Facts &facts = facts_of(body);
    return held_through(facts.elsewhere, facts);
}

AST::Regions AST::ArgumentStorage::left_shared(AST::ArgumentStorage::Body &body)
{
    Facts &facts = facts_of(body);
    return held_through(facts.escaped, facts);
}

AST::Regions AST::ArgumentStorage::put_in_shared(AST::ArgumentStorage::Body &body)
{
    Facts &facts = facts_of(body);
    return held_through(facts.kept, facts);
}

AST::Regions AST::ArgumentStorage::kept_elsewhere(AST::ArgumentStorage::Body &body)
{
    Facts &facts = facts_of(body);
    Regions found = facts.escaped;
    add_all(found, facts.elsewhere);
    return found;
}

void AST::ArgumentStorage::settle_callbacks()
{
    // one may run another inside the library, so each is read again until what they all do is known
    for (bool grew = true; grew;) {
        grew = false;
        _facts.clear();

        for (const FunctionDeclNode *decl : _code.program().callbacks) {
            Body &body = body_of(decl, decl->body->children);
            Callback &known = _callbacks[decl];
            const Regions kept = kept_elsewhere(body);

            const bool keeps = std::any_of(kept.begin(), kept.end(), [](const Region &region) {
                return region.kind == RegionKind::t_unknown || region.kind == RegionKind::t_lent || region.kind == RegionKind::t_held;
            });

            const size_t before = known.elsewhere.size();

            for (const Region &region : left_by(facts_of(body))) {
                if (region.kind != RegionKind::t_lent && region.kind != RegionKind::t_held) {
                    add(known.elsewhere, unknown_storage(region.type));
                }
            }

            grew = grew || (keeps && !known.keeps) || known.elsewhere.size() != before;
            known.keeps = known.keeps || keeps;
        }
    }
}

bool AST::ArgumentStorage::any_keeps(const std::vector<const AST::FunctionDeclNode *> &decls)
{
    return std::any_of(decls.begin(), decls.end(), [&](const FunctionDeclNode *decl) { return _callbacks[decl].keeps; });
}

AST::Regions AST::ArgumentStorage::left_by(AST::ArgumentStorage::Facts &facts)
{
    Regions named = facts.elsewhere;

    add_all(named, facts.answer);
    return named;
}

bool AST::ArgumentStorage::is_named_outside(const AST::ComplexType &environment)
{
    if (!_left_by_values.has_value()) {
        _left_by_values.emplace();

        for (const FunctionDeclNode *decl : _code.program().values) {
            Facts &facts = facts_of(body_of(decl, decl->body->children));
            add_all(*_left_by_values, left_by(facts));
            add_all(*_left_by_values, facts.escaped);
        }
    }

    return std::any_of(_left_by_values->begin(), _left_by_values->end(), [&](const Region &region) {
        return region.kind == RegionKind::t_unknown || (region.kind == RegionKind::t_object && region.owner == &environment);
    });
}

AST::Separation AST::ArgumentStorage::separation(const AST::Region &a, const AST::Region &b)
{
    // two paths from one start: apart at the first field or folded index they differ in, where no two
    // cases of an enum keep their payloads in the same bytes
    const auto part = [&]() {
        ValueType at = a.base;

        for (size_t i = 0; i < std::min(a.path.size(), b.path.size()); i++) {
            const Projection &left = a.path[i];
            const Projection &right = b.path[i];

            if (left.kind != right.kind || (left.kind != ProjectionKind::t_field && left.kind != ProjectionKind::t_element)) {
                break;
            }

            if (left.field != right.field || left.index != right.index) {
                return left.kind == ProjectionKind::t_field && AST::fields_share_bytes(at, left.field, right.field)
                    ? Separation::t_may_be_one
                    : Separation::t_separate;
            }

            at = AST::type_after(at, left);
        }

        return Separation::t_may_be_one;
    };

    const auto either = [&](RegionKind kind) { return a.kind == kind || b.kind == kind; };

    if (either(RegionKind::t_fresh) || !may_be_one(a.type, b.type)) {
        return Separation::t_separate;
    }

    if (either(RegionKind::t_unknown)) {
        return Separation::t_may_be_one;
    }

    // a frame's own storage is nobody else's, and what is named inside it was followed to it
    if (either(RegionKind::t_local)) {
        return a.kind == b.kind && a.root == b.root ? part() : Separation::t_separate;
    }

    if (a.kind == RegionKind::t_lent && b.kind == RegionKind::t_lent && a.root == b.root) {
        return part();
    }

    if (either(RegionKind::t_lent) || either(RegionKind::t_held)) {
        return Separation::t_caller_decides;
    }

    // a static's storage is in no object, and an object is of one class
    if (a.kind != b.kind || a.root != b.root || a.owner != b.owner) {
        return Separation::t_separate;
    }

    return part();
}
