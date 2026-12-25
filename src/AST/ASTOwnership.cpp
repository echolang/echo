#include "AST/ASTOwnership.h"

#include "AST/ASTArgumentFit.h"
#include "AST/ASTConstness.h"
#include "AST/ASTBesideMove.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTArrayLiteral.h"
#include "AST/ASTCast.h"
#include "AST/ASTBundle.h"
#include "AST/ASTFile.h"
#include "AST/ASTRegion.h"
#include "AST/ASTReturnedPlace.h"
#include "AST/ASTCollector.h"
#include "AST/ASTConstructor.h"
#include "AST/ASTControlFlow.h"
#include "AST/ASTConstFold.h"
#include "AST/ASTCopy.h"
#include "AST/ASTOperandKind.h"
#include "AST/ASTOperandSeats.h"
#include "AST/ASTOps.h"
#include "AST/ASTOperatorSemantics.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTExternInterface.h"
#include "AST/ASTZeroValue.h"
#include "AST/ASTNullability.h"
#include "AST/ASTLastRead.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTClone.h"
#include "AST/AssignNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/IfStatementNode.h"
#include "AST/ConstIfNode.h"
#include "AST/ConstExprNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/OperatorNode.h"
#include "AST/GuardNode.h"
#include "AST/ReleaseNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/WhileStatementNode.h"
#include "AST/ForStatementNode.h"
#include "AST/LoopControlNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "Compiler/CompilerException.h"

#include <algorithm>
#include <map>
#include <fmt/core.h>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>

namespace AST
{

namespace
{

    // how a diagnostic names the place a value was arriving at
    const char *describe(ValueDestination destination)
    {
        switch (destination) {
            case ValueDestination::t_declaration: return "declaration";
            case ValueDestination::t_assignment:  return "assignment";
            case ValueDestination::t_initialization: return "initialization";
            case ValueDestination::t_argument:    return "argument";
            case ValueDestination::t_return:      return "return";
            case ValueDestination::t_coalesced:   return "'?\?'";
            case ValueDestination::t_guarded:     return "guard";
            case ValueDestination::t_cast:        return "cast";
        }
        return "destination";
    }

    struct OwnedPlace
    {
        VarDeclNode *root = nullptr;
        std::vector<std::string> path;
    };

    // the local a `mv` names, plus the member path when the operand is `$h->item`. empty path is a
    // whole variable. an index or a static has no root. a place `match` whose completing arms are
    // that same local (`return match { => $a }`) is the whole-variable read
    OwnedPlace owned_place_moved(ExprNode *operand)
    {
        operand = strip_implicit_casts(operand);

        if (operand == nullptr) {
            return {};
        }

        if (operand->get_node_type() == NodeType::n_varref
            || operand->get_node_type() == NodeType::n_member_access) {
            OwnedPlace place;
            place.root = member_path_of(operand, place.path);
            return place;
        }

        if (!value_is_an_address(*operand)) {
            return {};
        }

        auto *match = static_cast<MatchExprNode *>(operand);
        VarDeclNode *root = nullptr;

        for (MatchExprNode::Arm &arm : match->arms) {
            if (arm.scope != nullptr && scope_always_exits(*arm.scope)) {
                continue;
            }

            if (arm.value == nullptr || expression_never_returns(*arm.value)
                || expression_produces_no_value(*arm.value)) {
                continue;
            }

            ExprNode *value = strip_implicit_casts(arm.value);

            if (value == nullptr || value->get_node_type() != NodeType::n_varref) {
                return {};
            }

            VarDeclNode *arm_root = place_root_of(value);

            if (arm_root == nullptr) {
                return {};
            }

            if (root == nullptr) {
                root = arm_root;
            } else if (root != arm_root) {
                return {};
            }
        }

        OwnedPlace place;
        place.root = root;
        return place;
    }

    // the type of the storage `path` names below a value of `type`
    ValueType type_at_path(ValueType type, const std::vector<std::string> &path)
    {
        if (type.is_pointer()) {
            type = type.pointee();
        }

        for (const std::string &segment : path) {
            const ComplexType::Property *prop = type.has_complex_type()
                ? type.get_complex_type()->find_property(segment)
                : nullptr;

            if (prop == nullptr) {
                return ValueType::make_unknown();
            }

            type = prop->type;
        }

        return type;
    }

    // may storage of this type that is all zeroes be ended: a null handle is skipped, and a destructor of
    // the program's is handed a value it could have met
    bool ends_zeroes(const ValueType &type)
    {
        if (type.is_class() || !zero_value_refusal(type).has_value()) {
            return true;
        }

        if (type.is_inline_array()) {
            return ends_zeroes(type.array_element());
        }

        const ComplexType *layout = type.is_struct() ? type.get_complex_type() : nullptr;

        if (layout == nullptr || layout->kind != ComplexTypeKind::t_struct || find_destructor(layout) != nullptr) {
            return false;
        }

        for (size_t i = 0; i < layout->property_count(); i++) {
            const ValueType property = layout->get_property_type(i);

            if (needs_destruction(property) && !ends_zeroes(property)) {
                return false;
            }
        }

        return true;
    }

    bool is_always_true(ExprNode *condition)
    {
        const ExprNode *asked = condition != nullptr ? strip_implicit_casts(condition) : nullptr;

        return asked != nullptr && asked->get_node_type() == NodeType::n_literal_bool
            && static_cast<const LiteralBoolExprNode *>(asked)->get_bool_value();
    }

    bool mentions(ExprNode *expr, const VarDeclNode &decl)
    {
        struct Finder : public RecursiveVisitor
        {
            const VarDeclNode *decl = nullptr;
            bool found = false;

            void visitVarRef(VarRefNode &node) override
            {
                found |= place_root_of(&node) == decl;
                RecursiveVisitor::visitVarRef(node);
            }
        };

        Finder finder;
        finder.decl = &decl;

        if (expr != nullptr) {
            expr->accept(finder);
        }

        return finder.found;
    }

    // every call a body makes, its nested declarations left to their own walk
    struct CallCollector : public RecursiveVisitor
    {
        std::vector<FunctionCallExprNode *> calls;

        void visitFunctionDecl(FunctionDeclNode &) override {}
        void visit_type_decl(TypeDeclNode &) override {}

        void visitFunctionCallExpr(FunctionCallExprNode &node) override
        {
            calls.push_back(&node);
            RecursiveVisitor::visitFunctionCallExpr(node);
        }
    };

    // an explicit `as` is a new owner of the source. `$x as I?` recast is the
    // exception: codegen retains only on the hit path
    bool explicit_cast_copies_source(const TypeCastNode &cast)
    {
        if (cast.is_implcit || cast.expr == nullptr) {
            return false;
        }

        const ValueType to = cast.result_type();

        // one address read as another: nothing arrives, and a copy would be named by nobody
        if (to.is_pointer()) {
            return false;
        }

        const CastLookup lookup = cast_plan_for(*cast.expr, to);
        if (lookup.result != CastLookup::Result::t_ok) {
            return false;
        }

        if (lookup.plan.kind == CastKind::t_interface_recast && to.is_nullable()) {
            return false;
        }

        return true;
    }

}

OwnershipPass::OwnershipPass(Bundle &bundle)
    : _bundle(bundle), _collector(bundle.collector)
{
}

CodeRef OwnershipPass::code_ref_for(const TokenReference &token)
{
    return CodeRef{_current_module, token.make_slice()};
}

TokenReference OwnershipPass::virtual_token(const std::string &value, Token::Type type, const TokenReference &at)
{
    return _current_module->make_virtual_token(value, type, at);
}

// the module a class layout is declared in, for every declared type in the bundle. An instantiation has
// no declaration node of its own, so it answers with its template's module - which is where the
// monomorphizer already homes a function instance, and for the same reason: the tokens a clone copies
// belong to that module's collection
void OwnershipPass::build_type_module_map()
{
    _type_module.clear();

    for (auto &module_ptr : _bundle.modules) {
        for (auto *type_decl : module_ptr->nodes.of_type<TypeDeclNode>()) {
            // **the file, not just the module.** the stdlib is 21 files, so the module's first file is
            // `arr.eco` for every type in it - and a body written there takes its DWARF *file* from the
            // root that holds it while its *line* comes from the type's own token, which is a subprogram
            // no debugger can open. a token with no file of its own (nothing stamped one) leaves
            // the home's file null, and then the module's first file is all there is to say
            File *declared_in = type_decl->name_token.has_value()
                ? type_decl->name_token.value().file()
                : nullptr;

            _type_module[&type_decl->complex_type()] = TypeHome{
                module_ptr.get(),
                declared_in,
                type_decl,
            };
        }
    }
}

void OwnershipPass::synthesize_pending_class_deinits()
{
    build_type_module_map();

    // declared classes first, then the interned instantiations. Two enumerations because a ComplexType
    // reaches the bundle by two routes and only one of them has a declaration node: `class Foo` is
    // embedded on its TypeDeclNode, `Box<int32>` is minted by TypeRegistry::get_or_create_instantiation
    // the map is unordered, so sweeping it directly would synthesize in hash order - and the order
    // declarations are appended in decides the order bodies are emitted in, which is visible in every IR
    // dump. Sorted on the mangled token, which is the one name a ComplexType has that is stable across
    // runs by construction - carried alongside rather than asked for inside the comparator, because
    // mangled_token() builds a fresh recursively-allocated string per call and this sweep runs every round
    // filtered before the key is built: sorting the subset keeps the same relative order
    std::vector<std::pair<std::string, ComplexType *>> candidates;

    auto consider = [&](ComplexType *candidate) {
        if (candidate->is_class_kind() && candidate->deinit() == nullptr) {
            candidates.emplace_back(candidate->mangled_token(), candidate);
        }
    };

    for (const auto &[ct, home] : _type_module) {
        consider(const_cast<ComplexType *>(ct));
    }

    for (ComplexType *inst : _collector.type_registry.instantiations()) {
        consider(inst);
    }

    std::sort(candidates.begin(), candidates.end(), [](const auto &a, const auto &b) {
        return a.first < b.first;
    });

    for (const auto &[mangled, ct] : candidates) {
        // the layout guards, the home lookup and the site all belong to ensure_deinit, which every drop
        // site reaches too - what this sweep contributes is *asking* for a class nothing in this program
        // released, and the order it asks in
        ensure_deinit(ValueType::make_complex(ct), std::nullopt);
    }
}

bool OwnershipPass::run_round()
{
    _changed = false;

    // before the file walks, so the classes nothing released are asked about in the sweep's own sorted
    // order rather than interleaved with whatever the walk ran into
    synthesize_pending_class_deinits();

    find_receiver_movers();

    for (ReceiverMover &mover : _receiver_movers) {
        resolve_receiver_mover(mover);
    }

    for (auto &module_ptr : _bundle.modules) {
        _current_module = module_ptr.get();

        for_each_semantic_root(*module_ptr, [&](File &file, ScopeNode &root) {
            _current_file = &file;

            // the file root is a body in every sense that matters here: codegen synthesizes `main`
            // out of it, so a local declared at file scope owns its value and is destroyed at the
            // end of the program exactly as one in a function is
            for (auto &child : root.children) {
                if (child.has_type<FunctionDeclNode>()) {
                    resolve_function(child.get<FunctionDeclNode>());
                }
            }

            resolve_root(root);
        });
    }

    // **everything this round synthesized, in one place, after every walk.** a deinit or a copy
    // constructor cannot be appended while the walk runs - resolve_function is iterating the very children
    // it would append to - and it cannot be appended per file either, because a deinit is built into the
    // file that declares its *type*, which is not the file being walked. so the whole round drains here.
    //
    // they are picked up on the next round like any other declaration, which is also when their own bodies
    // get walked: a deinit's `$this` is a borrow and owes nothing of its own, and a copy constructor's
    // field-wise assignments are exactly what has to be walked for the retains to appear. publishing set
    // `_changed`, so that round exists
    for (const PendingDecl &pending : _pending_declarations) {
        pending.file->root->add_funcdecl(*pending.decl);
    }
    _pending_declarations.clear();

    refuse_unsettled_consumes();

    return _changed;
}

void OwnershipPass::find_receiver_movers()
{
    _receiver_movers.clear();
    _receiver_mover_index.clear();

    std::unordered_set<const VarDeclNode *> receivers;

    for (auto &module_ptr : _bundle.modules) {
        for (const MoveExprNode *move : module_ptr->nodes.of_type<MoveExprNode>()) {
            const OwnedPlace place = owned_place_moved(move->operand);

            if (place.root != nullptr && !place.path.empty()) {
                receivers.insert(place.root);
            }
        }
    }

    if (receivers.empty()) {
        return;
    }

    for (auto &module_ptr : _bundle.modules) {
        for_each_semantic_root(*module_ptr, [&](File &file, ScopeNode &root) {
            for (auto &child : root.children) {
                if (!child.has_type<FunctionDeclNode>()) {
                    continue;
                }

                FunctionDeclNode &decl = child.get<FunctionDeclNode>();

                if (decl.has_receiver() && !decl.args.empty() && receivers.count(decl.args[0]) > 0) {
                    _receiver_mover_index[&decl] = _receiver_movers.size();
                    _receiver_movers.push_back(ReceiverMover{&decl, module_ptr.get(), &file});
                }
            }
        });
    }
}

OwnershipPass::ReceiverMover *OwnershipPass::receiver_mover_of(const FunctionDeclNode *decl)
{
    const auto found = _receiver_mover_index.find(decl);

    return found != _receiver_mover_index.end() ? &_receiver_movers[found->second] : nullptr;
}

void OwnershipPass::resolve_receiver_mover(ReceiverMover &mover)
{
    // set before the walk, so two movers calling each other end at the second
    if (mover.visited) {
        return;
    }

    mover.visited = true;

    if (mover.decl->body == nullptr || mover.decl->region_state != RegionState::t_open
        || !function_needs_typing(*mover.decl)) {
        return;
    }

    CallCollector collector;
    mover.decl->body->accept(collector);

    for (const FunctionCallExprNode *call : collector.calls) {
        if (ReceiverMover *callee = receiver_mover_of(call->decl)) {
            resolve_receiver_mover(*callee);
        }
    }

    _current_module = mover.module;
    _current_file = mover.file;
    resolve_function(*mover.decl);
}

VarDeclNode *OwnershipPass::borrowed_receiver() const
{
    if (_current_function == nullptr || !_current_function->has_receiver()
        || _current_function->args.empty()) {
        return nullptr;
    }

    VarDeclNode *self = _current_function->args[0];

    return self != nullptr && self->has_type() && self->type().is_pointer() ? self : nullptr;
}

const TokenReference &OwnershipPass::move_site(
    const VarDeclNode *decl,
    const StorageState::Path &path
) const
{
    if (decl == borrowed_receiver()) {
        const auto site = _receiver_move_sites.find(path);

        if (site != _receiver_move_sites.end()) {
            return site->second;
        }
    }

    return decl->token_varname;
}

void OwnershipPass::record_receiver_consumption(FunctionDeclNode &decl)
{
    decl.receiver_consumed_paths.clear();

    if (!decl.has_receiver() || decl.args.empty() || decl.args[0] == nullptr || _exits.empty()) {
        return;
    }

    const VarDeclNode *self = decl.args[0];
    std::set<StorageState::Path> paths;

    for (const StorageState &exit : _exits) {
        if (exit.is_gone(self)) {
            decl.receiver_consumed_paths.push_back({});
            return;
        }

        paths.insert(exit.gone(self).begin(), exit.gone(self).end());
        paths.insert(exit.maybe_gone(self).begin(), exit.maybe_gone(self).end());
    }

    for (const StorageState::Path &path : paths) {
        const bool always = std::all_of(_exits.begin(), _exits.end(), [&](const StorageState &exit) {
            return exit.is_gone(self, path);
        });

        const ValueType type = type_at_path(self->type(), path);

        if (!always && self == borrowed_receiver() && needs_destruction(type)) {
            if (_refused_receiver_paths.insert(path).second) {
                _collector.collect_issue<Issue::ConditionalMove>(
                    code_ref_for(move_site(self, path)), fmt::format(
                        "'{}' owns a resource and is moved out of on only some of the ways out of '{}', "
                        "so its caller could not know whether it is still there. Give it a new value "
                        "before the method returns, or move it on every way out.",
                        place_spelling(self, path),
                        decl.func_name()
                    )
                );
            }

            continue;
        }

        if (always || moves_an_owner(type) || _state.is_gone(self, path)) {
            decl.receiver_consumed_paths.push_back(path);
        }
    }
}

void OwnershipPass::consume_receiver_paths(FunctionCallExprNode &call)
{
    if (call.decl == nullptr || !call.decl->has_receiver() || call.arguments.empty()
        || call.decl->args.empty() || call.decl->args[0] == nullptr
        || call.decl->args[0]->takes_ownership) {
        return;
    }

    if (receiver_mover_of(call.decl) != nullptr && call.decl->region_state != RegionState::t_owned) {
        _unsettled_consumes.push_back(UnsettledConsume{&call, _current_module});
        return;
    }

    std::vector<std::string> base_path;
    VarDeclNode *root = member_path_of(call.arguments[0], base_path);

    for (const auto &extra : call.decl->receiver_consumed_paths) {
        if (root == nullptr) {
            if (moves_an_owner(type_at_path(call.decl->args[0]->type(), extra))) {
                _collector.collect_issue<Issue::PartialMove>(
                    code_ref_for(location_of_expression(call.arguments[0])),
                    fmt::format(
                        "'{}' moves '{}' out of the value it is called on, and this one is not a "
                        "variable or a field of one, so nothing would remember that it is gone. Move "
                        "the value into a variable first, or let '{}' give the field a new value "
                        "before it returns.",
                        call.decl->func_name(),
                        place_spelling(call.decl->args[0], extra),
                        call.decl->func_name()
                    )
                );
            }

            continue;
        }

        std::vector<std::string> path = base_path;
        path.insert(path.end(), extra.begin(), extra.end());

        if (const auto refusal = field_move_refusal(root, path, nullptr)) {
            _collector.collect_issue<Issue::PartialMove>(
                code_ref_for(location_of_expression(call.arguments[0])),
                *refusal
            );
            continue;
        }

        _state.hand_over(root, path);
    }
}

void OwnershipPass::refuse_unsettled_consumes()
{
    std::vector<UnsettledConsume> waiting;

    for (const UnsettledConsume &consume : _unsettled_consumes) {
        const FunctionDeclNode *callee = consume.call->decl;

        if (callee == nullptr) {
            continue;
        }

        if (callee->region_state != RegionState::t_owned) {
            waiting.push_back(consume);
            continue;
        }

        for (const auto &path : callee->receiver_consumed_paths) {
            if (!moves_an_owner(type_at_path(callee->args[0]->type(), path))) {
                continue;
            }

            _collector.collect_issue<Issue::PartialMove>(
                CodeRef{consume.module, location_of_expression(consume.call->arguments[0]).make_slice()},
                fmt::format(
                    "'{}' moves '{}' out of the value it is called on, and it calls back into this "
                    "function, so what it leaves cannot be followed here. Let '{}' give the field a new "
                    "value before it returns.",
                    callee->func_name(),
                    place_spelling(callee->args[0], path),
                    callee->func_name()
                )
            );
        }
    }

    _unsettled_consumes = std::move(waiting);
}

void OwnershipPass::resolve_root(ScopeNode &root)
{
    // t_ready is the in-progress bit: written before the walk so a re-entry does not walk twice.
    // t_owned is written after, and is the mutation gate
    if (_current_file->region_state != RegionState::t_open) {
        return;
    }

    // **the same gate resolve_function has, and for the same reason.** a file root is a body too -
    // codegen synthesizes `main` out of it - and it is walked exactly once, so a "no" derived before
    // the fixpoint settled is never revisited. an unlowered `foreach` is un-answerable on the
    // first round, and a root walked past one leaves every local the loop declares with no drop
    // at all
    if (!body_is_concrete(root)) {
        return;
    }

    _current_file->region_state = RegionState::t_ready;

    _current_function = nullptr;
    forget_body();

    // a file root has no parameters - `main` is synthesized from its statements, and takes none of
    // them from anywhere this pass can see
    read_body(root, {});

    walk_scope(root);
    _current_file->region_state = RegionState::t_owned;
}

void OwnershipPass::forget_body()
{
    _frames.clear();
    _loop_frames.clear();
    _state = {};
    _exits.clear();
    _receiver_move_sites.clear();
    _refused_receiver_paths.clear();
    _refused_in_loop.clear();
    _named.clear();
    _written_elements.clear();
    _seated.clear();
    _temporary_count = 0;
}

void OwnershipPass::read_body(ScopeNode &body, const std::vector<VarDeclNode *> &params)
{
    _current_body = &body;
    _borrow_flow.reset();
    _hoisted_seats.clear();
    _handover_reads = handover_reads_in(body, params);
    _may_leave = has_leaving_arm(body);
}

void OwnershipPass::resolve_function(FunctionDeclNode &decl)
{
    // a template's body says nothing yet: whether a `T $x` local owns anything is only answerable
    // once T is bound. the monomorphizer's clone of it comes back around on a later round
    if (decl.body == nullptr || !function_needs_typing(decl)) {
        return;
    }

    if (decl.region_state != RegionState::t_open) {
        return;
    }

    // a *non*-generic body can still be waiting on one. `$t = $box->get();` in an ordinary function
    // declares a local whose type is the template's `T` until the monomorphizer has both instantiated
    // the call and re-derived the declaration from it - and this pass runs in the same round loop, so
    // it can arrive first. asking needs_destruction then answers "no" for what is really a class, and
    // because a body is processed exactly once that answer would never be revisited: the local would
    // silently never be released
    if (!AST::body_is_concrete(decl)) {
        return;
    }

    decl.region_state = RegionState::t_ready;

    _current_function = &decl;
    forget_body();

    // a by-value parameter of an owning type owns what it was handed - "$items is ours; it is
    // destroyed at the end of this body". seeded into the *body's* frame rather than a frame of its
    // own, and ahead of the body's locals, so reverse-order drops destroy the body's locals first
    // and the parameters last.
    //
    // an *implicit* parameter is skipped by position, because it is never the callee's to destroy: a
    // method's receiver is a borrow of storage the caller owns, and a closure's environment belongs to
    // the callable value that was called, which may well outlive this call. the receiver needed no
    // special case - a borrow is a pointer, so needs_destruction already answered no - but a closure's
    // environment is a class *handle*, and by-value class parameters are exactly the ones this owns
    std::vector<VarDeclNode *> owned_params;
    std::vector<VarDeclNode *> declared_params;

    auto seed_param = [&](VarDeclNode *arg, bool for_handover) {
        if (arg == nullptr) {
            return;
        }

        if (for_handover) {
            declared_params.push_back(arg);
        }

        if (arg->has_type() && needs_destruction(arg->type())) {
            owned_params.push_back(arg);
        }
    };

    if (decl.has_receiver() && !decl.args.empty() && decl.args[0] != nullptr
        && decl.args[0]->takes_ownership) {
        seed_param(decl.args[0], false);
    }

    for (size_t i = decl.implicit_arg_count(); i < decl.args.size(); i++) {
        seed_param(decl.args[i], true);
    }

    // **the explicit parameters only**, for the reason the frame above skips the implicit ones: a
    // receiver is a borrow and a closure's environment belongs to the callable that was called, so
    // neither is this body's to hand over however dead it is afterwards
    read_body(*decl.body, declared_params);

    _frames.push_back(Frame{decl.body, owned_params});
    walk_parameter_defaults(declared_params);

    // a `return` has recorded its own facts, in a method where they are asked for
    if (walk_scope(*decl.body) == ExitKind::t_none || receiver_mover_of(&decl) == nullptr) {
        _exits.push_back(_state);
    }

    record_receiver_consumption(decl);

    _frames.pop_back();
    decl.region_state = RegionState::t_owned;
}

void OwnershipPass::walk_parameter_defaults(const std::vector<VarDeclNode *> &params)
{
    // a written default is the recipe a call clones, never emitted here: what it makes is no local of
    // this body, so nothing it plants or owes may reach the body's own frame
    const StorageState before = _state;
    std::vector<NodeReference> planted_outside = std::exchange(_planted_before, {});
    _frames.push_back(Frame{});

    for (VarDeclNode *arg : params) {
        if (arg == nullptr || arg->init_expr == nullptr) {
            continue;
        }

        const ValueType type = arg->has_type() ? arg->type() : ValueType::make_unknown();
        MaterializationScope scope(*this);
        arg->init_expr = resolve_value_arrival(
            arg->init_expr,
            type,
            arg,
            ValueDestination::t_argument
        );
        arg->init_expr = scope.close(arg->init_expr);
    }

    _frames.pop_back();
    _planted_before = std::move(planted_outside);
    _state = before;
}

bool OwnershipPass::body_is_concrete(ScopeNode &scope) const
{
    return AST::body_is_concrete(scope);
}

ExitKind OwnershipPass::walk_scope(ScopeNode &scope)
{
    // the function body's frame is pushed by resolve_function, which seeds it with the parameters
    // every other scope opens its own
    const bool own_frame = _frames.empty() || _frames.back().scope != &scope;

    if (own_frame) {
        _frames.push_back(Frame{&scope, {}});
    }

    // rebuilt rather than mutated in place: a `return` needs its drops *before* it, and inserting
    // into the vector being iterated is how an off-by-one turns into a dropped statement
    NodeReferenceList rebuilt;
    rebuilt.reserve(scope.children.size());

    const size_t unsure_outside = std::exchange(_unsure, 0);
    std::vector<NodeReference> planted_outside = std::exchange(_planted_before, {});

    if (!own_frame) {
        std::swap(planted_outside, _planted_before);
    }

    bool left = false;

    for (auto &child : scope.children) {
        if (left) {
            // keep the tail in the tree for TypeChecker; codegen stops at the first terminator
            rebuilt.push_back(child);
            continue;
        }

        // what walk_statement hands back is what the scope keeps - normally the statement itself, but a
        // discarded owning temporary is replaced by the declaration that now owns it
        const VarDeclNode *building = child.has() ? literal_built_by(*child.node()) : nullptr;
        const Node *next = &child != &scope.children.back() ? (&child + 1)->node() : nullptr;
        const bool goes_on = next != nullptr && literal_built_by(*next) != nullptr;

        // a hidden local is there for the statement after it, any other for its own elements
        const bool is_piece = building != nullptr || (goes_on && child.has_type<VarDeclNode>());
        const NodeReference kept = is_piece ? walk_piece(child) : walk_last_piece(child);

        if (building != nullptr && !building->statement_temp && !goes_on) {
            _pieces.next_statement();
        }

        rebuilt.insert(rebuilt.end(), _planted_before.begin(), _planted_before.end());
        _planted_before.clear();

        // every value edge either binds a requested temporary or refuses it, and a statement is made
        // of value edges - so nothing may still be pending here. the day a statement kind is added
        // that does not flush, this says so instead of silently dropping the temporary's teardown
        assert(_pending_temporaries.empty() && "a temporary outlived the statement that asked for it");

        if (child.has_type<ReturnNode>()) {
            // a return leaves every enclosing scope at once, so it owes the drops of all of them,
            // innermost frame first. one of the three insertion points in the language: this, the
            // `break`/`continue` arm below, and the end of a scope
            //
            // collected onto the return, not ahead of it: the returned expression may read what is being
            // dropped, and codegen evaluates the expression before running these - see ReturnNode::unwind
            // the floor is 0: a return leaves the function, so no frame outlives it
            collect_unwind(0, child.get_ptr<ReturnNode>()->unwind);

            if (receiver_mover_of(_current_function) != nullptr) {
                _exits.push_back(_state);
            }
        }
        else if (child.has_type<LoopControlNode>()) {
            // **the same edge, with a floor.** a `break` leaves every frame from here down to the loop
            // body's, inclusive - and no further. the frames outside the loop are still live on the
            // other side of the branch, which is the whole of what makes this shorter than a return's
            //
            // Parser::parse_loop_control refuses one outside a loop and builds no node for it, so an
            // empty stack here is a compiler bug rather than a program error
            assert(!_loop_frames.empty() && "a loop exit reached the ownership pass with no enclosing loop");

            auto *loop_exit = child.get_ptr<LoopControlNode>();

            collect_unwind(_loop_frames.back().frame_floor, loop_exit->unwind);

            // **the facts travel with the branch.** where they go is the loop's exit rather than the
            // join after whatever `if` this sits in, so they are recorded on the loop frame and merged
            // by the loop arm. the same edge as the unwind above and for the same reason: this is the
            // point where what the branch carries out of here is known
            StorageState carried = _state;

            // **what outlives the loop.** owning locals of the body (and anything nested in it)
            // die with their frame; carrying them out is how a guard hoist became ConditionalMove
            // on an outer `if`. a Tag is never a frame local (`needs_destruction` is the push
            // gate), so a break-move of one still reaches UseAfterMove after the loop
            for (size_t i = _loop_frames.back().frame_floor; i < _frames.size(); i++) {
                for (const VarDeclNode *local : _frames[i].locals) {
                    carried.forget(local);
                }
            }

            auto &ways = loop_exit->kind == LoopControlKind::t_break
                ? _loop_frames.back().breaks
                : _loop_frames.back().continues;

            ways.push_back(std::move(carried));
        }

        rebuilt.push_back(kept);

        if (statement_exit_kind(child) != ExitKind::t_none) {
            left = true;
        }
    }

    // spliced *before* the question below rather than after. the question reads the scope's statements,
    // and walk_statement is allowed to replace one - a discarded owning temporary comes back as the
    // declaration that now owns it - so asking it of the pre-walk list would answer about a tree that no
    // longer exists
    scope.children = std::move(rebuilt);

    // the scope's own locals, destroyed in reverse declaration order, at the point after its last
    // statement. Skipped when control never reaches that point: whatever left already owes every
    // frame's drops and collected them onto its own ReturnNode::unwind, so a second set here is dead
    // tree.
    //
    // Dead, and not free. It is type-checked, and a drop of a `Box<int32>` local *creates a generic
    // call site* the monomorphizer then instantiates. It also shows up in `-ar`, which is precisely
    // where a duplicated drop is supposed to be diagnosed rather than printed.
    //
    // asked of AST::scope_always_exits rather than re-derived here. testing the *last child* for
    // `ReturnNode` and nothing else would append a full duplicate for a `die` tail, an `if` whose
    // arms both return, and any statement written after a `return`. none of them reach codegen,
    // because gen_scope stops at the first terminated block - so the tree would be wrong and the
    // binary would not, which is the kind of divergence `-ar` exists to make visible.
    //
    // Computed once and handed back. The arms above this one want the same answer about the scope they
    // asked for, and asking it a second time is a second walk of the whole subtree
    const ExitKind exit = scope_exit_kind(scope);

    if (exit == ExitKind::t_none) {
        collect_frame_drops(_frames.back(), scope.children);
    }

    _unsure = unsure_outside;
    _planted_before = std::move(planted_outside);

    if (own_frame) {
        // **a local leaves the moved-from set with its scope.** nothing outside this block can read it
        // or owes it a drop, so carrying it out is carrying an answer about a variable that no longer
        // exists - and the `if` merge one level up reads exactly that set. a value declared *and*
        // handed over inside one arm was being reported as "moved out of on only one branch", against
        // an other branch in which the variable was never declared at all
        for (const VarDeclNode *local : _frames.back().locals) {
            _state.forget(local);
        }

        _frames.pop_back();
    }

    return exit;
}

NodeReference OwnershipPass::walk_statement(const NodeReference &child)
{
    Node *node = child.node();

    if (node == nullptr) {
        return child;
    }

    switch (node->get_node_type()) {
        case NodeType::n_vardecl:
        {
            auto *decl = static_cast<VarDeclNode *>(node);

            const ValueType type = decl->has_type() ? decl->type() : ValueType::make_unknown();

            // `$m['a']++` keeps the address of an entry, and the key is there for as long
            const bool is_planted = _subject_inside != decl;
            _subject_inside = nullptr;

            if (is_planted && type.is_pointer() && !type.is_nullable() && decl->init_expr != nullptr) {
                ExprNode *place = strip_implicit_casts(decl->init_expr);

                if (place->get_node_type() == NodeType::n_expr_addrof) {
                    place = static_cast<AddrOfExprNode *>(place)->operand;
                }

                for (VarDeclNode *key : walk_seats(operand_seats().plan_way(*place, !decl->token_varname.is_minted()))) {
                    _planted_before.push_back(make_ref(key));
                }
            }

            const bool may_be_filled = may_hold_early(*decl, decl->init_expr);

            decl->init_expr = resolve_value_arrival(decl->init_expr, type, nullptr, ValueDestination::t_declaration);

            if (may_be_filled) {
                decl->init_expr = end_what_was_put(*decl, decl->init_expr);
            }

            // tracked *after* the initializer is resolved, so `Buffer $b = mv $b;` cannot mark the
            // variable it is still declaring
            if (needs_destruction(type)) {
                _frames.back().locals.push_back(decl);
            }
            break;
        }

        case NodeType::n_assign:
        {
            auto *assign = static_cast<AssignNode *>(node);

            // a whole-variable target is *written*, not read, so a moved-from variable being re-seated
            // is not a use-after-move. the arm below already says so - it clears the moved state and
            // notes "the variable is live again from here on" - but the walk got there first and
            // reported the write as a read. a field write fills that exact path; a prefix of it
            // (`$h->item` of `$h->item->n =`) is still a use-after-move
            std::vector<Seat> seats;

            if (assign->target != nullptr) {
                seats = operand_seats().plan(*assign, handovers_in(assign->value_expr, &_pieces.stored()));
            }

            if (!seats.empty()) {
                return make_ref(walk_seated_assignment(*assign, seats));
            }

            walk_assignment(*assign);
            break;
        }

        case NodeType::n_func_return:
        {
            auto *ret = static_cast<ReturnNode *>(node);

            const ValueType wanted = _current_function != nullptr
                ? _current_function->get_return_type()
                : ValueType::make_unknown();

            // the implicit move of a returned local lives in resolve_value_arrival, next to the
            // explicit one, so the two cannot disagree about what "moved" means
            ret->expr = resolve_value_arrival(ret->expr, wanted, nullptr, ValueDestination::t_return);
            break;
        }

        // a `break` carries no expression, so there is nothing to walk. its unwind list is filled by
        // walk_scope, which is where _frames is - named here rather than left to `default:`, because that
        // arm calls walk_value_edge on a node that is not an expression
        case NodeType::n_loop_control:
            break;

        case NodeType::n_guard:
        {
            auto *stmt = static_cast<GuardNode *>(node);
            VarDeclNode *decl = stmt->decl;

            // the *declared* type - the non-null one - because that is what the binding holds. derived
            // once: the arrival below and the frame push at the end of this arm are the same question
            const ValueType type = decl != nullptr && decl->has_type()
                ? decl->type()
                : ValueType::make_unknown();

            const bool elide_payload = decl != nullptr
                && elides_guard_hoist_payload(decl->init_expr, stmt->hoisted_subject);

            // **the binding is an ordinary value arrival**, and that is the whole reason `guard` needed no
            // ownership rule of its own: `guard Res $r = $maybe` is a copy of a place, so it retains, and
            // `$r` joins the frame's locals and is released at the scope's end like any other
            const bool may_be_filled = decl != nullptr && may_hold_early(*decl, decl->init_expr);

            if (decl != nullptr) {
                // over a `T?` the optional itself arrives. a protocol guard has an ordinary initializer
                if (stmt->presence_test == nullptr) {
                    decl->init_expr = take_optional(decl->init_expr, ValueDestination::t_guarded);
                }
                else if (elide_payload) {
                    // unwrap of GuardNode::hoisted_subject. skip the copy; mark the hoist after else,
                    // which still owes the holder a drop (and else ($e) still copies)
                    decl->init_expr = walk_expression(decl->init_expr);
                }
                else {
                    decl->init_expr = resolve_value_arrival(
                        decl->init_expr,
                        type,
                        nullptr,
                        ValueDestination::t_declaration
                    );
                }
            }

            if (may_be_filled) {
                decl->init_expr = end_what_was_put(*decl, decl->init_expr);
            }

            // the else arm is walked with the moved-set *saved and restored*, exactly as an `if` arm is:
            // it is a branch, and what it moves out of does not reach the code after the guard
            //
            // **presence_test is an ordinary value arrival**, walked before the branch, in the order
            // GuardNode states: test, then the bound path (already arrived above), then else. today
            // `has_value()` / `has_value()` is a const bool, so skipping it did not miscompile; a presence
            // test that materialises a temporary would silently not be an arrival
            stmt->presence_test = walk_value_edge(stmt->presence_test);

            // the statement form's subject is looked at, never kept
            if (stmt->subject != nullptr) {
                stmt->subject = walk_seated(stmt->subject, false, [this](ExprNode *subject) {
                    MaterializationScope scope(*this, MaterializationScope::BoundValue::t_discarded);
                    read_operand(subject);
                    return scope.close(subject);
                });
            }

            // no merge, though, and that is the difference from an `if`: the arm cannot fall through
            // (Parser::parse_guard refused one that could), so there is no path on which its moves are
            // visible afterwards. taking the union would mark things moved that this statement's
            // continuation can still legitimately read
            //
            // where they *are* visible is wherever the arm went, and nothing here has to arrange that: an
            // arm leaving by `break` recorded them on the enclosing loop's frame as it was walked
            if (stmt->else_scope != nullptr) {
                const StorageState before = _state;

                walk_scope(*stmt->else_scope);

                _state = before;
            }

            // a payload moved out of the hoist on the success path. marked *after* the else arm,
            // which still owes the holder a drop (the error payload). marking in arrive_value would
            // skip that drop
            if (elide_payload) {
                _state.hand_over(stmt->hoisted_subject);
            }

            // **the binding joins the frame after the else arm, not before it.** Parser::parse_guard
            // refuses an else arm that can fall through, so the binding is unreachable there - and while it
            // was pushed first, a `return` inside that arm collected a drop of it. For a class that was a
            // release of a null slot and survivable; for a payload with a written destructor it ran one,
            // on the path that never bound anything
            if (decl != nullptr && needs_destruction(type)) {
                _frames.back().locals.push_back(decl);
            }

            break;
        }

        case NodeType::n_if_statement:
        {
            auto *stmt = static_cast<IfStatementNode *>(node);
            stmt->condition = walk_value_edge(stmt->condition);

            // each arm starts from its own copy of `_state`, and the arms that *reach the code after
            // the `if`* are merged. exclusive arms each writing an owning field once is one
            // initialization on every path, not two. a missing else falls through as `before`; an
            // arm that leaves has already recorded what it carries onto a return or the enclosing
            // loop
            const StorageState before = _state;
            std::vector<StorageState> joining;

            const auto take_joining = [&](ScopeNode *arm) {
                if (arm == nullptr) {
                    joining.push_back(before);
                    return;
                }

                _state = before;

                if (walk_scope(*arm) == ExitKind::t_none) {
                    joining.push_back(std::move(_state));
                }
            };

            take_joining(stmt->if_scope);
            take_joining(stmt->else_scope);
            join_exclusive(before, std::move(joining));
            break;
        }

        case NodeType::n_while_statement:
        {
            auto *stmt = static_cast<WhileStatementNode *>(node);

            // no step: a `while`'s condition *is* its step, and so is the advance of the `foreach` that
            // lowers into one
            walk_loop(stmt->condition, stmt->loop_scope, nullptr);
            break;
        }

        case NodeType::n_for_statement:
        {
            auto *stmt = static_cast<ForStatementNode *>(node);

            walk_loop(stmt->condition, stmt->loop_scope, stmt->step);
            break;
        }

        case NodeType::n_scope:
        {
            walk_scope(*static_cast<ScopeNode *>(node));
            break;
        }

        case NodeType::n_func_decl:
            // resolved as its own body, from the file root's children. a nested declaration is not
            // part of the enclosing scope's flow
            break;

        default:
        {
            ExprNode *original = child.is_expression_node() ? child.unsafe_ptr<ExprNode>() : nullptr;

            // **the one edge that discards what it read**, which is what lets a borrow-returning call
            // be chained: `$r->header('a')->header('b');` produces a `Request&` nothing reads, so the
            // literals' temporaries are bound for the statement rather than refused as addresses that
            // could escape it. see MaterializationScope::BoundValue
            _statement_match = original;
            ExprNode *expr =
                walk_value_edge(original, MaterializationScope::BoundValue::t_discarded);

            // a statement that *is* an expression discards whatever it evaluated to. when that value
            // owns something - `Buffer(...);` or `Res(...);` written for its side effects - nothing
            // would ever destroy it
            //
            // bound to a synthesized local rather than reported, because there is a correct answer and
            // it costs one node: the frame now owns it and drops it at the end of the scope, through
            // exactly the machinery a named local uses. a *place* is somebody else's already, which is
            // what the second test excludes
            if (expr != nullptr && !is_place_expression(*expr) && needs_destruction(expr->result_type())) {
                return make_ref(bind_discarded_temporary(expr));
            }

            // the flush above may have wrapped the statement in the node that owns its temporary, and
            // this is the statement's own edge - the one position where the replacement is a
            // NodeReference rather than a field
            if (expr != nullptr && expr != original) {
                return NodeReference(expr->get_node_type(), expr);
            }

            break;
        }
    }

    return child;
}

void OwnershipPass::walk_assignment(AssignNode &assign)
{
    // **the target refuses.** writing into a member or an element of a value with no storage of
    // its own: the bytes are destroyed at the end of this statement, so nothing will ever read
    // what was written. refused rather than bound, which is also what keeps AssignNode::target a
    // place - the wrapper would not be one
    MaterializationScope target_scope(*this, "writing to", "would be lost, because the value is destroyed at the end of this statement");

    const OwnedPlace fill = owned_place_moved(assign.target);

    if (fill.root == nullptr || !fill.path.empty()) {
        _fill_root = fill.root;
        _fill_path = fill.path;
        assign.target = walk_expression(assign.target);
        _fill_root = nullptr;
        _fill_path.clear();
    }

    target_scope.close(assign.target);

    if (!assign.fills_literal) {
        note_written(assign.target);
    }

    const ValueType target_type =
        assign.target != nullptr ? value_result_type(*assign.target) : ValueType::make_unknown();

    // keyed on hands_over_value rather than on is_initialization. both are set by the
    // synthesized field-wise constructor, but a *hand-written* constructor writes fresh
    // storage too and its transfers stay visible - it says `$this->data = mv $data`. so
    // its `$this->inner = $other->inner` is an ordinary assignment, and reaches the copy
    // constructor rather than silently moving out of a borrowed source
    assign.value_expr = resolve_value_arrival(
        assign.value_expr,
        target_type,
        nullptr,
        assign.hands_over_value
            ? ValueDestination::t_initialization
            : ValueDestination::t_assignment
    );

    // the value took what the target is a part of
    if (fill.root != nullptr && !fill.path.empty() && needs_destruction(target_type)) {
        const std::vector<std::string> holder(fill.path.begin(), fill.path.end() - 1);

        if (_state.is_gone(fill.root, holder)) {
            _collector.collect_issue<Issue::UseAfterMove>(
                code_ref_for(location_of_expression(assign.target)),
                fmt::format(
                    "'{}' has been moved out of.",
                    place_spelling(fill.root, holder)
                )
            );
        }
    }

    // a constructor's first write is of a field of its own. what lies in one of those was filled with it,
    // and `$this = Request(...)` filled every one of them
    std::vector<std::string> written;
    const bool is_of_a_field = assign.is_initialization && assign.target != nullptr
        && assign.target->get_node_type() == NodeType::n_member_access;
    const VarDeclNode *made = is_of_a_field ? member_path_of(assign.target, written) : nullptr;
    const bool is_replaced = is_of_a_field
        && (made == nullptr || written.size() > 1 || _state.was_filled(made, {}));
    bool is_first = assign.is_initialization && !is_replaced;

    // **a class target releases whatever it held, and codegen orders the sequence.**
    //
    // It cannot be a node with a place of its own the way a struct's teardown is. The release
    // needs the old handle out of the slot codegen has already addressed, and a class target
    // may be `$node->next` or an element, whose index expression must not be evaluated twice.
    // So the flag says *that* the old reference is owed a release, and gen_assign says *when* -
    // retain the new value, read the old handle, store, release the old.
    //
    // It also lifts the whole-variable restriction below. Writing an owning *struct* into a
    // field is the unspecified partial-ownership case, but a class field holds one handle and
    // replacing it is completely defined. That is what makes `$node->next = $other` - and so
    // any linked structure at all - expressible
    // "a copy of this is one more reference" is exactly what AST::classify_copy answers with
    // t_retain, and it is already the compiler's one classifier - asked rather than respelled,
    // so the next reference-counted kind does not have to find this site
    if (!is_first && classify_copy(target_type) == CopyKind::t_retain) {
        std::vector<std::string> retain_path;
        VarDeclNode *root =
            assign.target != nullptr ? member_path_of(assign.target, retain_path) : nullptr;

        // a moved-from place owes nothing: the reference travelled with the value, and the
        // handle still sitting in the slot is somebody else's. releasing it here would be the
        // second release of one reference. an index target (no root) always still holds
        // what it was given
        assign.releases_old = root == nullptr
            || !_state.is_gone(root, retain_path);

        // a callable's teardown is uniform and needs no per-type deinit - see emit_drop
        if (assign.releases_old && target_type.is_class()) {
            // the release codegen emits here calls the same thunk a scope-exit release does,
            // so the deinit has to exist by the time it is reached
            ensure_deinit(target_type, location_of_expression(assign.target));
        }

        if (root != nullptr) {
            // the assignment re-seats it: it holds a value again, so it is readable again and
            // owes a release again at the end of its scope
            _state.fill(root, retain_path);
        }
        return;
    }

    // an element of a literal that names the array it goes into may have filled any of them
    if (assign.is_initialization && assign.fills_literal && fills_a_written_element(assign)) {
        assign.is_initialization = false;
        is_first = false;
    }

    // an initialization owes no teardown - the storage is fresh - but that is only true of the
    // *first* one. a constructor writing the same owning field twice would leak whatever the
    // first write built, and nothing further down would notice, because both writes claim there
    // was nothing there. so the claim is checked rather than trusted
    if (is_first && needs_destruction(target_type)) {
        std::vector<std::string> path;

        if (VarDeclNode *root = member_path_of(assign.target, path)) {
            if (!_state.fill_fresh(root, path)) {
                _collector.collect_issue<Issue::GenericError>(
                    code_ref_for(assign.token_assign), fmt::format(
                        "'{}' is initialized twice, and '{}' owns a resource - the value the first "
                        "write built would never be destroyed. Build it once, or assign the whole "
                        "variable instead so the old value is torn down.",
                        place_spelling(root, path),
                        target_type.get_type_desciption()
                    )
                );
            }
        }
    }

    // "the old value is destroyed, the new one is built in place" - a whole local, a
    // member path, a static property, and a container element whose address was bound
    // once. a raw pointer element stays refused: taking `&$p[$i]` would be an
    // UnsafePromotion, and the slot is storage nothing is accounting for
    if (!is_first && needs_destruction(target_type)) {
        bind_indexed_target(assign);

        std::vector<std::string> path;

        // null-guards its own argument, so a targetless assignment answers null here too
        VarDeclNode *root = member_path_of(assign.target, path);

        if (root != nullptr) {
            // whatever the place held is being replaced, so it is destroyed first - unless
            // it holds nothing, having been moved out of already
            //
            // carried *on* the assignment rather than pushed ahead of it: gen_assign
            // runs these after the right-hand side and before the store, which is the
            // only window in which both the old value and the new one exist
            if (!_state.is_gone(root, path)) {
                auto &teardown = _current_module->nodes.emplace_back<ScopeNode>();
                const MovedPlace moved = move_old_value(assign, target_type, path.size());

                emit_remaining_drops(root, path, target_type, teardown.children, moved.decl != nullptr ? &moved : nullptr);

                if (!teardown.children.empty()) {
                    assign.teardown_old = &teardown;
                }
                else {
                    assign.replaced = nullptr;
                }
            }

            // the variable is live again from here on - a whole write clears every hole,
            // a field write fills that path
            _state.fill(root, path);

            if (path.empty()) {
                _state.fill_fresh(root, path);
            }
        }
        else if (assign.target != nullptr
            && assign.target->get_node_type() == NodeType::n_expr_static_property) {
            auto &source = *static_cast<StaticPropertyExprNode *>(assign.target);
            auto &teardown = _current_module->nodes.emplace_back<ScopeNode>();

            if (const MovedPlace moved = move_old_value(assign, target_type, 0); moved.decl != nullptr) {
                emit_drop(moved.decl, path, target_type, teardown.children);
            }
            else {
                auto &place = _current_module->nodes.emplace_back<StaticPropertyExprNode>(
                    source.token_name,
                    source.owner,
                    source.decl,
                    source.index
                );

                // the declaration lives on the template, so without `resolved` the drop
                // is `$deinit` of `T` and codegen ICEs at the assignment
                place.resolved = source.resolved;
                place.init = source.init;
                place.deinit = source.deinit;

                emit_drop_of_place(&place, target_type, source.token_name, teardown.children);
            }

            if (!teardown.children.empty()) {
                assign.teardown_old = &teardown;
            }
            else {
                assign.replaced = nullptr;
            }
        }
        else {
            const bool pointer_element = assign.target != nullptr
                && assign.target->get_node_type() == NodeType::n_expr_index
                && static_cast<IndexExprNode *>(assign.target)->element_call == nullptr;

            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(assign.token_assign),
                pointer_element
                    ? fmt::format(
                        "Cannot assign a '{}' through a pointer element - it owns a resource, "
                        "and what the slot holds is storage nothing is accounting for, so there "
                        "is no old value here to destroy. Use `mem::take` to end what is there, "
                        "then `mem::init` to seat the new value.",
                        target_type.get_type_desciption()
                    )
                    : fmt::format(
                        "Cannot assign a '{}' here - it owns a resource, and this place is not "
                        "a variable, a field or a container element whose address can be bound.",
                        target_type.get_type_desciption()
                    )
            );
        }
    }
}

OwnershipPass::MovedPlace OwnershipPass::move_old_value(AssignNode &assign, const ValueType &type, size_t depth)
{
    MovedPlace moved;

    if (!end_may_run_written_code(type, _collector.core_types)) {
        return moved;
    }

    auto &type_node = _current_module->nodes.emplace_back<TypeNode>(ValueType::make_mutable(type));
    moved.decl = &_current_module->nodes.emplace_back<VarDeclNode>(
        virtual_token(fmt::format("$__old{}", ++_temporary_count), Token::Type::t_varname, assign.token_assign),
        &type_node
    );
    moved.depth = depth;
    assign.replaced = moved.decl;
    return moved;
}

ScopeNode &OwnershipPass::walk_seated_assignment(AssignNode &assign, const std::vector<Seat> &seats)
{
    auto &scope = _current_module->nodes.emplace_back<ScopeNode>();
    std::vector<NodeReference> planted_outside = std::exchange(_planted_before, {});
    _frames.push_back(Frame{&scope, {}});

    for (VarDeclNode *decl : walk_seats(seats)) {
        scope.children.push_back(make_ref(decl));
    }

    walk_assignment(assign);

    // what was planted while they were walked is read by them
    scope.children.insert(scope.children.begin(), _planted_before.begin(), _planted_before.end());
    scope.children.push_back(make_ref(assign));
    collect_frame_drops(_frames.back(), scope.children);

    for (const VarDeclNode *local : _frames.back().locals) {
        _state.forget(local);
    }

    _frames.pop_back();
    _planted_before = std::move(planted_outside);
    _changed = true;
    return scope;
}

void OwnershipPass::join_exclusive(
    const StorageState &before,
    std::vector<StorageState> joining,
    const std::string &remedy
)
{
    _state = before;

    if (joining.empty()) {
        return;
    }

    for (const auto &[decl, path] : _state.join(joining)) {
        report_conditional_move(decl, remedy, path);
    }
}

template<typename Walk>
ExprNode *OwnershipPass::walk_skippable_operand(
    ExprNode *operand,
    const std::string &op,
    Walk &&walk
)
{
    const StorageState before = _state;
    ++_unsure;
    operand = walk(operand);
    --_unsure;

    std::vector<StorageState> joining;
    joining.push_back(before);

    if (operand == nullptr || !expression_never_returns(*operand)) {
        joining.push_back(std::move(_state));
    }

    join_exclusive(before, std::move(joining), fmt::format(
        "Move it before the '{}', whose right side does not always run.",
        op
    ));

    return operand;
}

template<typename Walk>
ExprNode *OwnershipPass::walk_found_again(OptionalChainExprNode &chain, Walk &&walk)
{
    const StorageState before = _state;
    ++_unsure;
    ExprNode *continuation = walk(chain.continuation);
    --_unsure;

    const StorageState after = std::exchange(_state, before);
    StorageState absent = before;

    // an argument the call takes over was made ahead of the question, so it ends on the way without the call
    for (VarDeclNode *seat : _seated) {
        if (after.is_gone(seat) && !before.is_gone(seat)) {
            std::vector<std::string> path;
            emit_remaining_drops(seat, path, seat->type(), chain.ended_if_absent);
            absent.hand_over(seat);
        }
    }

    std::vector<StorageState> joining = { absent };

    if (!expression_never_returns(*continuation)) {
        joining.push_back(after);
    }

    join_exclusive(before, std::move(joining), "Move it before the '?->', whose right side does not always run.");
    return continuation;
}

template<typename Walk>
ExprNode *OwnershipPass::walk_ended_operand(ExprNode *operand, Walk &&walk)
{
    const size_t unsure_outside = std::exchange(_unsure, 0);
    _frames.push_back(Frame{});

    operand = walk(operand);

    std::vector<NodeReference> drops;
    collect_frame_drops(_frames.back(), drops);

    for (const VarDeclNode *local : _frames.back().locals) {
        _state.forget(local);
    }

    _frames.pop_back();
    _unsure = unsure_outside;

    if (operand == nullptr || drops.empty()) {
        return operand;
    }

    auto &bind = _current_module->nodes.emplace_back<TemporaryBindExprNode>(
        operand,
        location_of_expression(operand)
    );
    bind.teardown = std::move(drops);
    _changed = true;

    return &bind;
}

void OwnershipPass::plant_made_flag(VarDeclNode &made)
{
    const TokenReference name_token = virtual_token(
        fmt::format("$__made{}", ++_temporary_count),
        Token::Type::t_varname,
        made.token_varname
    );

    auto &type_node = _current_module->nodes.emplace_back<TypeNode>(ValueType(ValueTypePrimitive::t_bool));
    auto &flag = _current_module->nodes.emplace_back<VarDeclNode>(name_token, &type_node);

    flag.init_expr = &_current_module->nodes.emplace_back<LiteralBoolExprNode>(
        virtual_token("false", Token::Type::t_bool_literal, made.token_varname)
    );

    made.made_flag = &flag;
    _planted_before.push_back(make_ref(flag));
    _changed = true;
}

// **the one loop walk**, which both loop statements above go through. what a `for` adds is the step, and
// it is walked *inside* the loop's frame and after the body: it runs on the fall-through and on every
// `continue`, so a temporary it materializes lives and dies there, once per iteration
void OwnershipPass::walk_loop(ExprNode *&condition, ScopeNode *body, ScopeNode *step)
{
    const StorageState entered = _state;

    // a value edge, and the one that most needs to be: a temporary bound here is bound and
    // destroyed *inside* the block the condition is evaluated in, once per iteration. hoisting
    // it to the statement would acquire it every turn and release it once
    condition = walk_ended_operand(condition, [this](ExprNode *tested) {
        return walk_value_edge(tested);
    });

    if (body == nullptr) {
        return;
    }

    std::unordered_set<const VarDeclNode *> outer;
    for (const auto &frame : _frames) {
        outer.insert(frame.locals.begin(), frame.locals.end());
    }

    const StorageState tested = _state;

    // the frame walk_scope is about to push for the body, recorded here rather than inside
    // it: walk_scope does not know whose scope it has been handed, and its `own_frame` test
    // only tells it whether the frame it needs is already there
    _loop_frames.push_back(LoopFrame{_frames.size(), {}, {}});

    const ExitKind body_exit = walk_scope(*body);
    std::vector<StorageState> rounds;

    if (body_exit == ExitKind::t_none) {
        rounds.push_back(_state);
    }

    const std::vector<StorageState> &continued = _loop_frames.back().continues;
    rounds.insert(rounds.end(), continued.begin(), continued.end());

    const LoopFrame frame = std::move(_loop_frames.back());
    _loop_frames.pop_back();

    // the step is part of an iteration, and a way out in it is the next loop's further out, as one in the
    // condition is. a `for` whose body always leaves reaches it only through a `continue`, and
    // through nothing at all when there is none; it is walked either way, because codegen
    // emits the block either way and an unwalked scope is a block with no drops in it
    if (step != nullptr) {
        const bool is_reached = !rounds.empty();
        _state = tested;

        for (const auto &[decl, path] : _state.join(rounds)) {
            StorageState one;
            one.hand_over(decl, path);
            refuse_moves_in_loop(entered, one, outer);
        }

        walk_scope(*step);
        rounds.clear();

        if (is_reached) {
            rounds.push_back(_state);
        }
    }

    // a `break` runs once, but the loop can be left through its condition too, where the value never
    // went. AST::scope_exit_kind answers nothing about a trip count, `while (true)` included, so a move
    // on the way to one is refused with the rest
    for (const StorageState &way : rounds) {
        refuse_moves_in_loop(entered, way, outer);
    }

    for (const StorageState &way : frame.breaks) {
        refuse_moves_in_loop(tested, way, outer);
    }

    // **each round starts where the first one did**, or what was planted in the body is wrong for one of them
    for (const StorageState &way : rounds) {
        refuse_fills_in_loop(entered, way, outer);
    }

    std::vector<StorageState> after = frame.breaks;

    if (!is_always_true(condition)) {
        after.push_back(tested);
    }

    _state = tested;

    for (const auto &[decl, path] : _state.join(after)) {
        if (_refused_in_loop.count({decl, path}) == 0) {
            report_conditional_move(decl, "Give it a new value on every way out of the loop, or on none.", path);
        }
    }
}

bool OwnershipPass::is_judged_in_loop(
    const VarDeclNode *decl,
    const StorageState::Path &path,
    const std::unordered_set<const VarDeclNode *> &outer
)
{
    const bool of_receiver = decl == borrowed_receiver();

    if (!of_receiver && outer.count(decl) == 0) {
        return false;
    }

    if (of_receiver && (!needs_destruction(type_at_path(decl->type(), path))
        || !_refused_receiver_paths.insert(path).second)) {
        return false;
    }

    return _refused_in_loop.insert({decl, path}).second;
}

void OwnershipPass::refuse_moves_in_loop(
    const StorageState &entered,
    const StorageState &left,
    const std::unordered_set<const VarDeclNode *> &outer
)
{
    for (const VarDeclNode *decl : left.touched()) {
        for (const StorageState::Path &path : left.gone(decl)) {
            if (entered.is_gone(decl, path) || !is_judged_in_loop(decl, path, outer)) {
                continue;
            }

            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(move_site(decl, path)), fmt::format(
                    "'{}' is moved out of inside a loop, so the next iteration would move a "
                    "value that is no longer there. Move it after the loop, or declare it "
                    "inside one.",
                    place_spelling(decl, path)
                )
            );
        }
    }
}

void OwnershipPass::refuse_fills_in_loop(
    const StorageState &entered,
    const StorageState &left,
    const std::unordered_set<const VarDeclNode *> &outer
)
{
    for (const VarDeclNode *decl : entered.touched()) {
        for (const StorageState::Path &path : entered.gone(decl)) {
            if (left.is_gone(decl, path) || !needs_destruction(type_at_path(decl->type(), path))
                || !is_judged_in_loop(decl, path, outer)) {
                continue;
            }

            _collector.collect_issue<Issue::ConditionalMove>(
                code_ref_for(move_site(decl, path)), fmt::format(
                    "'{}' owns a resource, was moved out of before a loop and gets a new value inside it, so "
                    "from the second round on nothing would destroy the one before. Give it the new value "
                    "before the loop, or move it on at the end of every round.",
                    place_spelling(decl, path)
                )
            );
        }
    }
}

std::optional<OwnershipPass::Hole> OwnershipPass::hole_read(
    const VarDeclNode *root,
    const StorageState::Path &path
) const
{
    // on the way into a field, what the others lost does not matter
    const bool is_base = _place_base_depth > 0;

    if (is_base ? _state.is_gone(root, path) : _state.has_hole(root, path)) {
        return Hole::t_certain;
    }

    if (is_base ? _state.may_be_gone(root, path) : _state.may_have_hole(root, path)) {
        return Hole::t_maybe;
    }

    return std::nullopt;
}

bool OwnershipPass::may_hold_early(const VarDeclNode &decl, ExprNode *init) const
{
    const ValueType type = decl.has_type() ? decl.type() : ValueType::make_unknown();

    return needs_destruction(type) && !type.is_const() && ends_zeroes(type)
        && (_named.count(&decl) > 0 || mentions(init, decl));
}

namespace
{
    // which element of a `T[N]` variable a place is in, or is a part of. none where it may be any of them
    std::optional<uint64_t> element_of(ExprNode *place)
    {
        std::optional<uint64_t> element;

        for (; place != nullptr; place = step_into_place(place)) {
            if (place->get_node_type() == NodeType::n_expr_index) {
                const auto &index = static_cast<const IndexExprNode &>(*place);
                const ConstFoldResult at = index.element_call == nullptr && index.indices.size() == 1
                    ? const_fold(index.indices[0])
                    : ConstFoldResult{};

                element = at.is_folded() ? std::optional<uint64_t>(at.bits) : std::nullopt;
            }
        }

        return element;
    }
}

void OwnershipPass::note_written(ExprNode *address)
{
    const VarDeclNode *array = address != nullptr ? place_root_of(address) : nullptr;

    if (array != nullptr && array->has_type() && array->type().is_inline_array()) {
        _written_elements[array].insert(element_of(address));
    }
}

bool OwnershipPass::fills_a_written_element(const AssignNode &fill) const
{
    const VarDeclNode *array = place_root_of(fill.target);
    const auto written = _written_elements.find(array);

    if (written == _written_elements.end() || !ends_zeroes(array->type())) {
        return false;
    }

    const std::optional<uint64_t> element = element_of(fill.target);
    return !element.has_value() || written->second.count(element) > 0 || written->second.count(std::nullopt) > 0;
}

void OwnershipPass::note_lent(ExprNode &call)
{
    const std::vector<ExprNode *> &arguments = *call_arguments_of(call);

    for (size_t i = 0; i < arguments.size(); i++) {
        const ValueType wanted = called_parameter_type(call, i);

        if (wanted.is_pointer() && !wanted.pointee().is_const()) {
            note_written(arguments[i]);
        }
    }
}

ExprNode *OwnershipPass::end_what_was_put(VarDeclNode &decl, ExprNode *init)
{
    VarDeclNode &made = make_temporary(init, decl.token_varname);
    ExprNode *answer = make_place(&made, {});
    answer->hands_over = true;

    auto &bind = _current_module->nodes.emplace_back<TemporaryBindExprNode>(answer, decl.token_varname);
    std::vector<std::string> path;

    bind.temporaries.push_back(&made);
    emit_drop(&decl, path, decl.type(), bind.statements);
    return &bind;
}

VarDeclNode &OwnershipPass::make_temporary(
    ExprNode *init,
    const TokenReference &site,
    const char *prefix,
    const ValueType *type
)
{
    assert_region_accepts_mutation(_current_function, _current_file);

    // **numbered, because one bind can hold several.** two temporaries in one statement are two
    // declarations either way - a place refers to the VarDeclNode and never to its spelling - but a
    // dump in which both read `$__temp` cannot be asserted about, and a `RAST` golden is how every
    // rule in this pass is pinned. per body rather than global, so a case's golden does not move
    // when an unrelated function above it grows a temporary
    const TokenReference name_token =
        virtual_token(fmt::format("$__{}{}", prefix, ++_temporary_count), Token::Type::t_varname, site);

    ValueType made = type != nullptr ? *type : init->result_type();

    // a copy planted a moment ago still names the template's constructor. it makes what it copies
    if (contains_type_param(made) && init->get_node_type() == NodeType::n_expr_call) {
        const auto &call = static_cast<const FunctionCallExprNode &>(*init);

        if (call.decl != nullptr && is_copy_function(call.decl) && call.arguments.size() == 1) {
            made = ValueType::make_mutable(value_type_of(call.arguments[0]->result_type()));
        }
    }

    auto &type_node = _current_module->nodes.emplace_back<TypeNode>(made);
    auto &decl = _current_module->nodes.emplace_back<VarDeclNode>(name_token, &type_node);

    // no retain: the value is a non-place, so it is already the one reference nobody else holds -
    // the same rule that lets `Foo $a = Foo();` bind without one
    decl.init_expr = init;

    _changed = true;

    return decl;
}

void OwnershipPass::bind_indexed_target(AssignNode &assign)
{
    // the target has already been walked as a place. wrapping it and reseating assign.target is
    // the whole of this function - walking the bind would walk `$rows[$at]` a second time
    ExprNode *place = assign.target;
    bool bind = false;

    while (place != nullptr) {
        switch (place->get_node_type()) {
            case NodeType::n_member_access:
            {
                auto &base = static_cast<MemberAccessNode *>(place)->get_base_node();
                place = base.has() && base.is_expression_node()
                    ? base.unsafe_ptr<ExprNode>()
                    : nullptr;
                break;
            }

            case NodeType::n_expr_deref:
                place = static_cast<DerefExprNode *>(place)->operand;
                break;

            case NodeType::n_expr_peel:
                place = static_cast<PointerValueNode *>(place)->operand;
                break;

            case NodeType::n_type_cast:
            {
                auto *cast = static_cast<TypeCastNode *>(place);
                if (!cast->is_implcit) {
                    return;
                }
                place = cast->expr;
                break;
            }

            case NodeType::n_expr_index:
            {
                auto *index = static_cast<IndexExprNode *>(place);
                // a container's `operator []` hands back a borrow, and a `T[N]` index *is* a
                // place of T - both are storage this pass accounts for. a raw pointer
                // element is the one that is not: `$p[$i]` is unaccounted, and the
                // refusal below names `mem::take` / `mem::init` for it
                if (index->element_call == nullptr
                    && !index->indexed_base_type().is_inline_array()) {
                    return;
                }

                bind = true;
                place = nullptr;
                break;
            }

            // a field behind a static, which no path from a variable leads to
            case NodeType::n_expr_static_property:
                bind = place != assign.target;
                place = nullptr;
                break;

            case NodeType::n_expr_call:
                // `$t->link(0)->original = …`: a T& the call returned. bind the address once
                // so teardown and the store do not evaluate `link(0)` twice
                if (!read_reaches_storage(*place)) {
                    return;
                }

                bind = true;
                place = nullptr;
                break;

            default:
                return;
        }
    }

    if (!bind) {
        return;
    }

    auto &addr = _current_module->nodes.emplace_back<AddrOfExprNode>(assign.target);
    VarDeclNode &decl = make_temporary(
        &addr,
        location_of_expression(assign.target),
        "elem"
    );

    assign.target_bind = &decl;
    assign.target = &local_place(*_current_module, decl);
}

VarDeclNode &OwnershipPass::bind_discarded_temporary(ExprNode *expr)
{
    VarDeclNode &decl = make_temporary(expr, location_of_expression(expr));

    // owned by the frame, so the scope's ordinary reverse-order drop covers it with no special case.
    // that is the whole difference from the expression-scoped temporary bind_pending_temporaries
    // builds: a statement's value lives as long as the scope, and there is nothing shorter to hang it on
    _frames.back().locals.push_back(&decl);

    return decl;
}

ExprNode *PendingEdge::get() const
{
    return slot != nullptr ? *slot : base->unsafe_ptr<ExprNode>();
}

void PendingEdge::set(ExprNode *place) const
{
    if (slot != nullptr) {
        *slot = place;
        return;
    }

    // a NodeReference rather than a field, so the tag travels with the pointer
    *base = NodeReference(place->get_node_type(), place);
}

PendingEdge OwnershipPass::pending_edge(ExprNode *owner) const
{
    switch (owner->get_node_type()) {
        case NodeType::n_expr_addrof:
            return {&static_cast<AddrOfExprNode *>(owner)->operand, nullptr, owner};

        // the form that reads *through* a nullable holds its base in a named field. it is here because a
        // `weak<T>` operand was upgraded on the way in, and an upgrade **retains** - so the handle it is
        // branching on is one reference nobody holds, and without a temporary to own it the object it
        // names is never released. initializer `guard` needs no arm here: its binding is a declared
        // local, which already owns one. statement `guard` over a T? rvalue is hoisted by
        // GuardLowering into `$__guardN`. `??` registers nothing at all (see the walker's arm for why)
        case NodeType::n_expr_optional_chain:
            return {&static_cast<OptionalChainExprNode *>(owner)->base, nullptr, owner};

        case NodeType::n_member_access:
            return {nullptr, &static_cast<MemberAccessNode *>(owner)->get_base_node(), owner};

        case NodeType::n_expr_index:
            return {&static_cast<IndexExprNode *>(owner)->base, nullptr, owner};

        // **the one call that registers, and it registers its argument.** unlike the three above, the
        // owner is not asking for an address - it is asking for something to *own* the value it printed,
        // which is the same slot and the same drop for a different reason. an ordinary call never
        // registers, so the same AST::is_print_call the walker gates on is asked here too: a second call
        // shape that starts registering one hits the assert below rather than silently claiming argument 0
        case NodeType::n_expr_call:
        {
            auto *call = static_cast<FunctionCallExprNode *>(owner);

            if (is_print_call(*call) && !call->arguments.empty()) {
                return {&call->arguments[0], nullptr, owner};
            }

            break;
        }

        default:
            break;
    }

    // the arms above are exactly the sites that push onto _pending_temporaries. one more reaching here
    // means a request was added without an edge, which would otherwise blind-cast
    assert(false && "a pending temporary was requested by a node with no operand edge");
    return {};
}

OwnershipPass::MaterializationScope::MaterializationScope(OwnershipPass &pass, BoundValue kept) :
    _pass(pass), _mark(pass._pending_temporaries.size()), _kept(kept)
{
}

OwnershipPass::MaterializationScope::MaterializationScope(
    OwnershipPass &pass,
    const char *action,
    const char *outcome
) :
    _pass(pass), _mark(pass._pending_temporaries.size()), _action(action), _outcome(outcome)
{
    assert(action != nullptr && outcome != nullptr && "a refusal has to say why");
}

ExprNode *OwnershipPass::MaterializationScope::close(ExprNode *value)
{
    assert(!_closed && "a materialization scope closed twice");
    _closed = true;

    // **a refusal answers the value unchanged.** it reports and leaves the tree exactly as it was
    // written, which is what lets the reader see the program they wrote rather than the rewrite the
    // compiler was part way through
    if (_action != nullptr) {
        _pass.refuse_pending_temporaries(_mark, _action, _outcome);
        return value;
    }

    return _pass.bind_pending_temporaries(value, _mark, _kept);
}

OwnershipPass::MaterializationScope::~MaterializationScope()
{
    // **a scope that was never closed left its requests on the queue**, where the next position to
    // close would adopt them - binding a temporary for an operand it knows nothing about, or refusing
    // one with somebody else's wording. neither shows up as a crash, so it is asserted rather than
    // discovered
    assert(_closed && "a materialization scope was opened and never closed");
}

void OwnershipPass::request_storage_for(ExprNode *owner)
{
    _pending_temporaries.push_back(pending_edge(owner));
}

void OwnershipPass::request_storage_at(ExprNode **slot)
{
    assert(slot != nullptr && *slot != nullptr);
    _pending_temporaries.push_back(PendingEdge{slot, nullptr, *slot});
}

std::string OwnershipPass::describe_pending(ExprNode *owner) const
{
    // tested on the one owner that *has* a member to name, rather than on the one that has not: the
    // other way round every kind added later falls into the member arm and is cast to something it is not
    if (owner->get_node_type() == NodeType::n_member_access) {
        return fmt::format(
            "its member '{}'",
            static_cast<MemberAccessNode *>(owner)->get_member_name().value()
        );
    }

    if (owner->get_node_type() == NodeType::n_expr_index) {
        return "an element of it";
    }

    return "it";
}

ExprNode *OwnershipPass::bind_pending_temporaries(
    ExprNode *value,
    size_t mark,
    MaterializationScope::BoundValue kept
)
{
    if (_pending_temporaries.size() <= mark || value == nullptr) {
        return value;
    }

    // **a pointer read out of a temporary is an address into it**, which is the same refusal `&` earns
    // one line further out and the last spelling that could still hand one out. it is also the only
    // dangling shape AST::TypeChecker's "cannot return the address of a local" cannot see, because the
    // wrapper is not a place and AST::place_root_of finds no variable under it
    //
    // and it is what keeps AST::PointerAdjuster's arm a plain as_value: a pointer-typed body would
    // otherwise collect the deref a value position means, handing back the pointee where the
    // destination asked for the pointer
    //
    // **asked only where the value is kept.** the guard is about what happens *after* this statement,
    // and a statement that is an expression has no after: it evaluates, discards, and the temporaries
    // below it die at the same moment the borrow does. this is a coarse rule - it does not ask whether
    // the pointer is derived from any pending request, and deliberately so, since
    // `operator [](array<T>&) : T&` and an `#[implicit]` conversion both hand back an address into
    // their receiver and no enumeration of shapes could be trusted to catch the next one - so the one
    // position where the question does not arise is worth stating rather than approximating
    //
    // **a T& that names the dying temp itself is the exception.** `$p = Probe()->add(1)` and
    // `return make()->unwrap()` still look like a pointer out of a temporary, but the destination
    // is by-value and the callee returns `$this` (or a field of it), so the load is a move of the
    // temp rather than an address that would dangle. `Probe& $r = Probe()->add(1)` still refuses:
    // a pointer destination opens a refusing scope, so bind_pending never sees the elide
    //
    // **pointer-ness is not the elide.** CallResolver plants Deref of a T& at a by-value dest
    // before this walk, so the value here is already `Filter` not `Filter&`. requiring a pointer
    // then copied the struct (array handle and all) and still destroyed the temp - hydrahon
    // `Insert()->with(Select()->where($u->id == 1))` stored a dangling CTE
    const std::optional<BorrowChain> chain = kept == MaterializationScope::BoundValue::t_kept
        ? movable_borrow_chain(value)
        : std::nullopt;
    const bool elide = chain.has_value() && chain_root_is_pending(*chain);

    // a borrow a call answers is loaded or retained at a value edge, before anything ends
    const ExprNode *read = value->get_node_type() == NodeType::n_expr_retain
        ? static_cast<RetainExprNode *>(value)->operand
        : value;

    if (kept == MaterializationScope::BoundValue::t_kept && value->result_type().is_pointer()
        && !elide && !(is_call_expression(*read) && read_peels_pointer(*read))) {
        refuse_pending_temporaries(mark, "the pointer in", "would be an address into a value destroyed at the end of this statement");
        return value;
    }

    // **nothing is inserted around the body here, and that is the whole of why the flush is last.**
    //
    // an owning value read out of the temporary needs a copy - a class-typed member is one more
    // reference, and the teardown below is about to take one away. every position that *keeps* the
    // value is an arrival, and arrive_value has already applied the copy rule to it while it was still
    // the place it was written as: a RetainExprNode for a class, a copy constructor call for a struct
    // that declares one, and the copy diagnostic for one that cannot. so the body arriving here is
    // already one reference nobody else holds
    //
    // every *other* value edge - a comparison operand, an index, a cast, a condition - reads the value
    // and drops it, and inserting a retain for those is not a safety net but a leak: nothing downstream
    // owes the matching release. that was tried, and `$b->make()->node == null` never ran the
    // destructor at all. the drop is `request_storage_at` on the comparison operand, which this
    // flush then wraps around the `==` so the handle dies after the icmp, not a retain of it
    auto &bind = _current_module->nodes.emplace_back<TemporaryBindExprNode>(
        value,
        location_of_expression(_pending_temporaries[mark].owner)
    );

    // recording order *is* binding order: the walk reaches an inner request first, and an inner
    // temporary holds the storage the outer one reads through, so it has to exist first
    VarDeclNode *moved_temp = nullptr;

    for (size_t i = mark; i < _pending_temporaries.size(); i++) {
        const PendingEdge &edge = _pending_temporaries[i];

        VarDeclNode &temp = make_temporary(edge.get(), location_of_expression(edge.owner));
        bind.temporaries.push_back(&temp);

        if (chain.has_value() && edge.get() == chain->root) {
            moved_temp = &temp;
        }

        // **and the operand becomes a place**, which is the whole of what codegen needed: it is a
        // varref now, so gen_member_lvalue addresses it through the arm a named local uses and `&`
        // takes the address of an alloca. no codegen arm had to learn that temporaries exist
        const bool is_the_value = edge.get() == value;
        edge.set(make_place(&temp, {}));

        // the value being read was itself what nobody owned
        if (is_the_value) {
            bind.body = edge.get();
        }
    }

    // the skip below is local to this bind. do not put `$__tempN` in `_state`:
    // it is not a frame local, and an outer `if` would report ConditionalMove
    // against an arm that never declared it (libhttp `parseHeaderBlock()->unwrap()`)

    // reverse binding order, as a scope's end uses and for the same reason: the last thing built is
    // the first thing torn down. through emit_drop, so what a temporary owes and what a local owes are
    // one decision - including the deinit a class release needs, which emit_drop ensures
    //
    // gated on needs_destruction exactly as the two arms that track a *local* are, and for the reason
    // that gate exists: emit_drop's arms answer the shapes that owe a release and then reach for the
    // ComplexType, so a type that has none has to be answered before it is asked. a
    // temporary can be a primitive - `inc(41)` binds an int32 - so this is the first caller that can
    // hand it one. the teardown simply stays empty, which is the common case and the correct one
    for (size_t i = bind.temporaries.size(); i-- > 0;) {
        VarDeclNode *temp = bind.temporaries[i];

        if (temp == moved_temp || !needs_destruction(temp->type())) {
            continue;
        }

        std::vector<std::string> path;
        emit_drop(temp, path, temp->type(), bind.teardown);
    }

    _pending_temporaries.resize(mark);
    _changed = true;

    return &bind;
}

void OwnershipPass::refuse_pending_temporaries(size_t mark, const char *action, const char *outcome)
{
    for (size_t i = mark; i < _pending_temporaries.size(); i++) {
        const PendingEdge &edge = _pending_temporaries[i];

        _collector.collect_issue<Issue::TemporaryMember>(
            code_ref_for(location_of_expression(edge.owner)),
            fmt::format(
                "'{}' has no storage of its own, so {} {} {}.",
                edge.get()->result_type().get_type_desciption(),
                action,
                describe_pending(edge.owner),
                outcome
            ),
            "Bind it to a variable first."
        );
    }

    // discarded rather than bound: nothing has been rewritten yet, so the tree stays exactly as it was
    // written and the reader sees the program they wrote
    _pending_temporaries.resize(mark);
}

std::optional<BorrowChain> OwnershipPass::movable_borrow_chain(ExprNode *expr) const
{
    std::optional<BorrowChain> chain = borrow_chain_of(expr);

    // through the addresses that were seated on the way
    while (chain.has_value() && chain->root != nullptr) {
        const VarDeclNode *seat = place_root_of(chain->root);

        if (seat == nullptr || !seat->type().is_pointer() || std::find(_seated.begin(), _seated.end(), seat) == _seated.end()) {
            break;
        }

        std::optional<BorrowChain> before = borrow_chain_of(seat->init_expr);

        if (before.has_value()) {
            before->path.insert(before->path.end(), chain->path.begin(), chain->path.end());
        }

        chain = std::move(before);
    }

    if (!chain.has_value() || chain->root == nullptr) {
        return std::nullopt;
    }

    if (remainder_needs_destruction(chain->root->result_type(), chain->path)) {
        return std::nullopt;
    }

    return chain;
}

bool OwnershipPass::chain_root_is_pending(const BorrowChain &chain) const
{
    if (chain.root == nullptr) {
        return false;
    }

    for (const PendingEdge &edge : _pending_temporaries) {
        if (edge.get() == chain.root) {
            return true;
        }
    }

    return std::find(_seated.begin(), _seated.end(), place_root_of(chain.root)) != _seated.end();
}

bool OwnershipPass::elides_dying_borrow(ExprNode *expr) const
{
    const std::optional<BorrowChain> chain = movable_borrow_chain(expr);
    return chain.has_value() && chain_root_is_pending(*chain);
}

bool OwnershipPass::elides_guard_hoist_payload(ExprNode *expr, const VarDeclNode *hoist) const
{
    if (hoist == nullptr) {
        return false;
    }

    const std::optional<BorrowChain> chain = movable_borrow_chain(expr);

    if (!chain.has_value()) {
        return false;
    }

    return place_root_of(chain->root) == hoist;
}

void OwnershipPass::report_conditional_move(
    const VarDeclNode *decl,
    const std::string &remedy,
    const StorageState::Path &path
)
{
    // the chapter's rule - "an `if` that moves on one side and not the other leaves the variable
    // unset afterwards" - settles *reading* the variable, and the merge above implements it. what it
    // does not answer is who destroys the value on the branch that did *not* move it: the variable is
    // unset, so no drop is inserted, and on that path the resource simply leaks
    //
    // making it work needs a runtime drop flag per conditionally-moved local, which is real machinery
    // and no part of the chapter. so a conditional move of an *owning* value is rejected rather than
    // silently leaked. a value that owns nothing is unaffected: there is no drop to decide about, so
    // the merge rule stands on its own
    const bool of_receiver = decl == borrowed_receiver();
    const ValueType judged = of_receiver ? type_at_path(decl->type(), path)
        : decl->has_type() ? decl->type() : ValueType::make_unknown();

    if (!needs_destruction(judged) || (of_receiver && !_refused_receiver_paths.insert(path).second)) {
        return;
    }

    // a `$__litN` dies with the statement. assert compiles it out in release, so the
    // join sees a move on only the debug arm - there is no user local left to leak
    if (decl->statement_temp) {
        return;
    }

    _collector.collect_issue<Issue::ConditionalMove>(
        code_ref_for(move_site(decl, path)), fmt::format(
            "'{}' owns a resource and is moved out of on only one branch, so nothing would destroy it "
            "on the other. {}",
            place_spelling(decl, path),
            remedy
        )
    );
}

ExprNode *OwnershipPass::walk_value_edge(ExprNode *expr, MaterializationScope::BoundValue kept)
{
    return walk_seated(expr, false, [&](ExprNode *walked) {
        MaterializationScope scope(*this, kept);
        return scope.close(walk_expression(walked));
    });
}

OperandSeats OwnershipPass::operand_seats()
{
    return OperandSeats(OperandSeats::Context{
        _current_module->nodes,
        _pieces.stored(),
        _collector.core_types,
        _collector.type_registry,
        [this]() -> const BorrowFlow & { return borrow_flow(); },
        [this](ExprNode &init, const ValueType &type) -> VarDeclNode & {
            return make_temporary(&init, location_of_expression(&init), "temp", &type);
        },
        [this](const Handover &taken) { refuse_move_beside_borrow(taken); },
        [this](ExprNode &place) {
            _collector.collect_issue<Issue::LostOperand>(
                code_ref_for(location_of_expression(&place)),
                "what stands behind this runs code that may move or end what it names, and it cannot be looked up again. "
                "put what runs into a variable ahead of the statement"
            );
        },
        _handover_reads,
        _waiting_seats,
        _may_leave,
    });
}

std::vector<VarDeclNode *> OwnershipPass::walk_seats(const std::vector<Seat> &seats)
{
    std::vector<VarDeclNode *> decls;

    const auto own = [&](VarDeclNode &decl) {
        decls.push_back(&decl);
        _seated.push_back(&decl);
        _hoisted_seats.push_back(&decl);

        if (_borrow_flow.has_value()) {
            decl.accept(*_borrow_flow);
        }

        if (needs_destruction(decl.type())) {
            _frames.back().locals.push_back(&decl);
        }
    };

    for (const Seat &seat : seats) {
        VarDeclNode &decl = *seat.decl;

        if (seat.is_edge) {
            decl.init_expr = resolve_value_arrival(decl.init_expr, decl.type(), nullptr, seat.destination);
            own(decl);
            continue;
        }

        const size_t mark = _pending_temporaries.size();

        if (decl.type().is_pointer() && !decl.type().pointee().is_const()) {
            note_written(decl.init_expr);
        }

        decl.init_expr = seat.is_walked
            ? walk_expression(decl.init_expr)
            : arrive_value(decl.init_expr, decl.type(), nullptr, seat.destination);

        // what it is made of is there for as long as it is
        for (size_t i = mark; i < _pending_temporaries.size(); i++) {
            const PendingEdge &edge = _pending_temporaries[i];
            const bool is_the_value = edge.get() == decl.init_expr;
            VarDeclNode &made = make_temporary(edge.get(), location_of_expression(edge.owner));

            edge.set(make_place(&made, {}));

            if (is_the_value) {
                decl.init_expr = edge.get();
            }

            own(made);
        }

        _pending_temporaries.resize(mark);
        own(decl);
    }

    return decls;
}

template<typename Walk>
ExprNode *OwnershipPass::walk_seated(ExprNode *expr, bool plants, Walk &&walk)
{
    const std::vector<Seat> seats = operand_seats().plan(expr);

    if (seats.empty()) {
        return walk(expr);
    }

    const size_t outside = _seated.size();
    const std::vector<VarDeclNode *> decls = walk_seats(seats);

    expr = walk(expr);
    _seated.resize(outside);

    if (plants) {
        for (VarDeclNode *decl : decls) {
            _planted_before.push_back(make_ref(decl));
        }

        return expr;
    }

    auto &bind = _current_module->nodes.emplace_back<TemporaryBindExprNode>(expr, location_of_expression(expr));
    bind.temporaries = decls;

    end_temporaries(bind);
    return &bind;
}

void OwnershipPass::end_temporaries(TemporaryBindExprNode &bind)
{
    for (size_t i = bind.temporaries.size(); i-- > 0;) {
        VarDeclNode *temp = bind.temporaries[i];

        if (!_state.is_gone(temp) && needs_destruction(temp->type())) {
            std::vector<std::string> path;
            emit_remaining_drops(temp, path, temp->type(), bind.teardown);
        }
    }

    // they are this expression's, not the frame's
    std::erase_if(_frames.back().locals, [&](const VarDeclNode *local) {
        return std::find(bind.temporaries.begin(), bind.temporaries.end(), local) != bind.temporaries.end();
    });

    for (const VarDeclNode *temp : bind.temporaries) {
        _state.forget(temp);
    }
}

void OwnershipPass::mark_bytewise_copy(ExprNode *expr)
{
    if (expr != nullptr && _handover_reads.count(expr) == 0) {
        expr->bytewise_copy = true;
    }
}

void OwnershipPass::refuse_move_beside_borrow(const Handover &taken)
{
    MemberPath path;

    for (const Projection &step : taken.place.projections) {
        path.push_back(step.field);
    }

    // a field that may not go at all says so, whatever stands beside it
    if (const auto refusal = field_move_refusal(taken.place.root, path, method_this_of(_current_function))) {
        _collector.collect_issue<Issue::PartialMove>(code_ref_for(taken.at), *refusal);
        return;
    }

    _collector.collect_issue<Issue::PartialMove>(
        code_ref_for(taken.at),
        fmt::format(
            "'mv' cannot hand '{}' over where a part of it is being written or lent - the borrow would be left "
            "naming what the move took",
            taken.place.root->name_full()
        ),
        path.empty() ? "" : fmt::format(
            "move '{}' into a variable, give the field a new value, and then make the call.",
            place_spelling(taken.place.root, path)
        )
    );
}

void OwnershipPass::refuse_gone(Node &piece)
{
    if (const Handover *gone = _pieces.has_gone() ? _pieces.gone_beside(piece, borrow_flow()) : nullptr) {
        refuse_move_beside_borrow(*gone);
    }
}

NodeReference OwnershipPass::walk_piece(const NodeReference &piece)
{
    if (!piece.has()) {
        return piece;
    }

    // a `mv` is no more once it was walked
    refuse_gone(*piece.node());
    StatementPieces after = _pieces;
    after.note(*piece.node());

    const NodeReference kept = walk_statement(piece);
    _pieces = std::move(after);
    return kept;
}

NodeReference OwnershipPass::walk_last_piece(const NodeReference &statement)
{
    if (_pieces.has_gone() && statement.has()) {
        refuse_gone(*statement.node());
        _pieces.next_statement();
    }

    return walk_statement(statement);
}

const BorrowFlow &OwnershipPass::borrow_flow()
{
    if (!_borrow_flow.has_value()) {
        _borrow_flow.emplace();

        if (_current_function != nullptr) {
            for (const VarDeclNode *arg : _current_function->args) {
                _borrow_flow->seed(arg);
            }
        }

        if (_current_body != nullptr) {
            _current_body->accept(*_borrow_flow);
        }

        for (VarDeclNode *seat : _hoisted_seats) {
            seat->accept(*_borrow_flow);
        }
    }

    return *_borrow_flow;
}

void OwnershipPass::refuse_place_beside(ExprNode &place, const std::vector<Handover> &taken, const Node &around)
{
    for (const Handover &one : taken) {
        if (!BesideMove(borrow_flow(), around).outlives(place, one, false)) {
            refuse_move_beside_borrow(one);
            return;
        }
    }
}

void OwnershipPass::read_operand(ExprNode *&operand)
{
    operand = walk_expression(operand);

    if (operand != nullptr && value_is_unowned(*operand)) {
        request_storage_at(&operand);
    }
}

void OwnershipPass::read_comparand(ExprNode *&operand, bool last)
{
    if (operand == nullptr || !moves_an_owner(value_result_type(*operand))) {
        operand = walk_value_edge(operand);
        return;
    }

    if (!last) {
        read_operand(operand);
        return;
    }

    operand = walk_seated(operand, false, [this](ExprNode *compared) {
        MaterializationScope scope(*this, MaterializationScope::BoundValue::t_discarded);
        read_operand(compared);
        return scope.close(compared);
    });
}

ExprNode *OwnershipPass::take_optional(ExprNode *operand, ValueDestination destination)
{
    const ValueType held = operand != nullptr
        ? ValueType::make_mutable(borrow_target_of(operand->result_type()))
        : ValueType::make_unknown();

    if (destination == ValueDestination::t_guarded) {
        return resolve_value_arrival(operand, held, nullptr, destination);
    }

    // a payload that owns nothing may be a window into the holder, which the enclosing edge outlives
    return moves_an_owner(held) ? arrive_value(operand, held, nullptr, destination) : walk_expression(operand);
}

bool OwnershipPass::hands_one_over(const MatchExprNode &match) const
{
    return std::any_of(match.arms.begin(), match.arms.end(), [&](const MatchExprNode::Arm &arm) {
        const ExprNode *value = strip_implicit_casts(arm.value);

        return value != nullptr && (value->get_node_type() == NodeType::n_expr_match
            ? hands_one_over(static_cast<const MatchExprNode &>(*value))
            : _handover_reads.count(value) > 0);
    });
}

ExprNode *OwnershipPass::arrive_computed_place(ExprNode *expr)
{
    if (expr == nullptr) {
        return nullptr;
    }

    // one arm goes where the match does and another is copied, so each arrives on its own
    if (expr->get_node_type() == NodeType::n_expr_match) {
        auto &match = static_cast<MatchExprNode &>(*expr);

        if (match.yields_a_place && hands_one_over(match) && copy_needs_constructor(ValueType::make_mutable(value_result_type(match)))) {
            match.result = ValueType::make_mutable(value_result_type(match));
            match.yields_a_place = false;
            return walk_value_edge(expr);
        }
    }

    // t_materializable form, so arrive_value of it never inserts the copy. hang the
    // copy on the producing place. read_reaches_storage so a T&-returning call is
    // copied too; resolve_value_arrival so walking that call first would not arrive
    // its arguments twice. a handover (`=> $x` of a `return match`) initializes the
    // result rather than copying: t_declaration would copy
    if (read_reaches_storage(*expr)) {
        const ValueType target = ValueType::make_mutable(value_result_type(*expr));

        if (copy_needs_constructor(target)) {
            const ValueDestination dest = _handover_reads.count(expr) > 0
                ? ValueDestination::t_initialization
                : ValueDestination::t_declaration;

            return resolve_value_arrival(expr, target, nullptr, dest);
        }

        mark_bytewise_copy(expr);
    }

    return walk_value_edge(expr);
}

namespace
{
    // what goes on from one place to the next, and does nothing with the whole of the one it starts at
    bool is_step_of_a_place(NodeType kind)
    {
        switch (kind) {
            case NodeType::n_varref:
            case NodeType::n_expr_static_property:
            case NodeType::n_member_access:
            case NodeType::n_expr_index:
            case NodeType::n_expr_deref:
            case NodeType::n_expr_peel:
            case NodeType::n_expr_addrof:
            case NodeType::n_type_cast:
            case NodeType::n_expr_optional_chain:
            case NodeType::n_expr_chain_base:
                return true;

            default:
                return false;
        }
    }
}

ExprNode *OwnershipPass::walk_expression(ExprNode *expr)
{
    if (expr == nullptr) {
        return nullptr;
    }

    if (_place_base_depth > 0 && !is_step_of_a_place(expr->get_node_type())) {
        const size_t outside = std::exchange(_place_base_depth, 0);
        ExprNode *walked = walk_expression(expr);
        _place_base_depth = outside;
        return walked;
    }

    // several questions may start at one marker, and there is nothing in it to walk
    if (expr->get_node_type() == NodeType::n_expr_chain_base) {
        return expr;
    }

    // what an operand owns is ended, moved or put in a slot by the walk, so a second one does it twice
    if (!expr->ownership_walk.is_first()) {
        throw Compiler::InternalCompilerException(fmt::format(
            "the ownership pass walked one expression twice: {}",
            expr->node_description()
        ));
    }

    switch (expr->get_node_type()) {
        // **the demand that builds a static's storage.** every read and every write of one reaches
        // here, and the first to do so is what mints the initializer body - so a static nothing names
        // costs nothing, and the alternative, a sweep, would instantiate whatever an untouched
        // `static array<T> $cache` drags in
        case NodeType::n_expr_static_property:
        {
            ensure_static_init(*static_cast<StaticPropertyExprNode *>(expr));
            break;
        }

        case NodeType::n_varref:
        {
            // reading a variable whose value has been handed somewhere else. the whole point of
            // requiring `mv` is that this is a compile error rather than something you discover at
            // runtime
            VarDeclNode *decl = place_root_of(expr);

            if (decl == nullptr) {
                break;
            }

            _named.insert(decl);

            if (const auto hole = hole_read(decl, {})) {
                const bool maybe = *hole == Hole::t_maybe;

                _collector.collect_issue<Issue::UseAfterMove>(
                    code_ref_for(location_of_expression(expr)), fmt::format(
                        "'{}' {} moved out of.",
                        decl->name_full(),
                        maybe ? "may have been" : "has been"
                    )
                );
            }
            break;
        }

        case NodeType::n_expr_move:
        {
            // a `mv` in a position that is not one of the four value-arrival sites - inside an
            // arithmetic expression, say. it has no destination to move into, so there is nothing
            // for the transfer to mean
            auto *move = static_cast<MoveExprNode *>(expr);
            _collector.collect_issue<Issue::GenericError>(
                code_ref_for(move->token_move),
                "'mv' needs somewhere to move the value to - use it on the whole right-hand side of "
                "an assignment, a call argument, or a return"
            );
            move->operand = walk_value_edge(move->operand);
            break;
        }

        case NodeType::n_expr_call:
        {
            auto *call = static_cast<FunctionCallExprNode *>(expr);

            // **a call forwards, and opens no scope.** the callee reads through a borrowed address
            // *during* the call and returns - which is true, and is not the whole question. it is
            // false the moment the value the call hands back is *made of* one of those temporaries:
            // `operator [](array<T>&) : T&` returns an address into the very storage a bind would
            // destroy, and an `#[implicit]` conversion returns a window into its receiver. both
            // are ordinary library declarations, so no enumeration of
            // shapes could be trusted to catch the next one
            //
            // so the tighter lifetime went: resolve_value_arrival binds at every destination that
            // *reads* a value, and argument_forwards is what lets a borrow or a window (`string::view`)
            // travel past here. `echo sum(Point(3, 4))` binds around `sum(...)`; `f(&make())` binds
            // at the statement
            //
            // `assert` is compiled out in release, condition included, and so is `law::invariant`'s
            // a move inside one is the same leak `||` already refuses: the tree says the value was
            // moved, emission disagrees
            const bool assert_condition = arguments_may_not_run(*call);
            const StorageState before_assert = _state;

            for (size_t i = 0; i < call->arguments.size(); i++) {
                const VarDeclNode *param = nullptr;
                ValueType wanted = ValueType::make_unknown();

                if (call->decl != nullptr && i < call->decl->args.size() && call->decl->args[i] != nullptr) {
                    param = call->decl->args[i];
                    if (param->has_type()) {
                        wanted = param->type();
                    }
                }

                // echo has no parameter type, so unknown dest classified the copy as t_bytes:
                // `echo mk()->sql` memcpy'd the string handle, dropped the struct, then printed
                // freed bytes. dest-type the argument as what it prints so arrive_value retains
                // while the member base is still a place
                if (is_print_call(*call) && call->arguments[i] != nullptr) {
                    wanted = echo_printed_type_of(call->arguments[i]->result_type());
                }

                const auto arrive = [&](ExprNode *argument) {
                    return resolve_value_arrival(argument, wanted, param, ValueDestination::t_argument);
                };

                call->arguments[i] = assert_condition && wanted == ValueType(ValueTypePrimitive::t_bool)
                    ? walk_ended_operand(call->arguments[i], arrive)
                    : arrive(call->arguments[i]);
            }

            note_lent(*call);
            consume_receiver_paths(*call);

            if (assert_condition) {
                std::unordered_set<const VarDeclNode *> temps_moved;

                for (const VarDeclNode *decl : _state.touched()) {
                    if (decl->statement_temp && _state.is_gone(decl) && !before_assert.is_gone(decl)) {
                        temps_moved.insert(decl);
                    }
                }

                std::vector<StorageState> joining;
                joining.push_back(before_assert);
                joining.push_back(std::move(_state));
                const std::optional<BuiltinKind> kind = builtin_kind_of(call->decl);

                const char *remedy = "Move it before the 'assert', whose condition does not run in a release build.";
                if (kind == BuiltinKind::t_law_decreases) {
                    remedy = "Move it before the 'law::decreases', whose measure never runs.";
                } else if (kind == BuiltinKind::t_law_shows) {
                    remedy = "Move it before the 'law::shows', whose condition never runs.";
                } else if (kind == BuiltinKind::t_law_invariant) {
                    remedy = "Move it before the 'law::invariant', whose condition does not run in a release build.";
                }

                join_exclusive(before_assert, std::move(joining), remedy);

                // a `$__litN` that the condition moved: keep it moved so the scope does not
                // drop it after the callee already took it. TemporaryBind children of the
                // assert never reach here
                for (const VarDeclNode *decl : temps_moved) {
                    _state.hand_over(decl);
                }
            }

            // **a print call is the last owner of what it printed.** every other by-value argument hands
            // the value to a callee, and a callee releases its parameter - that is what makes an owning
            // temporary at an argument position safe with no rule here. `echo` has no callee: it is
            // recognised at the call site and lowered inline, so an owning value written straight into one
            // is read, printed, and then referred to by nothing at all. one leaked string per statement,
            // which is invisible until the statement is in a loop
            //
            // **requested rather than bound**, for the reason a call forwards: the value has to outlive the
            // print, and the scope that does is the statement's own value edge. binding here would tear it
            // down before the write it was built for
            if (is_print_call(*call) && !call->arguments.empty() && call->arguments[0] != nullptr
                && (!is_place_expression(*call->arguments[0]) || call->arguments[0]->hands_over)
                && needs_destruction(call->arguments[0]->result_type())) {
                request_storage_for(expr);
            }

            break;
        }

        // **the same arrivals a direct call makes, named here because `default:` walks nothing.**
        // there is no declaration to read a parameter off - the list comes from the callee's
        // signature, which is the whole difference from the arm above. left unwalked, `$f($h)`
        // over a class handle bitwise-copied the pointer, the callee released it, and the
        // caller's local then released a freed object. Linux glibc reports that as an unaligned
        // tcache chunk; `tests_eco/threads/channel_send_recv.eco` is the observable half
        case NodeType::n_expr_indirect_call:
        {
            auto *call = static_cast<IndirectCallExprNode *>(expr);

            read_operand(call->callee);

            const ValueType callee_type = call->callee_type();
            const CallableSignature *signature =
                callee_type.has_signature() ? &callee_type.signature() : nullptr;

            for (size_t i = 0; i < call->arguments.size(); i++) {
                ValueType wanted = ValueType::make_unknown();

                if (signature != nullptr && i < signature->parameter_types.size()) {
                    wanted = signature->parameter_types[i];
                }

                // no VarDeclNode: an indirect call has no declaration, so the `mv` annotation a
                // parameter can carry is not a question this site can ask
                call->arguments[i] = resolve_value_arrival(
                    call->arguments[i],
                    wanted,
                    nullptr,
                    ValueDestination::t_argument
                );
            }

            note_lent(*call);

            break;
        }

        case NodeType::n_expr_binary:
        {
            auto *bin = static_cast<BinaryExprNode *>(expr);
            read_comparand(bin->lhs, false);

            const Token::Type op = bin->op_node->op->type;

            if (binary_skips_rhs(op)) {
                bin->rhs = walk_skippable_operand(bin->rhs, bin->op_node->token_literal.value(), [this](ExprNode *rhs) {
                    return walk_ended_operand(rhs, [this](ExprNode *skipped) {
                        return walk_value_edge(skipped);
                    });
                });
            }
            else {
                read_comparand(bin->rhs, true);
            }

            break;
        }

        case NodeType::n_expr_unary:
        {
            auto *un = static_cast<UnaryExprNode *>(expr);
            read_comparand(un->expr, false);
            break;
        }

        // three place edges, and the whole of what makes them one: the operand's *storage* is what is
        // being spoken about, so a temporary requested below is still needed here and travels outward
        // to the nearest value edge. that is why `$o->mid()->in->tag` binds once, at the top of the
        // chain, rather than once per `->`
        case NodeType::n_expr_addrof:
        {
            auto *addr = static_cast<AddrOfExprNode *>(expr);
            addr->operand = walk_expression(addr->operand);

            // **a receiver, which is where the second kind of request comes from.** a method takes the
            // address of the value it is called on, so `$o->get()->size()` is `size(&$o->get())` - and
            // the parser wrote that `&` rather than the author. the value needs storage for exactly as
            // long as the call, which is what the flush in the call arm above arranges
            //
            // an `&` the *author* wrote over a non-place never reaches here: the parser refuses it,
            // because a call is not a place whatever it returns and `&5` names nothing at all. **that is
            // the whole marker**, and it is why no flag on the node was needed: an AddrOfExprNode
            // over a non-place is, by construction, one the compiler wrote - CallResolver's borrow
            // coercion, OwnershipPass's wrap of a T& declaration or return, its `#[implicit]`
            // receiver, the parser's method receiver, or emit_resolved_member_call. so this arm
            // only ever sees an address something in the same expression is about to read through
            // - and where that is not true, the destination refuses it (see resolve_value_arrival)
            if (borrow_operand_needs_storage(*addr->operand)) {
                request_storage_for(expr);
            }

            break;
        }

        case NodeType::n_expr_deref:
        {
            auto *deref = static_cast<DerefExprNode *>(expr);
            deref->operand = walk_expression(deref->operand);
            break;
        }

        case NodeType::n_expr_peel:
        {
            auto *peel = static_cast<PointerValueNode *>(expr);
            peel->operand = walk_expression(peel->operand);
            break;
        }

        case NodeType::n_expr_index:
        {
            auto *index_expr = static_cast<IndexExprNode *>(expr);

            for (ExprNode *index : index_expr->element_call == nullptr ? index_expr->indices : std::vector<ExprNode *>{}) {
                refuse_place_beside(*index_expr->base, handovers_in(index, &_pieces.stored()), *index_expr);
            }

            // element_call is not reseated, and its type is why: it holds a *call*, and the only
            // replacement this walk performs wraps a member access. so there is nothing it could
            // become that would not also be a type error here
            walk_expression(index_expr->element_call);

            index_expr->base = walk_expression(index_expr->base);

            // an element of a `T[N]` a call answered, the member arm's case
            if (index_expr->element_call == nullptr && index_expr->base != nullptr
                && inline_array_base_needs_storage(*index_expr->base)) {
                request_storage_for(index_expr);
            }

            for (auto *&index : index_expr->indices) {
                index = walk_value_edge(index);
            }
            break;
        }

        case NodeType::n_type_cast:
        {
            auto *cast = static_cast<TypeCastNode *>(expr);

            // a written cast answers an owner of its own. one that may miss retains on the hit
            if (!cast->is_implcit && moves_an_owner(cast->result_type())) {
                if (!explicit_cast_copies_source(*cast)) {
                    read_operand(cast->expr);
                    break;
                }

                cast->expr = arrive_value(
                    cast->expr,
                    ValueType::make_mutable(value_result_type(*cast->expr)),
                    nullptr,
                    ValueDestination::t_cast
                );
                break;
            }

            // any other is transparent for storage: the operand's requests belong to the enclosing
            // value edge. binding here around a residual `T&` wrap refused the slot the argument
            // `&` had just requested, and TypeChecker reported argument_fit and this pass disagreeing
            cast->expr = walk_expression(cast->expr);
            break;
        }

        // the nodes this pass inserts itself, and instanceof. a retain wraps a place this walk has
        // already been through, so re-walking it would report a moved-from read twice - but an
        // `instanceof` operand is a read like any other, and its subtree has to be reached or a
        // use-after-move inside it is never seen
        case NodeType::n_expr_instanceof:
        {
            auto *instance_of = static_cast<InstanceOfExprNode *>(expr);
            read_operand(instance_of->operand);
            break;
        }

        case NodeType::n_expr_retain:
            break;

        // `strong($w)` **retains**, so its result is one reference nobody holds. it is the same shape a
        // class-returning call is, and it wants the same answer: whoever keeps the value owns that
        // reference, and where nobody does the statement has to give it back
        //
        // no arm of its own beyond the walk - the two forms below register it, because they are where a
        // strong is *produced without being kept*. an upgrade that arrives somewhere - a declaration, a
        // guard binding, an argument - is an ordinary value arrival and already owned
        case NodeType::n_expr_strong:
        {
            auto *strong = static_cast<StrongExprNode *>(expr);
            read_operand(strong->operand);
            break;
        }

        // the base is looked through and not kept: the result is what the continuation produced
        case NodeType::n_expr_optional_chain:
        {
            auto *chain = static_cast<OptionalChainExprNode *>(expr);
            read_operand(chain->base);

            // **a value edge, not a plain walk.** a nested `$a?->child()?->save()` has an inner
            // chain whose base is a call, and that call addresses the *outer* marker. binding
            // the call at the statement would evaluate it before the outer chain has pushed
            // its slot. walk_value_edge binds the inner base around the inner chain, so the
            // call runs inside the outer continuation
            //
            // the continuation is rooted at the marker, which stands for the base rather than
            // holding it - so it cannot ask for the base a second time. a place continuation
            // copies on the present path; a computed one is already an owner
            const auto arrive = [this](ExprNode *continuation) { return arrive_computed_place(continuation); };

            chain->continuation = chain->is_found_again
                ? walk_found_again(*chain, arrive)
                : walk_skippable_operand(chain->continuation, "?->", arrive);
            break;
        }

        // the left is kept on the path where it was there, so its payload is what the `??` hands over
        case NodeType::n_expr_null_coalesce:
        {
            auto *coalesce = static_cast<NullCoalesceExprNode *>(expr);
            coalesce->lhs = take_optional(coalesce->lhs, ValueDestination::t_coalesced);
            coalesce->rhs = walk_skippable_operand(coalesce->rhs, "??", [this](ExprNode *rhs) {
                return arrive_computed_place(rhs);
            });

            break;
        }

        // OperatorRewriter plants one around a match arm whose value expanded a collection literal,
        // so this walk has to reach it: the default walks nothing. temps are this node's, not the frame's
        case NodeType::n_expr_temp_bind:
        {
            auto *bind = static_cast<TemporaryBindExprNode *>(expr);

            for (VarDeclNode *temp : bind->temporaries) {
                const ValueType type = temp->has_type() ? temp->type() : ValueType::make_unknown();

                temp->init_expr = resolve_value_arrival(
                    temp->init_expr,
                    type,
                    nullptr,
                    ValueDestination::t_declaration
                );

                if (needs_destruction(type)) {
                    _frames.back().locals.push_back(temp);
                }
            }

            // an interpolation's holes and a match arm's literals, one after the other
            const StatementPieces outside = _pieces;
            _pieces.next_statement();

            for (auto &stmt : bind->statements) {
                stmt = walk_piece(stmt);
            }

            if (bind->body != nullptr) {
                refuse_gone(*bind->body);
            }

            // the bind is about to die, so its body hands the temp over the way a `return` does.
            // those temps are this node's, not the frame's: erase the move after teardown so a
            // match arm does not look like it moved a function-local on one branch
            const ValueType wanted = bind->body != nullptr
                ? ValueType::make_mutable(value_result_type(*bind->body))
                : ValueType::make_unknown();

            bind->body = resolve_value_arrival(
                bind->body,
                wanted,
                nullptr,
                ValueDestination::t_return
            );

            if (bind->teardown.empty()) {
                const std::optional<BorrowChain> body_chain = movable_borrow_chain(bind->body);

                for (size_t i = bind->temporaries.size(); i-- > 0;) {
                    VarDeclNode *temp = bind->temporaries[i];

                    if (_state.is_gone(temp) || !needs_destruction(temp->type())) {
                        continue;
                    }

                    // the body is a load of this temp (`Deref` of the dying T&). dropping it
                    // here frees what the load just aliased (fluent_with_second_temp)
                    if (body_chain.has_value() && place_root_of(body_chain->root) == temp) {
                        continue;
                    }

                    std::vector<std::string> path;
                    emit_drop(temp, path, temp->type(), bind->teardown);
                }
            }

            std::erase_if(_frames.back().locals, [&](const VarDeclNode *local) {
                return std::find(bind->temporaries.begin(), bind->temporaries.end(), local) != bind->temporaries.end();
            });

            for (VarDeclNode *temp : bind->temporaries) {
                _state.forget(temp);
            }

            _pieces = outside;
            break;
        }

        // **a match owns a declaration and N scopes, so it is walked like the statement it half is.**
        // named here rather than left to `default:` for the reason the arms above are: that one walks
        // nothing, so a subtree reached only through this node would never be walked at all - which is
        // exactly what left an interpolation inside an arm with no scope to materialize its
        // pieces into, reported as this pass and argument_fit disagreeing
        //
        // the order is the order it runs in: the subject, then each arm's bindings and body, then that
        // arm's value. **the value goes through walk_value_edge**, which opens a MaterializationScope of
        // its own - so a temporary an arm's value makes lives and dies inside that arm, which is the
        // only place it could: an arm is a branch, and a temporary bound at the statement would be
        // acquired on one path and released on all of them
        case NodeType::n_expr_match:
        {
            auto *node = static_cast<MatchExprNode *>(expr);

            if (node->subject != nullptr) {
                // what a match inside an expression reads is made in its turn, and each time
                _subject_inside = _statement_match != node ? node->subject : nullptr;
                walk_statement(make_ref(node->subject));

                const auto &locals = _frames.back().locals;

                if (_unsure > 0 && !locals.empty() && locals.back() == node->subject) {
                    plant_made_flag(*node->subject);
                }
            }

            // **each arm starts from the pre-match `_state`**, the same snapshot/restore an `if`
            // uses. walking them against one shared set made `ok => consume(mv $x)` mark `$x`
            // moved before `error => use($x)` was walked, a false use-after-move on exclusive
            // arms. exclusive arms that each initialize an owning field once initialize it once.
            // arms that rejoin merge; arms that leave contribute nothing to the join
            const StorageState before = _state;
            std::vector<StorageState> joining;

            for (MatchExprNode::Arm &arm : node->arms) {
                _state = before;

                ExitKind scope_exit = ExitKind::t_none;

                if (arm.scope != nullptr) {
                    scope_exit = walk_scope(*arm.scope);
                }

                if (scope_exit != ExitKind::t_none) {
                    continue;
                }

                // mixed arms: the match is t_materializable, so each place arm copies here.
                // all-place stays a walk - the match itself is the address
                ++_unsure;

                if (!node->yields_a_place) {
                    arm.value = arrive_computed_place(arm.value);
                } else {
                    arm.value = walk_value_edge(arm.value);
                }

                --_unsure;

                if (arm.value != nullptr && expression_never_returns(*arm.value)) {
                    continue;
                }

                joining.push_back(std::move(_state));
            }

            join_exclusive(before, std::move(joining));
            break;
        }

        // a leaf: it stands for a value the enclosing chain already evaluated and owns
        case NodeType::n_expr_chain_base:
            break;

        // a leaf: an allocation has no operand, only the class type it was synthesized for
        case NodeType::n_expr_class_alloc:
            break;

        // capture is by value, evaluated in this frame. RecursiveVisitor already walks
        // captured_values; this pass has its own switch whose default walks nothing - the
        // n_expr_match trap one node over. each capture arrives as an initialization of the
        // environment property, so classify_copy and a copy constructor apply with no arm
        // here. then ensure_deinit for the environment: an anonymous layout is in neither
        // `_instantiations` nor `_type_module`, so the sweep never asks and this is the only
        // place that can
        case NodeType::n_expr_closure:
        {
            auto *node = static_cast<ClosureExprNode *>(expr);

            if (node->environment_type != nullptr) {
                for (size_t i = 0; i < node->captured_values.size(); i++) {
                    // a copy, not a move: capture-by-value leaves the original in the enclosing
                    // frame. `mv $name` in a closed capture list wraps the place in a MoveExprNode,
                    // which arrive_value consumes above and marks the source moved-from - so this
                    // destination stays t_declaration and does not have to know about the list
                    node->captured_values[i] = resolve_value_arrival(
                        node->captured_values[i],
                        node->environment_type->get_property_type(i),
                        nullptr,
                        ValueDestination::t_declaration
                    );
                }

                ensure_deinit(
                    ValueType::make_complex(node->environment_type),
                    node->token
                );
            }

            break;
        }

        case NodeType::n_member_access:
        {
            auto *access = static_cast<MemberAccessNode *>(expr);
            auto &base = access->get_base_node();

            if (base.has() && base.is_expression_node()) {
                // **reseated**, the way AST::OperatorRewriter's arm is and AST::PointerAdjuster's is
                // not: a base can be replaced here, and the reference has to follow it
                ++_place_base_depth;
                ExprNode *walked = walk_expression(base.unsafe_ptr<ExprNode>());
                --_place_base_depth;
                base = NodeReference(walked->get_node_type(), walked);

                // **a base with no storage of its own needs some** - `$o->mid()->tag`, where the value
                // the call handed back is nowhere a `->` can reach into
                //
                // recorded, not rewritten. nothing between here and the flush reads the base, and the
                // two positions that *refuse* a temporary instead of binding one then leave the tree
                // exactly as it was written
                if (member_base_needs_storage(*walked)) {
                    request_storage_for(access);
                }
            }

            std::vector<std::string> path;
            VarDeclNode *root = member_path_of(expr, path);

            const bool filling = _fill_root == root && _fill_path == path;

            if (!filling && root != nullptr && !path.empty()) {
                const std::vector<std::string> holder(path.begin(), path.end() - 1);

                // what it lies in was refused on the way here
                const bool is_known = _state.is_gone(root, holder) || _state.may_be_gone(root, holder);
                const auto hole = is_known ? std::nullopt : hole_read(root, path);

                if (hole.has_value()) {
                    const bool maybe = *hole == Hole::t_maybe;

                    _collector.collect_issue<Issue::UseAfterMove>(
                        code_ref_for(location_of_expression(expr)), fmt::format(
                            "'{}' {} moved out of.",
                            place_spelling(root, path),
                            maybe ? "may have been" : "has been"
                        )
                    );
                }
            }

            break;
        }

        default:
            // literals, nulls, operators: nothing owns anything
            break;
    }

    return expr;
}

ExprNode *OwnershipPass::resolve_value_arrival(
    ExprNode *expr,
    const ValueType &wanted,
    const VarDeclNode *param,
    ValueDestination destination
)
{
    // **a borrow destination does not read the value, it keeps the address.** so this edge is the
    // wrong place to destroy the temporary. Which of the three answers that means depends on how long
    // the destination holds on:
    //
    //  - an **argument** is read *during* the call. argument_forwards is the question: a borrow
    //    or a by-value window (`string::view`) opens no scope, so `show("{$i}")` still has the
    //    string; a primitive or an owning value binds, so `echo make()->doubled()` drops the
    //    buffer after `doubled()` returns
    //  - a **declaration, an assignment, a return or an initialization** keeps it past the statement
    //    entirely, and no lifetime a temporary can have would be long enough. refused
    //  - anything else *reads* the value, so this edge outlives every request below it. bound
    //
    // Asked of `wanted` rather than of the parameter, so all four destinations answer through one
    // rule. That is also what makes it hold whether or not AST::CallResolver has addressed the
    // argument yet - a different pass in the same fixpoint, which may not have run
    if (destination == ValueDestination::t_argument && argument_forwards(wanted)) {
        return arrive_value(expr, wanted, param, destination);
    }

    return walk_seated(expr, wanted.is_pointer(), [&](ExprNode *arriving) {
        return arrive_at_edge(arriving, wanted, param, destination);
    });
}

ExprNode *OwnershipPass::arrive_at_edge(
    ExprNode *expr,
    const ValueType &wanted,
    const VarDeclNode *param,
    ValueDestination destination
)
{

    if (wanted.is_pointer()) {
        // **the same AddrOf CallResolver plants at an argument.** a T& declaration (and a T&
        // return) keeps an address past the statement, so a place that already answers a
        // parameter - `$a[0]`, `$i`, a field - has to be addressed here too, or arrive_value
        // copies the element and TypeChecker reports `Track` arriving at `Track&`. asked of
        // AST::argument_fit / fit_is_borrow, the one ranking, and of AST::borrow_place_if_wanted,
        // the one wrap. t_borrow_through stays out: a `ptr<T>` at a `T&` still needs the
        // explicit cast. a temporary ranks t_borrow_temporary and the scope below refuses it
        if (expr != nullptr) {
            const ArgumentFit fit = argument_fit(expr->result_type(), expr, wanted);

            if (fit_is_borrow(fit)) {
                expr = borrow_place_if_wanted(_current_module->nodes, expr, fit);
                _changed = true;
            }
        }

        // one rule, worded as the **source** spells it: the author's own `&`, or a borrow the
        // destination asked for and the wrap above inserted. asked of `expr` rather than
        // of what arrive_value hands back, which is what the wording means and is also the only order
        // a scope allows - a refusal states its reason when it opens. the two answer alike on every
        // path that can reach here: the wrappings arrive_value adds are a retain, which takes a place,
        // and an interface cast, which needs a non-pointer destination
        const bool addressed = expr != nullptr && expr->get_node_type() == NodeType::n_expr_addrof;
        const size_t mark = _pending_temporaries.size();

        MaterializationScope scope(
            *this,
            addressed ? "the address of" : "a borrow of",
            "would point into a value destroyed at the end of this statement"
        );

        ExprNode *arrived = arrive_value(expr, wanted, param, destination);

        // a T& declaration or return keeps the address past the statement, which is
        // AST::place_outlives_statement's question. the AddrOf arm only requests storage for a
        // non-place (`t_borrow_temporary`, an operator [] receiver); a GEP of a temporary
        // (`make()[0]` on `T[N]`) is already a place, so without this the wrap type-checks and
        // dangles. skip when the walk already requested: operator [] of a container is the
        // same destination and the better wording. arguments never reach here, so a call-site
        // borrow still forwards
        if (addressed && _pending_temporaries.size() == mark) {
            ExprNode *operand = static_cast<AddrOfExprNode *>(expr)->operand;

            if (operand != nullptr
                && is_place_expression(*operand)
                && !place_outlives_statement(operand)) {
                request_storage_for(expr);
            }
        }

        return scope.close(arrived);
    }

    // the close is **last** on purpose: arrive_value decides copy-or-move while the expression is
    // still the place it was written as, so a class-typed member read off a temporary is wrapped in a
    // retain by the ordinary copy rule - and only then does the temporary that owns the storage close
    // over the retain. retain-then-release, with no arm here that knows a temporary exists
    MaterializationScope scope(*this);
    return scope.close(arrive_value(expr, wanted, param, destination));
}

ExprNode *OwnershipPass::arrive_value(
    ExprNode *expr,
    const ValueType &wanted,
    const VarDeclNode *param,
    ValueDestination destination
)
{
    if (expr == nullptr) {
        return nullptr;
    }

    if (wanted.is_interface()) {
        // **wherever a class is about to be erased, its deinit has to exist** - and this is the last place
        // the concrete class is known. an erased value's release reaches the class's release thunk through
        // its vtable, and that thunk runs the deinit when the count hits zero; without one it frees the
        // block and the destructor never fires
        //
        // at the top rather than in the t_retain arm below, because a widening is not always a retain: a
        // *call result* is already one reference nobody else holds and takes an early return further down,
        // so `Drawable $d = Circle(1.0);` - a program whose only handle is erased - skipped that arm and
        // silently tore the object down without its destructor
        //
        // asked **under** the implicit casts, because the widening usually arrives as one and the cast's
        // own type is the interface, which names no class to give a deinit to
        const ExprNode *widened = strip_implicit_casts(expr);
        const ValueType source = widened != nullptr ? widened->result_type() : expr->result_type();

        if (source.is_class()) {
            ensure_deinit(source, location_of_expression(expr));
        }
    }

    const bool explicit_move = expr->get_node_type() == NodeType::n_expr_move;

    if (explicit_move) {
        auto *move = static_cast<MoveExprNode *>(expr);

        const OwnedPlace place = owned_place_moved(move->operand);

        if (place.root == nullptr) {
            _collector.collect_issue<Issue::PartialMove>(
                code_ref_for(move->token_move),
                "'mv' can only move a whole variable - moving a field or an element out of a value "
                "is not supported yet"
            );
        }
        else if (place.path.empty()
            && place.root->has_type()
            && parameter_auto_borrows(place.root->type())) {
            // a foreach `&$s` is a whole varref of an element, not an owner. unwrapping `mv`
            // here bitwise-copies nested arrays while `$got` still holds them
            _collector.collect_issue<Issue::PartialMove>(
                code_ref_for(move->token_move),
                fmt::format(
                    "'mv' can only move a whole variable - '{}' is a borrow into storage owned elsewhere",
                    place.root->name_full()
                )
            );
        }
        else if (const auto refusal = field_move_refusal(
            place.root,
            place.path,
            method_this_of(_current_function)
        )) {
            _collector.collect_issue<Issue::PartialMove>(
                code_ref_for(move->token_move),
                *refusal
            );
        }
        else {
            // the read happens before the move: `$b = mv $a` on an already-moved `$a` is a
            // use-after-move, not a second transfer
            move->operand = walk_expression(move->operand);
            move->operand->hands_over = true;
            _state.hand_over(place.root, place.path);

            if (place.root == borrowed_receiver()) {
                _receiver_move_sites.emplace(place.path, move->token_move);
            }
        }

        // the marker's whole job is done. from here the tree is the plain place expression, and
        // nothing about the move survives except the absence of the copy diagnostic below
        _changed = true;
        return move->operand;
    }

    // a `mv` parameter given a place the caller did not mark. the error is the point of the
    // annotation: a function that quietly swallowed its argument would be indistinguishable at the
    // call site from one that borrowed it
    //
    // **deliberately is_place_expression and not AST::read_reaches_storage**, which would read as
    // catching a borrow-returning call and does not: an argument whose type needs reconciling arrives
    // here already wrapped in the implicit cast AST::CallResolver inserted, and this gate is asked of
    // the cast. so `consume($rows->at(0))` is not refused - it is *copied*, by the ordinary arrival
    // one level down, which is sound if less strict than the place case beside it
    if (param != nullptr && param->takes_ownership && is_place_expression(*expr)
        && param->name_full() != "$this") {
        // reported at the *argument*, not at the parameter: the annotation is the declaration's, but
        // the `mv` that has to be written is the caller's. `$this` has no slot for `mv` at `$h->take()`
        _collector.collect_issue<Issue::MoveRequired>(
            code_ref_for(location_of_expression(expr)), fmt::format(
                "'{}' takes ownership of this argument - write 'mv' in front of it, or the value would "
                "be handed over without the call site saying so.",
                param->name_full()
            )
        );

        return walk_expression(expr);
    }

    // `S(mv $l)` at a `T?`: the cast wraps what was moved, and the `mv` is still the whole argument
    if (expr->get_node_type() == NodeType::n_type_cast) {
        auto *cast = static_cast<TypeCastNode *>(expr);

        if (cast->is_implcit && cast->expr != nullptr && cast->expr->get_node_type() == NodeType::n_expr_move) {
            cast->expr = arrive_value(
                cast->expr,
                ValueType::make_mutable(value_result_type(*cast->expr)),
                nullptr,
                destination
            );

            return expr;
        }
    }

    // an implicit cast is transparent: copy the place inside it, as the operand's type. a cast is
    // t_materializable, so skipping this hands the value over with no retain
    if (TypeCastNode *cast = place_under_implicit_cast(*expr)) {
        // AST::value_result_type is the peel, including the incomplete-pointee case where the
        // pointer *is* the value. reconstructing it here from read_peels_pointer and value_type_of
        // skipped make_mutable on that path, so a const ptr<Handle> arrived as a different type
        // than every other copy in this function
        cast->expr = arrive_value(
            cast->expr,
            ValueType::make_mutable(value_result_type(*cast->expr)),
            nullptr,
            destination
        );

        return expr;
    }

    if (expr->get_node_type() == NodeType::n_type_cast) {
        auto *cast = static_cast<TypeCastNode *>(expr);

        if (explicit_cast_copies_source(*cast)) {
            cast->expr = arrive_value(
                cast->expr,
                ValueType::make_mutable(value_result_type(*cast->expr)),
                nullptr,
                destination
            );

            return expr;
        }
    }

    expr = walk_expression(expr);

    // a read that reaches storage is copied; a computed value is moved. a call returning a borrow
    // is on the copying side (`string $s = $a->at(0)` still names the array's element)
    if (!read_reaches_storage(*expr)) {
        return expr;
    }

    // `$p = Probe()->add(1)` and `return make()->unwrap()`: the T& names a compiler temp that dies
    // at the semicolon. skip the copy, do not mark moved here - bind_pending skips that temp's
    // teardown, and a `$__guardN` hoist is marked after its else arm has dropped the holder
    if (!wanted.is_pointer() && destination != ValueDestination::t_coalesced
        && destination != ValueDestination::t_cast && elides_dying_borrow(expr)) {
        VarDeclNode *seat = place_root_of(movable_borrow_chain(expr)->root);

        // plain bytes can be read again, as an index is where the base of a `?->` is found again
        if (seat != nullptr && classify_copy(seat->type()) != CopyKind::t_bytes) {
            _state.hand_over(seat);
        }

        return expr;
    }

    // `$h->take()`: no syntactic `mv` on the receiver, and a t_bytes holder still consumes `$h`
    if (destination == ValueDestination::t_argument
        && param != nullptr
        && param->takes_ownership
        && param->name_full() == "$this") {
        const OwnedPlace place = owned_place_moved(expr);
        const bool whole = place.root != nullptr && place.path.empty()
            && place.root->has_type() && !place.root->type().is_pointer();

        if (!whole) {
            _collector.collect_issue<Issue::PartialMove>(
                code_ref_for(location_of_expression(expr)),
                "'mv $this' can only consume a whole owned local"
            );
            return expr;
        }

        _state.hand_over(place.root, {});
        expr->hands_over = true;
        return expr;
    }

    // **a value arriving at a `T?` is copied as a `T`.** through AST::arrival_destination_of, which is
    // the peel AST::TypeChecker and AST::argument_fit already make and this was the reader that did not.
    // so the copy was classified against the pair, which folds its two properties and answers
    // t_synthesizable, and ensure_copy_constructor then built a copy constructor for the *layout*, whose
    // parameter is `const T?&`. the place handed to it is a `T&`, and the whole thing came out as
    // "cannot implicitly convert 'string&' to 'const string?&'" at a `return` - a sentence about a type
    // the author never wrote
    //
    // only a place reaches this, which is why it went unnoticed: `return $s` of a whole local is a
    // handover and never asks for a copy at all, so `T?` worked everywhere except out of a field
    const ValueType copy_target = arrival_destination_of(value_result_type(*expr), wanted);

    // after the place test, not beside it: classifying descends into the type's properties, and a
    // non-place has already left with no copy to make
    const CopyKind copy_kind = classify_copy(copy_target);

    if (copy_kind == CopyKind::t_bytes) {
        mark_bytewise_copy(expr);
        return expr;
    }

    // a borrow parameter is not a destination at all: nothing changes hands, so a place is exactly
    // what belongs there. the wanted type being a pointer already answers this, since classify_copy
    // answers t_bytes for one - but a coercion may not have run yet, so the receiver of a member call
    // arrives here as a bare place against a struct parameter type
    if (param != nullptr && param->has_type() && param->type().is_pointer()) {
        return expr;
    }

    const OwnedPlace place = owned_place_moved(expr);
    VarDeclNode *source = place.root;

    // implicit moves: a returned local, an initialization, and an argument handover_reads_in proved
    // (`return f($x)` ends `$x` the same way `return $x` does). without the first, `$a = Buffer(...)`
    // frees the buffer twice
    const bool hands_over_to_callee =
        destination == ValueDestination::t_argument
        && param != nullptr
        && _handover_reads.count(expr) > 0;

    const bool moves_implicitly =
        destination == ValueDestination::t_return
        || destination == ValueDestination::t_initialization
        || hands_over_to_callee;

    // ...but only of a place that holds its own value. a place read *through* a borrow is not the owner
    // of anything: `return $src` on a `Box& $src` hands the caller a duplicate of a value that stays
    // alive behind the borrow, so marking the borrow moved would claim an ownership the callee never
    // had - and then nothing destroys the original while the caller destroys the copy. so this is a
    // copy, and it reaches the copy constructor below like any other
    //
    // reachable before copies existed too, where it was a silent bitwise copy of an owning struct and
    // a double free waiting for the second destructor. now it is either a real copy or a located error
    const bool source_owns_its_value =
        source != nullptr && source->has_type() && !source->type().is_pointer();

    const bool field_ok = place.path.empty()
        || !field_move_refusal(source, place.path, method_this_of(_current_function)).has_value();

    // a method `$this` outlives the call: `return $this->item` copies. a dying local's field
    // at t_return is the same transfer as `return $local`
    const bool implicit_field =
        !place.path.empty()
        && field_ok
        && (destination == ValueDestination::t_return || hands_over_to_callee);

    const bool implicit_whole = place.path.empty() && source_owns_its_value;

    if (moves_implicitly && (implicit_whole || implicit_field) && source_owns_its_value) {
        _state.hand_over(source, place.path);
        expr->hands_over = true;
        return expr;
    }

    // **the copy, dispatched on the one classification made above.** a switch and not a ladder of
    // `if`s, and with no `default:`: a fifth way to copy a value cannot be added to AST::CopyKind
    // without answering it here, which is the whole point of there being one enum. re-asking the
    // copy-constructor lookup to find out whether the type had an answer at all would make the
    // refusal an arm nothing named - and a disagreement between the two would be a silently
    // byte-copied owner
    FunctionDeclNode *copy_ctor = nullptr;

    switch (copy_kind) {
        // answered above, ahead of the borrow escape and the move analysis, because a value with
        // nothing to arrange is not this pass's business at all. named here to keep the switch total
        case CopyKind::t_bytes:
            return expr;

        // **a class is copied by retaining it.** this is the one place the two storage classes part
        // ways, and it is the whole of the difference.
        //
        // A struct that owns something cannot be duplicated, because there is no way to say what
        // duplicating the thing it owns would mean. A class value owns a *count*, and one more
        // reference to the same object is exactly what a copy of it is.
        //
        // So where a struct gets the diagnostic below, a class gets a retain, and the destination it
        // arrives at owes the matching release: a local at its scope's end, a by-value parameter at the
        // end of the callee's body, a field when it is overwritten or its owner is torn down.
        //
        // An explicit `mv` still works and is still cheaper - it hands the existing reference over
        // instead of adding one. It is just no longer the only option.
        //
        // Note this is reached for a *place* only. A class-typed call result is already one reference
        // nobody else holds, and the early return above lets it through untouched
        case CopyKind::t_retain:
            return &_current_module->nodes.emplace_back<RetainExprNode>(expr);

        // **and the compiler writes that constructor itself when the answer is not a guess**: a struct
        // whose properties each have a copy of their own is copied by copying each of them. built here
        // rather than checked for as a second kind of copy, so what follows cannot tell a synthesized
        // copy constructor from a written one - the whole difference is who wrote the body, which is why
        // this arm and the one below meet at the same emission past the switch
        case CopyKind::t_synthesizable:
            copy_ctor = ensure_copy_constructor(copy_target, location_of_expression(expr));
            break;

        // **a struct says what its copy is by declaring a constructor that takes a borrow of itself.**
        // the type holding the raw pointer is the only one that knows what duplicating it means, and
        // this is it saying so. It is the hole a type that owns a raw pointer has to fill first,
        // and the one the others hang off.
        //
        // Recognised rather than newly spelled, so the explicit `Foo($a)` and this implicit copy are
        // one declaration - one way to copy a value rather than two to keep in step.
        //
        // Nothing downstream needs to know either. The result is a call, so it is not a place, and the
        // callee's implicit `return $this` makes it an owner nobody else holds through the t_return
        // move above.
        //
        // The position of this whole switch among its neighbours is load-bearing. It sits after the
        // implicit moves, because a returned local and an initialization *move*, which is cheaper and
        // always correct - and because a constructor's own `return $this` would otherwise call the copy
        // constructor from inside the copy constructor
        case CopyKind::t_constructor:
            copy_ctor = copy_constructor_for(copy_target);
            break;

        // nobody has said what a copy of this would mean. an arm of its own now, rather than whatever was
        // left over once a copy-constructor lookup on the way past came back null
        case CopyKind::t_none:
            reject_uncopyable(
                expr,
                destination == ValueDestination::t_coalesced || destination == ValueDestination::t_guarded
                    ? unwrapped_type_of(wanted)
                    : wanted,
                source,
                place.path,
                destination
            );
            return expr;

        // a `T[N]` whose element is not a byte copy. no ComplexType, so no constructor to hang
        // the loop on - ensure_inline_array_copy is the function that *is* that loop, and the
        // emission below is the same call the two constructor arms make
        case CopyKind::t_elements:
            copy_ctor = ensure_inline_array_copy(copy_target, location_of_expression(expr));
            break;
    }

    // the classifier named a function for every arm that reaches here - t_constructor because it
    // read the slot, t_synthesizable because ensure_copy_constructor has just filled it,
    // t_elements because ensure_inline_array_copy has just written the loop. a null is a
    // compiler bug rather than a program error. reporting the author-facing refusal instead would
    // blame them for it, which is exactly the divergence this switch exists to make impossible
    assert(copy_ctor != nullptr && "a copy the classifier named has no constructor to call");

    // the type's own name, positioned at the copy rather than at the declaration: this is the call
    // the author could have written by hand, and a diagnostic about it has to point at where the
    // copy happens
    const TokenReference &at =
        virtual_token(copy_ctor->func_name(), Token::Type::t_identifier, location_of_expression(expr));

    return &emit_resolved_member_call(copy_ctor, at, expr);
}

void OwnershipPass::reject_uncopyable(
    ExprNode *expr,
    const ValueType &wanted,
    const VarDeclNode *source,
    const std::vector<std::string> &path,
    ValueDestination destination
)
{
    // **the one way out that is not about this type at all**, so it is spelled once ahead of the two arms
    // that offer it: whether the whole value can be moved instead is a property of `source` and of nothing
    // else. a non-empty path is a field: `mv $a->storage` is the transfer, or the whole `$a`
    const std::string transfer = (source != nullptr && path.empty())
        ? fmt::format("Write 'mv {}' to transfer it", source->name_full())
        : std::string("Move the whole value rather than a part of it");

    // **a tagged optional gets its own wording, because the general one names something unspellable.**
    // the refusal below ends in "give '{}' a copy constructor", and there is nowhere to write one for a
    // `string?` - the pair is the compiler's layout. what its author can do is give the *payload* one, or
    // bind the value with `guard` and copy that
    if (wanted.is_wrapped_optional()) {
        const ValueType payload = wanted.optional_payload();

        _collector.collect_issue<Issue::CannotCopy>(
            code_ref_for(location_of_expression(expr)),
            fmt::format(
                "'{}' may hold a '{}', which owns a resource and cannot be copied.",
                wanted.get_type_desciption(),
                payload.get_type_desciption()
            ),
            fmt::format(
                "{}. Bind it with 'guard' and copy what that gives you, or give '{}' a copy constructor "
                "('constructor({}& $other)') to say what a copy of the value inside is.",
                transfer,
                payload.get_type_desciption(),
                payload.get_type_desciption()
            )
        );

        return;
    }

    // **a `#[unique]` type gets its own wording, and it is the opposite advice.** the general
    // refusal below ends in "give it a copy constructor", which for a type whose whole claim is that
    // one value names its storage is the one thing its author must never do
    // AST::classify_copy's reading of the same flag: asked of any type that can carry it, a class and
    // an interface being refused it where it is written
    if (wanted.has_complex_type() && wanted.get_complex_type()->is_unique) {
        _collector.collect_issue<Issue::CannotCopy>(
            code_ref_for(location_of_expression(expr)),
            fmt::format(
                "'{}' is unique: exactly one value may name its storage, so it is moved and never copied.",
                wanted.get_type_desciption()
            ),
            fmt::format(
                "{}. Or take a borrow ('{}&') if it is only being read.",
                transfer,
                wanted.get_type_desciption()
            )
        );

        return;
    }

    // a *part* of a value arriving somewhere by copy, which no wording about `mv` would help with:
    // `mv $doc->body` is rejected too, so there is nothing to suggest. reported at the assignment's
    // own token when the source names no variable at all
    if (source == nullptr) {
        _collector.collect_issue<Issue::CannotCopy>(
            code_ref_for(location_of_expression(expr)),
            fmt::format(
                "'{}' owns a resource, so this {} would copy a value that cannot be copied.",
                wanted.get_type_desciption(),
                describe(destination)
            ),
            fmt::format(
                "Give '{}' a copy constructor ('constructor({}& $other)') to say what a copy is - "
                "moving a field or an element out of a value is not supported yet.",
                wanted.get_type_desciption(),
                wanted.get_type_desciption()
            )
        );

        return;
    }

    _collector.collect_issue<Issue::CannotCopy>(
        code_ref_for(location_of_expression(expr)),
        fmt::format(
            "'{}' owns a resource and cannot be copied implicitly at this {}.",
            wanted.get_type_desciption(),
            describe(destination)
        ),
        fmt::format(
            "Write 'mv {}' to transfer ownership, take a borrow ('{}&') if the value is only being "
            "read, or give '{}' a copy constructor ('constructor({}& $other)').",
            source->name_full(),
            wanted.get_type_desciption(),
            wanted.get_type_desciption(),
            wanted.get_type_desciption()
        )
    );
}

void OwnershipPass::collect_unwind(size_t floor_frame, std::vector<NodeReference> &out)
{
    out.clear();

    for (size_t i = _frames.size(); i-- > floor_frame; ) {
        collect_frame_drops(_frames[i], out);
    }
}

void OwnershipPass::collect_frame_drops(const Frame &frame, std::vector<NodeReference> &out)
{
    // reverse declaration order: the last thing built is the first thing torn down, so a local
    // holding a borrow of an earlier one is gone before its target is
    for (auto local = frame.locals.rbegin(); local != frame.locals.rend(); ++local) {
        if (_state.is_gone(*local)) {
            // "a moved-from local is also not destroyed at the end of its scope; its destructor
            // travelled with the value"
            continue;
        }

        std::vector<std::string> path;
        std::vector<NodeReference> ends;
        emit_remaining_drops(*local, path, (*local)->type(), ends);

        if ((*local)->made_flag != nullptr && !ends.empty()) {
            auto &body = _current_module->nodes.emplace_back<ScopeNode>();
            body.children = std::move(ends);

            // a loop's condition comes back here, and the next round may not make the value
            auto &cleared = _current_module->nodes.emplace_back<AssignNode>(
                &local_place(*_current_module, *(*local)->made_flag),
                &_current_module->nodes.emplace_back<LiteralBoolExprNode>(
                    virtual_token("false", Token::Type::t_bool_literal, (*local)->token_varname)
                ),
                (*local)->token_varname
            );
            body.children.push_back(make_ref(cleared));

            IfStatementNode &branch = branch_on(
                &local_place(*_current_module, *(*local)->made_flag),
                &body,
                (*local)->token_varname
            );
            branch.ends_if_made = true;
            out.push_back(make_ref(branch));
            continue;
        }

        out.insert(out.end(), ends.begin(), ends.end());
    }
}

void OwnershipPass::emit_drop(
    VarDeclNode *root,
    std::vector<std::string> &path,
    const ValueType &type,
    std::vector<NodeReference> &out
)
{
    // **the place is built once and handed over.** they are the same place - only one arm ever
    // runs - and lifting it is what lets storage that is *not*
    // rooted in a declaration be dropped by the same rules: a static property's global is a place
    // like any other, and had no spelling here while a root was a VarDeclNode
    emit_drop_of_place(make_place(root, path), type, root->token_varname, out);
}

void OwnershipPass::emit_counted_loop(
    uint64_t length,
    bool reverse,
    const TokenReference &at,
    ScopeNode &into,
    const std::function<void(VarDeclNode &index, ScopeNode &body)> &fill
)
{
    const ValueType usize = ValueType(ValueTypePrimitive::t_usize);

    auto &i_type = _current_module->nodes.emplace_back<TypeNode>(usize);
    auto &i_decl = _current_module->nodes.emplace_back<VarDeclNode>(
        virtual_token(fmt::format("$__i{}", ++_temporary_count), Token::Type::t_varname, at),
        &i_type
    );
    i_decl.init_expr = &_current_module->nodes.emplace_back<LiteralIntExprNode>(
        virtual_token(reverse ? std::to_string(length) : "0", Token::Type::t_integer_literal, at),
        ValueTypePrimitive::t_usize
    );
    into.add_vardecl(i_decl);

    const char *cmp_spelling = reverse ? ">" : "<";
    const char *step_spelling = reverse ? "-" : "+";
    const Operator *cmp = _collector.operators.get_operator(cmp_spelling);
    const Operator *step = _collector.operators.get_operator(step_spelling);
    assert(cmp != nullptr && step != nullptr);

    auto &cmp_op = _current_module->nodes.emplace_back<OperatorNode>(
        virtual_token(cmp_spelling, Token::Type::t_unknown, at),
        cmp
    );
    auto &step_op = _current_module->nodes.emplace_back<OperatorNode>(
        virtual_token(step_spelling, Token::Type::t_unknown, at),
        step
    );

    auto &i_read = AST::local_place(*_current_module, i_decl);
    auto &bound = _current_module->nodes.emplace_back<LiteralIntExprNode>(
        virtual_token(reverse ? "0" : std::to_string(length), Token::Type::t_integer_literal, at),
        ValueTypePrimitive::t_usize
    );
    auto &condition = _current_module->nodes.emplace_back<BinaryExprNode>(&cmp_op, &i_read, &bound);

    auto &loop_scope = _current_module->nodes.emplace_back<ScopeNode>();

    auto add_step = [&]() {
        auto &i_lhs = AST::local_place(*_current_module, i_decl);
        auto &i_rhs = AST::local_place(*_current_module, i_decl);
        auto &one = _current_module->nodes.emplace_back<LiteralIntExprNode>(
            virtual_token("1", Token::Type::t_integer_literal, at),
            ValueTypePrimitive::t_usize
        );
        auto &next = _current_module->nodes.emplace_back<BinaryExprNode>(&step_op, &i_rhs, &one);
        auto &i_assign = _current_module->nodes.emplace_back<AssignNode>(&i_lhs, &next, at);
        loop_scope.children.push_back(make_ref(i_assign));
    };

    if (reverse) {
        add_step();
    }

    fill(i_decl, loop_scope);

    if (!reverse) {
        add_step();
    }

    auto &loop = _current_module->nodes.emplace_back<WhileStatementNode>(&condition, &loop_scope);
    into.children.push_back(make_ref(loop));
    _changed = true;
}

void OwnershipPass::emit_inline_array_copies(
    ExprNode *dst,
    ExprNode *src,
    const ValueType &array_type,
    const TokenReference &at,
    ScopeNode &into
)
{
    const std::optional<uint64_t> length = array_type.bound_array_length();
    if (!length.has_value() || dst == nullptr || src == nullptr) {
        return;
    }

    emit_counted_loop(*length, false, at, into, [&](VarDeclNode &index, ScopeNode &body) {
        auto &i_idx = AST::local_place(*_current_module, index);
        auto &dst_elem = _current_module->nodes.emplace_back<IndexExprNode>(
            dst,
            std::vector<ExprNode *>{&i_idx},
            at
        );
        dst_elem.slot_is_bound = true;
        dst_elem.is_assignment_target = true;

        auto &i_src = AST::local_place(*_current_module, index);
        auto &src_elem = _current_module->nodes.emplace_back<IndexExprNode>(
            src,
            std::vector<ExprNode *>{&i_src},
            at
        );

        auto &elem_assign = _current_module->nodes.emplace_back<AssignNode>(&dst_elem, &src_elem, at);
        elem_assign.is_initialization = true;
        body.children.push_back(make_ref(elem_assign));
    });
}

void OwnershipPass::emit_inline_array_drops(
    ExprNode *place,
    const ValueType &array_type,
    const TokenReference &at,
    std::vector<NodeReference> &out
)
{
    const std::optional<uint64_t> length = array_type.bound_array_length();
    if (!length.has_value() || *length == 0 || place == nullptr) {
        return;
    }

    if (!needs_destruction(array_type.array_element())) {
        return;
    }

    auto &block = _current_module->nodes.emplace_back<ScopeNode>();

    emit_counted_loop(*length, true, at, block, [&](VarDeclNode &index, ScopeNode &body) {
        auto &i_idx = AST::local_place(*_current_module, index);
        auto &elem = _current_module->nodes.emplace_back<IndexExprNode>(
            place,
            std::vector<ExprNode *>{&i_idx},
            at
        );

        std::vector<NodeReference> elem_drops;
        emit_drop_of_place(&elem, array_type.array_element(), at, elem_drops);
        for (auto &drop : elem_drops) {
            body.children.push_back(drop);
        }
    });

    out.push_back(make_ref(block));
}

void OwnershipPass::emit_drop_of_place(
    ExprNode *place,
    const ValueType &type,
    const TokenReference &at,
    std::vector<NodeReference> &out
)
{
    if (type.is_inline_array()) {
        emit_inline_array_drops(place, type, at, out);
        return;
    }

    // a callable owes one release of its environment and has no properties to walk - so it answers here,
    // before the ComplexType it does not have is asked for. no deinit to ensure either: the environment's
    // teardown is uniform, because a callable's static type never says which environment it holds
    if (type.is_callable()) {
        out.push_back(make_ref(_current_module->nodes.emplace_back<ReleaseNode>(place)));
        _changed = true;
        return;
    }

    // an interface value owes exactly what a class does - one reference less - and for the same reason it
    // owes nothing else: what the object holds is decided at the moment its count reaches zero, by the
    // concrete class's own release thunk. answered here, before the ComplexType below, because an
    // interface *has* one and it is the wrong one to walk: it declares no destructor and no properties,
    // so falling through emitted nothing at all and the object leaked
    //
    // no deinit to ensure at this end - the type does not say which class is inside. that is done at the
    // widening, in resolve_value_arrival, which is the last place it is known
    if (type.is_interface()) {
        out.push_back(make_ref(_current_module->nodes.emplace_back<ReleaseNode>(place)));
        _changed = true;
        return;
    }

    // a weak reference owes one weak release, and **nothing else at all** - not the object's destructor,
    // not the object's properties. it never owned any of that; what it owned is the block staying readable
    //
    // answered here for the interface arm's reason - a weak has no ComplexType, so it would fall out of
    // the walk below and leak the block - and it *returns* for the class arm's reason, which matters more
    // here than anywhere: `class Node { weak<Node> $prev; }` is precisely the shape this whole feature
    // exists to make writable, and descending into the class a weak names would have no bottom
    if (type.is_weak()) {
        out.push_back(make_ref(_current_module->nodes.emplace_back<ReleaseNode>(place)));
        _changed = true;
        return;
    }

    const ComplexType *ct = type.get_complex_type();

    if (ct == nullptr) {
        return;
    }

    // a class owes exactly one thing here: one reference less. **not** its teardown - that belongs to the
    // moment the count reaches zero, which may be now, may be later, and may be from an entirely
    // different scope. the release decides, and the deinit is what it calls when it turns out to be the
    // last. asked for here all the same, because this is a moment the class's identity is known
    //
    // returning here rather than falling through is also what makes `class Node { Node $next; }`
    // terminate: recursing into the properties of a type that can contain itself has no bottom
    if (type.is_class()) {
        ensure_deinit(type, at);

        out.push_back(make_ref(_current_module->nodes.emplace_back<ReleaseNode>(place)));
        _changed = true;
        return;
    }

    // **a struct's teardown is a call, exactly like a class's.** inlining the destructor and a drop
    // per owning property into whatever scope held the value would mint member accesses from
    // outside the type, which `private` refuses. ensure_deinit answers the one function that
    // tears this value down, and where the body of that function is is its decision rather than
    // this one's
    FunctionDeclNode *tear_down = ensure_deinit(type, at);

    // **a teardown this pass owes and could not write is a defect, and it is said out loud.** every caller
    // reached here through needs_destruction, which for a struct is the same question ensure_deinit
    // answers - so a null here means the layout disagreed with its template, which by this point in the
    // pipeline it cannot legitimately do. and a body is walked exactly once, so the alternatives are both
    // silent: emitting nothing leaks, and deferring never converges, since nothing in the fixpoint
    // refreshes a stale layout
    if (tear_down == nullptr) {
        throw std::runtime_error(
            "ownership: no teardown could be written for '" + type.get_mangled_name()
            + "', whose layout is incomplete. This is a compiler defect, not a source error."
        );
    }

    emit_teardown_call(tear_down, place, at, out);
}

FunctionCallExprNode &OwnershipPass::emit_resolved_member_call(
    FunctionDeclNode *callee,
    const TokenReference &at,
    ExprNode *place
)
{
    assert_region_accepts_mutation(_current_function, _current_file);

    // the node, the receiver's addressing and the settlement are all AST::make_resolved_member_call's -
    // this pass is one of its two callers and adds only the round's progress flag. the place that is
    // already an address here is the `$this` of a synthesized class deinit, declared `Foo&` because a
    // by-value class parameter would own a reference and be released by the very function releasing it
    auto &call = make_resolved_member_call(*_current_module, callee, at, place);

    _changed = true;

    return call;
}

AST::ExprNode *OwnershipPass::receiver_for_teardown(AST::ExprNode *place)
{
    const ValueType type = place->result_type();

    auto mint_strip = [this](ValueType dest, ExprNode *operand) -> TypeCastNode & {
        auto &cast = _current_module->nodes.emplace_back<TypeCastNode>(dest, operand, false);
        const CastLookup lookup = cast_plan_for(*operand, dest);

        if (lookup.result == CastLookup::Result::t_ok) {
            cast.plan_decided = true;
        }

        return cast;
    };

    // an address is the deinit's `$this`, already the borrow its parameter wants. **stripped of const
    // there too**, and that is not defensive: the exemption in AST::const_receiver_refusal is spelled for
    // `is_destructor()`, and a synthesized deinit is an ordinary method - so what keeps a teardown out of
    // that rule is this function never handing one a const borrow, and it can only claim that by being
    // total.
    //
    // planted as a written TypeCastNode (implicit=false): const T& to T& is not an implicit
    // conversion. classified here so CastResolution does not have to punch t_owned for a
    // node this mint already knows the plan of
    if (type.is_pointer()) {
        if (!type.pointee().is_const()) {
            return place;
        }

        return &mint_strip(
            ValueType::make_pointer(ValueType::make_mutable(type.pointee()), false),
            place
        );
    }

    // a mutable place is what every other drop hands over
    if (!type.is_const()) {
        return place;
    }

    auto &address = _current_module->nodes.emplace_back<AddrOfExprNode>(place);

    return &mint_strip(
        ValueType::make_pointer(ValueType::make_mutable(type), false),
        &address
    );
}

void OwnershipPass::emit_teardown_call(
    FunctionDeclNode *callee,
    ExprNode *place,
    const TokenReference &at,
    std::vector<NodeReference> &out
)
{
    // spelled as the callee names itself: a written `destructor` is a keyword token, a synthesized
    // `$deinit` an identifier. taken from the declaration rather than decided here, so the two answers
    // ensure_deinit can give arrive at the same site looking like what they are
    const TokenReference &receiver_token = virtual_token(
        callee->func_name(),
        callee->name_token.has_value() ? callee->name_token.value().type() : Token::Type::t_identifier,
        at
    );

    out.push_back(make_ref(emit_resolved_member_call(
        callee,
        receiver_token,
        receiver_for_teardown(place)
    )));
}

void OwnershipPass::emit_destructor_call(
    VarDeclNode *root,
    const std::vector<std::string> &path,
    const ComplexType *ct,
    std::vector<NodeReference> &out
)
{
    FunctionDeclNode *dtor = find_destructor(ct);

    if (dtor == nullptr) {
        return;
    }

    emit_teardown_call(dtor, make_place(root, path), root->token_varname, out);
}

IfStatementNode &OwnershipPass::branch_when_present(
    VarDeclNode *tag_root,
    ScopeNode *body,
    const TokenReference &at
)
{
    // the tag, read as the `bool` property it is. no comparison against `null` is minted: `$this->__has`
    // *is* the question, and an operator lookup plus a bound null node would be two more nodes saying the
    // same thing.
    //
    // no else arm: an absent optional owes nothing, and AST::scope_exit_kind reads a branch with no else as
    // leaving nothing - which is what keeps this out of every control-flow rule
    ExprNode *condition = make_place(tag_root, std::vector<std::string>{ k_optional_has_name });

    return branch_on(condition, body, at);
}

IfStatementNode &OwnershipPass::branch_on(
    ExprNode *condition,
    ScopeNode *body,
    const TokenReference &at
)
{
    auto &branch = _current_module->nodes.emplace_back<IfStatementNode>(condition, body, nullptr);

    // emplace rather than assign: a TokenReference holds its collection by reference and so has no copy
    // assignment
    branch.token_if.emplace(virtual_token("if", Token::Type::t_if, at));

    return branch;
}

IfStatementNode &OwnershipPass::branch_when_case(
    VarDeclNode *tag_root,
    const ComplexType *ct,
    int64_t discriminant,
    ScopeNode *body,
    const TokenReference &at
)
{
    ExprNode *tag = make_place(tag_root, std::vector<std::string>{ k_enum_tag_name });

    // the literal is typed to the discriminant's own primitive rather than left to default to int32:
    // the comparison is performed at AST::binary_operation_type's answer for the pair, and a `uint8`
    // tag beside a signed literal is exactly the shape a defaulted int32 would lose against a uint8
    const ValueType tag_type = ct->get_property_type(k_enum_tag_index);

    auto &literal = _current_module->nodes.emplace_back<LiteralIntExprNode>(
        virtual_token(std::to_string(discriminant), Token::Type::t_integer_literal, at),
        tag_type.get_primitive_type()
    );

    const Operator *equals = _collector.operators.get_operator("==");
    assert(equals != nullptr && "the '==' operator is always predefined");

    auto &op_node = _current_module->nodes.emplace_back<OperatorNode>(
        virtual_token("==", Token::Type::t_unknown, at),
        equals
    );

    auto &condition = _current_module->nodes.emplace_back<BinaryExprNode>(&op_node, tag, &literal);

    return branch_on(&condition, body, at);
}

void OwnershipPass::emit_enum_case_drops(
    VarDeclNode *root,
    const ComplexType *ct,
    std::vector<NodeReference> &out,
    const TokenReference &at
)
{
    FunctionDeclNode *free_callee = nullptr;

    for (const ComplexType::EnumCase &entry : ct->enum_cases()) {
        std::vector<NodeReference> case_drops;

        // reverse declaration order within the case, which is emit_property_drops' rule and the same
        // rule a frame's locals are dropped by
        for (size_t i = entry.payload_field_count; i > 0; i--) {
            const ComplexType::Property &prop =
                ct->get_property(entry.first_payload_property + i - 1);

            if (!needs_destruction(prop.type)) {
                continue;
            }

            std::vector<std::string> path{ prop.name };
            emit_drop(root, path, prop.type, case_drops);
        }

        if (enum_payload_is_heap(entry)) {
            if (free_callee == nullptr) {
                ComplexType *layout = const_cast<ComplexType *>(ct);
                auto &decl = begin_synthesized_decl("$enum_indirect_free", at);
                decl.builtin = "enum_indirect_free";
                decl.member_kind = MemberKind::t_method;
                decl.owner_type = layout;
                decl.return_type = &_current_module->nodes.emplace_back<TypeNode>(
                    ValueType::make_void()
                );
                add_borrow_parameter(decl, "$this", ValueType::make_complex(layout), at);
                free_callee = &decl;
            }

            case_drops.push_back(make_ref(
                emit_resolved_member_call(free_callee, at, make_place(root, {}))
            ));
        }

        // a case that owns nothing reaches no new code at all - not even an empty branch. the same
        // property the optional arm has, and what keeps a plain enum's teardown exactly the nothing it
        // was before payload cases existed
        if (case_drops.empty()) {
            continue;
        }

        auto &then_scope = _current_module->nodes.emplace_back<ScopeNode>();

        for (const NodeReference &drop : case_drops) {
            then_scope.children.push_back(drop);
        }

        out.push_back(make_ref(branch_when_case(root, ct, entry.discriminant, &then_scope, at)));
    }
}

void OwnershipPass::emit_property_drops(
    VarDeclNode *root,
    std::vector<std::string> &path,
    const ComplexType *ct,
    std::vector<NodeReference> &out
)
{
    // a struct that contains an owner is itself an owner, and nothing had to be declared for it
    // inlined here rather than emitted as a synthesized destructor because whether a property needs
    // destroying is not answerable in the parser, where such a declaration would have to be built:
    // a generic property type is still open there
    for (size_t i = ct->property_count(); i > 0; i--) {
        const ComplexType::Property &prop = ct->get_property(i - 1);

        if (!needs_destruction(prop.type)) {
            continue;
        }

        path.push_back(prop.name);
        emit_drop(root, path, prop.type, out);
        path.pop_back();
    }
}

void OwnershipPass::emit_remaining_drops(
    VarDeclNode *root,
    std::vector<std::string> &path,
    const ValueType &type,
    std::vector<NodeReference> &out,
    const MovedPlace *moved
)
{
    if (_state.is_gone(root, path)) {
        return;
    }

    if (!_state.has_hole(root, path)) {
        if (needs_destruction(type)) {
            if (moved != nullptr) {
                std::vector<std::string> inside(path.begin() + static_cast<std::ptrdiff_t>(moved->depth), path.end());
                emit_drop(moved->decl, inside, type, out);
            }
            else {
                emit_drop(root, path, type, out);
            }
        }

        return;
    }

    if (!type.has_complex_type()) {
        return;
    }

    const ComplexType *ct = type.get_complex_type();

    for (size_t i = ct->property_count(); i > 0; i--) {
        const ComplexType::Property &prop = ct->get_property(i - 1);

        path.push_back(prop.name);
        emit_remaining_drops(root, path, prop.type, out, moved);
        path.pop_back();
    }
}

FunctionDeclNode &OwnershipPass::begin_synthesized_decl(const std::string &name, const TokenReference &site)
{
    // concrete by construction: everything this pass synthesizes is built per instantiated type rather
    // than per template, so there is nothing left for the monomorphizer to bind - which is the default
    // `inherited_type_param_count` of 0, left as declared
    auto &decl = _current_module->nodes.emplace_back<FunctionDeclNode>(
        virtual_token(name, Token::Type::t_identifier, site)
    );

    // nobody wrote it, so no module owns its symbol - see AST::function_emission_kind. Set here rather
    // than at each of the two callers, because "this pass built it" is exactly what this function means
    decl.is_implicitly_generated = true;

    // the type's home, swapped in by TypeHomeScope before this runs. file_of reads this rather
    // than walking a map of every declaration
    decl.declared_in.module = _current_module;
    decl.declared_in.file = _current_file;

    decl.body = &_current_module->nodes.emplace_back<ScopeNode>();

    return decl;
}

VarDeclNode &OwnershipPass::add_borrow_parameter(
    FunctionDeclNode &decl,
    const std::string &name,
    const ValueType &borrowed,
    const TokenReference &site
)
{
    auto &param_type = _current_module->nodes.emplace_back<TypeNode>(
        ValueType::make_pointer(borrowed, /*nullable=*/false)
    );

    auto &param = _current_module->nodes.emplace_back<VarDeclNode>(
        virtual_token(name, Token::Type::t_varname, site),
        &param_type
    );

    decl.args.push_back(&param);

    return param;
}

void OwnershipPass::publish_synthesized_decl(FunctionDeclNode &decl)
{
    // the file the declaration was *built into*, which for a deinit is the one that declares its type
    // rather than the one whose walk asked. carried here rather than resolved at the drain, which by then
    // has only the round to go on
    _pending_declarations.push_back(PendingDecl{ &decl, _current_file });
    _changed = true;
}

FunctionDeclNode *OwnershipPass::ensure_deinit(const ValueType &type, std::optional<TokenReference> at)
{
    ComplexType *ct = type.get_complex_type();

    if (ct == nullptr) {
        return nullptr;
    }

    if (ct->deinit() != nullptr) {
        return ct->deinit();
    }

    // a value that owns nothing owes no teardown at all: for a class that means its release is a
    // decrement and a free, and codegen skips the call when there is no deinit to make
    if (!needs_deinit(ct)) {
        return nullptr;
    }

    // **a template has no layout to tear down.** its property types still mention its parameters, so
    // needs_destruction cannot answer for them, and set_deinit would make that non-answer final - there
    // is no template_or_self redirect on the slot, deliberately, because every instance needs its own
    if (ct->is_generic() && !ct->is_instantiated()) {
        return nullptr;
    }

    // the self-application `Foo<T>` is interned as an instantiation so a template body's `$this` has a
    // type, but its arguments are still the parameters. a `$deinit` synthesized for it would look
    // concrete to TypeChecker - empty type_parameters, a real body - while `$this` still names T
    if (contains_type_param(type)) {
        return nullptr;
    }

    // **an instantiation whose properties are not filled in yet is not answerable either**, and the same
    // permanence applies: an application of a generic can be interned during the declaration pass, before
    // the template's own body has been walked, and is refilled later. answering in that window would
    // build a body that drops nothing and make it the final answer, so wait for the round in which the
    // layout agrees with its template. AST::body_is_concrete refuses to walk a body that would ask
    if (ct->is_instantiated() && ct->property_count() != ct->template_or_self()->property_count()) {
        return nullptr;
    }

    // **the destructor is the whole teardown, so it *is* the deinit** - nothing to synthesize, and the
    // drop site calls what the author wrote. `mem::buffer<T>` is the live example, and every array, string
    // and map holds one, so this is the difference between one call at a teardown and three.
    //
    // a struct only, and the reason is which end reads the answer. a struct's teardown is reached through
    // a call site the monomorphizer rewires, so naming the *template's* destructor here is ordinary - it
    // is what emit_destructor_call has always done. a class's is reached from codegen, through the slot,
    // which needs a concrete symbol: filling it with what find_destructor answers for an instantiation
    // would hand the release thunk a declaration that has no symbol at all
    if (!ct->is_class_kind() && !properties_need_destruction(ct)) {
        return find_destructor(ct);
    }

    // **where the declaration is written: at the type, not at the drop that asked for it.** a deinit is
    // shared by every teardown of the type, so the first one to need it is the worst possible author -
    // the body's DISubprogram would take its file from the owner type and its line from a virtual token
    // in another file, and the body's own call nodes would land in whichever module's walk got there
    // first, which build_function_maps' arena sweep turns into a different function order in that
    // module's object. absent only for a compiler-minted anonymous layout, which is a closure
    // environment and therefore a class, and for those the walking file is the honest answer
    const TypeHomeScope home(*this, ct);

    std::optional<TokenReference> site = at;

    // the type's own name token, which a placed home always carries. emplace rather than assign: a
    // TokenReference holds its collection by reference and so has no copy assignment
    if (home.home() != nullptr) {
        site.emplace(home.home()->decl->name_token.value());
    }

    // nowhere to write it and nobody asking from a real line - which is only synthesize_pending_class_deinits
    // sweeping an anonymous layout, and for those the demand-driven ask carries the drop's own token
    if (!site.has_value()) {
        return nullptr;
    }

    return build_deinit(*ct, site.value());
}

OwnershipPass::TypeHomeScope::TypeHomeScope(OwnershipPass &pass, const ComplexType *ct)
    : _pass(pass), _previous_module(pass._current_module), _previous_file(pass._current_file)
{
    const ComplexType *home_ct = ct->template_or_self();

    // an interned T? has no declaration of its own. the payload's home is where a
    // copy of it has to be written, or `array<Name?>` synthesizes into stdlib
    if (ct->is_optional && ct->property_count() > k_optional_value_index) {
        const ValueType &payload = ct->get_property_type(k_optional_value_index);

        if (payload.has_complex_type()) {
            home_ct = payload.get_complex_type()->template_or_self();
        }
    }

    const auto found = pass._type_module.find(home_ct);

    // **a home is only a home if it can position a body**, which is the declaration and its name token
    // together. absent for a compiler-minted anonymous layout - a closure environment, and therefore a
    // class - and for those the walking file is the honest answer, so nothing is swapped at all
    if (found == pass._type_module.end() || found->second.module == nullptr
        || found->second.decl == nullptr || !found->second.decl->name_token.has_value()) {
        return;
    }

    // the file the type was declared in, so the body's file and its line agree. only when nothing
    // could place the declaration does the module's first file stand in
    File *home_file = found->second.file != nullptr
        ? found->second.file
        : found->second.module->files().first();

    // a module with no file, or one whose root the body pass never built. nothing can be published
    // into it, so the asking site stays the answer and `home()` keeps saying so
    if (home_file == nullptr || home_file->root == nullptr) {
        return;
    }

    _home = &found->second;
    _pass._current_module = found->second.module;
    _pass._current_file = home_file;
}

OwnershipPass::TypeHomeScope::~TypeHomeScope()
{
    _pass._current_module = _previous_module;
    _pass._current_file = _previous_file;
}

OwnershipPass::BodyMutationScope::BodyMutationScope(OwnershipPass &pass, FunctionDeclNode &decl)
    : _pass(pass), _previous(pass._current_function)
{
    _pass._current_function = &decl;
}

OwnershipPass::BodyMutationScope::~BodyMutationScope()
{
    _pass._current_function = _previous;
}

void OwnershipPass::ensure_static_init(StaticPropertyExprNode &node)
{
    ComplexType *ct = node.owner.get_complex_type();

    if (ct == nullptr || node.decl == nullptr) {
        return;
    }

    const auto key = std::make_pair(static_cast<const ComplexType *>(ct), node.index);

    if (auto it = _static_inits.find(key); it != _static_inits.end()) {
        node.init = it->second.init;
        node.deinit = it->second.deinit;
        return;
    }

    // **a template's static has no storage of its own**, on exactly ensure_deinit's terms: its declared
    // type still mentions the owner's parameters, so neither the layout nor the teardown is answerable -
    // and answering here would make that non-answer permanent. an instantiation is what gets a body
    if (ct->is_generic() && !ct->is_instantiated()) {
        return;
    }

    // the self-application, for ensure_deinit's reason: `Foo<T>::$count` is not storage
    if (contains_type_param(node.owner)) {
        return;
    }

    // the access's type, substituted through the owner. parse and clone already filled
    // `resolved`; this is the same identity, so a missed fill cannot lower `T`
    ValueType stored = static_property_stored_type(node.owner, node.decl, _collector.type_registry);

    // written at the type rather than at the access that asked - see TypeHomeScope for why that is a
    // soundness rule and not a tidiness one. the property's own `$name` positions the body either way,
    // so unlike a deinit there is nothing here that a missing home would leave unanswered
    const TypeHomeScope home(*this, ct);
    const TokenReference &site = node.decl->token_varname;

    StaticInit built;
    AssignNode *seat = nullptr;

    // the initializer, if one was written. a static with none is simply zero - the global is
    // zero-initialized, except a type with no zero value, refused here
    if (node.decl->init_expr == nullptr) {
        if (auto refusal = extern_interface_zero_refusal(stored)) {
            _collector.collect_issue<Issue::GenericError>(code_ref_for(site), *refusal);
        }
        else if (auto refusal = zero_value_refusal(stored)) {
            _collector.collect_issue<Issue::NoValueToStartWith>(
                code_ref_for(site),
                fmt::format(
                    "'{}' needs an initializer: a '{}' has no value to start with, as {}.",
                    node.decl->name_full(), stored.get_type_desciption(), *refusal
                )
            );
        }
    }

    if (node.decl->init_expr != nullptr) {
        // **the index is part of the name**, or two statics on one type mangle to one symbol -
        // a member's mangled name is its owner, its name and its parameter types, and these take
        // no parameters at all. `$` is the compiler's own namespace, as it is for `$deinit`
        auto &decl = begin_synthesized_decl(
            fmt::format("$static_init{}", node.index),
            site
        );
        const BodyMutationScope mutating(*this, decl);

        // the owner is set so AST::enclosing_type_of answers for this body, which is what lets a
        // `private` static be seated by its own type's initializer. declared_in was stamped
        // above, so file_of places this body in the type's file
        decl.owner_type = ct;
        decl.return_type = &_current_module->nodes.emplace_back<TypeNode>(ValueType::make_void());

        // **`Type::$x = <the initializer>;`, and that one statement is the whole design.** it is an
        // ordinary assignment into an ordinary place, so OwnershipPass's own walk of this body inserts
        // whatever copy, retain or drop the initializer's shape calls for, with no rule here about any
        // of it. `is_initialization` because the global is fresh, zero-filled storage: there is no
        // previous value owed an ending
        auto &target = _current_module->nodes.emplace_back<StaticPropertyExprNode>(
            node.token_name,
            node.owner,
            node.decl,
            node.index
        );
        target.resolved = stored;
        target.seats = true;

        // **an instantiation clones the initializer; a plain type moves it.**
        //
        // the declaration lives on the *template*, so `Box<int32>` and `Box<bool>` reach one
        // `init_expr` between them - and moving it means the first instantiation to be touched steals
        // it and every later one is seated with nothing at all. that is silent: the storage is
        // zero-initialized, so it reads as a plausible value rather than as a missing one
        //
        // a non-generic owner has exactly one instantiation of itself, so moving is right there - and
        // it is what keeps the written expression out of AST::RecursiveVisitor's reach, which would
        // otherwise walk it again through visit_type_decl, in a context with no enclosing function
        ExprNode *initializer = node.decl->init_expr;

        if (ct->is_instantiated()) {
            TypeSubstitution subst = TypeSubstitution::positional(
                ct->template_or_self()->type_parameters,
                ct->instantiation_args
            );

            CloneContext cc(_current_module->nodes, subst, _collector.type_registry);
            initializer = static_cast<ExprNode *>(node.decl->init_expr->clone(cc));

            // the file root may be the scope being walked, which is rebuilt, so they go in with the drain
            auto &closures = _current_module->nodes.emplace_back<ScopeNode>();
            publish_cloned_closures(*initializer, &closures, &decl, ct->instantiation_args);

            for (const NodeReference &closure : closures.children) {
                publish_synthesized_decl(*closure.get_ptr<FunctionDeclNode>());
            }
        }

        auto &assign = _current_module->nodes.emplace_back<AssignNode>(
            &target,
            initializer,
            site
        );

        assign.is_initialization = true;
        seat = &assign;

        decl.body->children.push_back(AST::make_ref(assign));

        publish_synthesized_decl(decl);
        built.init = &decl;

        // the template's copy stays where it is for the next instantiation to clone; a plain type's
        // is now owned by the body above, and leaving it on the declaration as well would put one
        // subtree in the tree twice
        if (!ct->is_instantiated()) {
            node.decl->init_expr = nullptr;
        }
    }

    // **the teardown, for a static whose type owes one** - the same drop every other owning value
    // gets, over a place that happens to be a global rather than a slot. emit_drop_of_place is what
    // makes that sentence true: a class static gets its release, a struct static gets its deinit call,
    // and a `weak` static gets its weak release, with no arm here about any of them
    //
    // **when** it runs is this subsystem's own answer, and the one thing a local does not need:
    // Compiler::LLVM::StaticStorageCodegen pushes this function onto an intrusive chain as the value
    // is seated, and `main`'s epilogue walks it - LIFO, so reverse of initialization
    if (needs_destruction(stored)) {
        auto &decl = begin_synthesized_decl(
            fmt::format("$static_deinit{}", node.index),
            site
        );
        const BodyMutationScope mutating(*this, decl);

        decl.owner_type = ct;
        decl.return_type = &_current_module->nodes.emplace_back<TypeNode>(ValueType::make_void());

        auto &place = _current_module->nodes.emplace_back<StaticPropertyExprNode>(
            node.token_name,
            node.owner,
            node.decl,
            node.index
        );
        place.resolved = stored;

        place.init = built.init;

        std::vector<NodeReference> drops;
        emit_drop_of_place(&place, stored, site, drops);

        for (auto &drop : drops) {
            decl.body->children.push_back(drop);
        }

        publish_synthesized_decl(decl);
        built.deinit = &decl;

        // what a function the initializer calls wrote into the static ends as any old value does
        if (seat != nullptr && !static_stops_in_flight(stored)) {
            seat->ends_what_was_written = &decl;
        }
    }

    _static_inits[key] = built;

    node.init = built.init;
    node.deinit = built.deinit;
}

FunctionDeclNode *OwnershipPass::build_deinit(ComplexType &type, const TokenReference &site)
{
    ComplexType *ct = &type;

    // **`$deinit`, not `deinit`.** the name reaches AST::mangle_function_name through func_name(), and a
    // member's mangled name is its owner segment, its name and its parameter types - so a user's
    // `function deinit()` on this very type mangled to the same symbol and TypeLowering threw "this is a
    // name mangling defect, not a source error" at a program that had done nothing wrong. what makes
    // `destructor` safe there is that it is a keyword token nobody can spell as a name, and `deinit` never
    // was one; `$` is the compiler's own namespace for exactly this - `$this`, `$__it`, `$__env`, `$__temp1`
    auto &decl = begin_synthesized_decl("$deinit", site);
    const BodyMutationScope mutating(*this, decl);

    // **a hint, because a teardown is a call at every scope exit.** the body is one or two calls with no
    // branches, so what an optimized build wants is the sequence a drop site would hold inline - and
    // AST::function_emission_kind already answers t_odr_shared for anything this pass builds, so the
    // definition is in the same module as every call to it and the inliner needs no whole-program merge.
    // spelled here rather than in begin_synthesized_decl: a copy constructor is a call the *program* makes
    decl.is_inline = true;

    // a member of the type, which is what gives the mangled name its owner segment - mangled_token()
    // already carries the namespace and, for an instantiation, the type arguments. the namespace is
    // deliberately left null: the owner segment already qualifies it, and ComplexType holds its
    // namespace as a const pointer
    //
    // **it is also the whole of the fix for a private owning property.** the member accesses this body
    // holds are the ones a drop would otherwise mint in whatever scope held the value, where
    // AST::enclosing_type_of has no type to answer with and `private` would refuse the compiler's
    // own teardown. an owner here answers it, and AST::can_reach_private_member needs no arm for a
    // synthesized body
    decl.owner_type = ct;
    decl.member_kind = MemberKind::t_method;

    decl.return_type = &_current_module->nodes.emplace_back<TypeNode>(ValueType::make_void());

    // a borrow keeps nothing alive, which is exactly right for a function that runs when nothing is
    // keeping it alive any more: a by-value class parameter would be released at the end of this very
    // body - the release that got us here, recursing forever
    //
    // **the type's own, not the use that was dropped.** the two differ whenever the drop that asked for
    // this deinit was over a *use* carrying a per-level flag - a `Foo?` local, a `const Foo` property -
    // and this declaration belongs to the type, not to whichever use happened to be dropped first.
    // building `$this` as `Foo?&` made it fail to match the destructor's own `Foo&` receiver, and the
    // shape of the failure is why it is worth spelling: nothing here is wrong, one coercion far away
    // simply has no rule, and reverse-declaration drop order decided which use reached this line first
    auto &this_decl = add_borrow_parameter(decl, "$this", ValueType::make_complex(ct), site);

    ScopeNode &body = *decl.body;

    // published *before* the body is built, not after. building it drops every owning property, and a
    // property asks for its own type's deinit - so `class Node { Node $next; }` would ask for its own,
    // find none, and recurse forever. the same reason TypeRegistry interns an instantiation before
    // substituting its properties
    ct->set_deinit(&decl);

    // the whole teardown, and the only place either half is emitted: the type's own destructor first,
    // then each owning property in reverse declaration order. a destructor is written to release what the
    // value itself owns and may well read a field while doing so
    std::vector<NodeReference> statements;
    std::vector<std::string> path;

    emit_destructor_call(&this_decl, path, ct, statements);

    // **an enum drops the payload of the case it is holding, and no other**, which is the one thing its
    // teardown does that a struct's does not - the enum-shaped reading of the line the tagged optional
    // owns below.
    //
    // a different walk rather than emit_property_drops plus a wrapper, because the grouping *is* the
    // difference: a struct's properties are all live together and are dropped in one reverse pass, an
    // enum's are live one case at a time and are dropped in one guarded group each. the destructor call
    // above stays unguarded either way - it is the whole value's teardown, whatever case that value is
    if (ct->is_enum_kind()) {
        emit_enum_case_drops(&this_decl, ct, statements, site);
    }
    else {
        emit_property_drops(&this_decl, path, ct, statements);
    }

    // **a tagged optional destroys its payload only when it has one**, which is the one thing its teardown
    // does that a struct's does not - and the only reason the pair is a layout at all is that it is
    // expressible here, once per type, instead of at every drop site.
    //
    // the work itself needs no arm: `__has` is a `bool` so emit_property_drops skips it, `__value` drops
    // through the ordinary recursion, and the anonymous layout has no destructor for emit_destructor_call
    // to find. so this collects what a struct would and *wraps* it, which is also why a payload that owns
    // nothing reaches no new code at all - there is nothing to wrap
    if (ct->is_optional && !statements.empty()) {
        auto &then_scope = _current_module->nodes.emplace_back<ScopeNode>();

        for (const auto &statement : statements) {
            then_scope.children.push_back(statement);
        }

        statements.clear();
        statements.push_back(make_ref(branch_when_present(&this_decl, &then_scope, this_decl.token_varname)));
    }

    for (const auto &statement : statements) {
        body.children.push_back(statement);
    }

    publish_synthesized_decl(decl);

    return &decl;
}

FunctionDeclNode *OwnershipPass::ensure_copy_constructor(const ValueType &type, const TokenReference &site)
{
    // the single gate, and it is both halves of the question: whether there is a body to write at all,
    // and the idempotency that builds this once per type, at the first copy that needs it - a published
    // copy constructor classifies as t_constructor, so the second ask declines and the caller reads the
    // slot the first one filled
    //
    // the caller's switch reaches this from the t_synthesizable arm only, so nothing it would decline
    // arrives - it is a precondition restated, kept because a body built around an assumption held in
    // another file is how the ladder below came to be walked twice
    if (!copy_is_synthesizable(type)) {
        return copy_constructor_for(type);
    }

    ComplexType *ct = type.get_complex_type();

    // **where the declaration is written: at the type, not at the copy that asked for it.**
    // the same TypeHomeScope ensure_deinit and a static's initializer take, and the header
    // already names a copy constructor as owing it. without this, `array<Item> $b = $a`
    // synthesizes Item's field-wise copy into stdlib, TypeChecker walks it from there, and
    // an `internal` field is InaccessibleDeclaration pointing at array.eco
    const TypeHomeScope home(*this, ct);

    std::optional<TokenReference> at = site;

    if (home.home() != nullptr) {
        at.emplace(home.home()->decl->name_token.value());
    }

    // the type's own, stripped of whatever per-level flags the *use* that asked for this copy carried -
    // `const Foo`, `Foo?`. build_deinit above has the same rule and the note there says why: a
    // declaration synthesized for a type belongs to the type, and the first use to reach it is decided
    // by walk order rather than by anything meaningful
    const ValueType own_type = ValueType::make_complex(ct);

    // named after the struct, like every constructor - the *template's* name for an instantiation,
    // since `Box<int32>` is what the layout is called and `Box` is what a constructor of it is
    auto &decl = begin_synthesized_decl(ct->template_or_self()->name.value_or(""), at.value());
    const BodyMutationScope mutating(*this, decl);

    // a constructor, and so deliberately **not** a member: owner_type is what implicit_arg_count()
    // keys on, and args[0] here is the `$other` the caller writes rather than a receiver
    //
    // so unlike the deinit above, the mangled name gets no owner segment - and needs none. the sole
    // parameter is typed `Foo&`, and ValueType::get_mangled_name reaches ComplexType::mangled_token
    // through it, which carries both the namespace path and, for an instantiation, the type
    // arguments. `a::Pair` and `b::Pair` cannot collide, and neither can `Box<int32>` and
    // `Box<float64>`. the namespace is left null for the same reason it is on the deinit: ComplexType
    // holds its own as a const pointer, and nothing reads this one - the declaration is never in an
    // overload set to be found by name
    decl.member_kind = MemberKind::t_constructor;

    auto &self_type = _current_module->nodes.emplace_back<TypeNode>(own_type);
    decl.return_type = &self_type;

    // the borrow AST::is_copy_constructor recognises, which is also what makes the call
    // emit_resolved_member_call builds fit without a cast - that lookup drops const on both sides, so
    // `const Foo&` answers it exactly as `Foo&` would
    //
    // **const wherever the properties allow it**, which is AST::copy_source_may_be_const's whole job and
    // deliberately not a decision taken here: this body only reads `$other`, but the per-property copies
    // it delegates to may not, and a hand-written `constructor(Point& $other)` is the author reserving
    // that right. asking makes the two agree instead of making this one optimistic.
    //
    // it matters because a `const` parameter is what lets a copy be taken out of a const *place* -
    // `$other[$i]` inside stdlib/core/array.eco's `constructor(const array<T>& $other)`, which is how an
    // owning array copies its elements at all. with a mutable parameter AST::borrow_preserves_const
    // refuses that argument, and the whole family of copies out of a const value is unspellable
    const ValueType source_type =
        copy_source_may_be_const(own_type) ? ValueType::make_const(own_type) : own_type;

    auto &other_decl = add_borrow_parameter(decl, "$other", source_type, at.value());

    ScopeNode &body = *decl.body;

    // published *before* the body is built, the same rule build_deinit follows. the body is
    // walked on a later round rather than here, so nothing recurses through this call - but the
    // invariant is worth keeping unconditional, and it is what stops the `return $this` below from
    // ever being read as a copy of a type whose copy is still being decided
    ct->set_copy_constructor(&decl);

    // `Foo $this;` - a body-local of value type, built by the same owner a written constructor's is
    // (AST::declare_constructor_this), and appended before the field writes below for the reason that
    // owner states: a class carries its heap allocation in this declaration's initializer, and an
    // initializer runs where it was written
    //
    // that a class cannot reach here today - classify_copy answers the retain a step earlier, so no
    // reference kind is ever synthesizable - is deliberately *not* what this relies on. that guard lives
    // in another file, and a body built around an assumption held somewhere else is exactly how this
    // line came to write through a handle that was never allocated
    auto &this_decl = declare_constructor_this(*_current_module, self_type, at.value());
    this_decl.declaring_function = _current_function;
    body.add_vardecl(this_decl);

    // **a tagged optional copies its payload only when it has one.** the tag is copied either way, and the
    // payload's copy - which for an owning payload is a call to *its* copy constructor - is guarded by the
    // tag, or an absent optional would copy-construct out of storage nothing ever wrote. that reads as a
    // crash inside a library's copy constructor, with the absence nowhere in sight.
    //
    // the same shape build_deinit's optional arm has, and for the same reason: the branch belongs in the
    // one body the type owns rather than at each of the sites that copy one
    ScopeNode *present = nullptr;

    if (ct->is_optional) {
        present = &_current_module->nodes.emplace_back<ScopeNode>();
    }

    // **an enum copies the payload of the case `$other` is holding, and no other** - the optional's rule
    // read one case wider, and needed for its reason exactly: a case that is not live is storage nothing
    // ever wrote, so copy-constructing out of it is a crash inside a library's copy constructor with the
    // case nowhere in sight.
    //
    // a per-property lookup rather than a test inside the loop, so the write loop below stays one pass
    // over the layout in layout order - which is what keeps `__tag`'s write ahead of every payload's and
    // makes the body read in the order it runs
    std::vector<ScopeNode *> case_scope_of_property(ct->property_count(), nullptr);
    std::vector<std::pair<const ComplexType::EnumCase *, ScopeNode *>> case_scopes;

    if (ct->is_enum_kind()) {
        for (const ComplexType::EnumCase &entry : ct->enum_cases()) {
            // a case with no payload has nothing to guard, so it gets no branch at all - the property
            // that says which case it is has already been copied unconditionally
            if (!entry.has_payload()) {
                continue;
            }

            auto &scope = _current_module->nodes.emplace_back<ScopeNode>();
            case_scopes.emplace_back(&entry, &scope);

            for (size_t i = 0; i < entry.payload_field_count; i++) {
                case_scope_of_property[entry.first_payload_property + i] = &scope;
            }
        }
    }

    for (size_t i = 0; i < ct->property_count(); i++) {
        const ComplexType::Property &prop = ct->get_property(i);

        // one place per use rather than one shared `$this` read, the rule make_place spells out: no
        // node may sit in the tree twice
        std::vector<std::string> path{prop.name};

        ExprNode *target = make_place(&this_decl, path);
        ExprNode *source = make_place(&other_decl, path);

        // every write of this property belongs here, or it reads storage another case or nobody wrote
        ScopeNode *guarded = present != nullptr && i == k_optional_value_index
            ? present
            : case_scope_of_property[i];
        ScopeNode &into = guarded != nullptr ? *guarded : body;

        if (prop.type.is_inline_array() && classify_copy(prop.type) == CopyKind::t_elements) {
            emit_inline_array_copies(target, source, prop.type, at.value(), into);
            continue;
        }

        // a pointer property is *bound* here, not written through: the slot has never been seated,
        // so a plain assignment would write through uninitialized memory. `$this->prop:$ = $other->prop`,
        // the same re-seating form the synthesized field-wise constructor spells
        if (prop.type.is_pointer()) {
            target = &_current_module->nodes.emplace_back<PointerValueNode>(
                target,
                virtual_token(prop.name, Token::Type::t_identifier, at.value())
            );
        }

        auto &assign = _current_module->nodes.emplace_back<AssignNode>(
            target,
            source,
            virtual_token(prop.name, Token::Type::t_identifier, at.value())
        );

        // fresh storage, so no teardown is owed and a `const` property gets its one legitimate write
        assign.is_initialization = true;

        // and deliberately *not* hands_over_value: `$other` is a borrow this constructor does not own,
        // so its fields are copied - which is the whole point - rather than moved out of it
        into.children.push_back(make_ref(assign));
    }

    // the guard, appended after the tag's own write so the two read in the order they run. the same
    // branch build_deinit's optional arm makes, and the tag is read off `$other` because it is `$other`'s
    // payload the write inside reads
    if (present != nullptr) {
        body.children.push_back(make_ref(branch_when_present(&other_decl, present, at.value())));
    }

    // and the enum's, one per case that has a payload, for the same reason and read off `$other` for
    // the same one: it is `$other`'s payload each branch copies. a heap case plants the cell
    // first, so the field writes GEP a live overlay rather than allocating from property_place
    FunctionDeclNode *alloc_callee = nullptr;

    for (const auto &[entry, scope] : case_scopes) {
        if (enum_payload_is_heap(*entry)) {
            if (alloc_callee == nullptr) {
                auto &alloc = begin_synthesized_decl("$enum_indirect_alloc", at.value());
                alloc.builtin = "enum_indirect_alloc";
                alloc.member_kind = MemberKind::t_method;
                alloc.owner_type = ct;
                alloc.return_type = &_current_module->nodes.emplace_back<TypeNode>(
                    ValueType::make_void()
                );
                add_borrow_parameter(alloc, "$this", ValueType::make_complex(ct), at.value());
                alloc_callee = &alloc;
            }

            scope->children.insert(
                scope->children.begin(),
                make_ref(emit_resolved_member_call(
                    alloc_callee,
                    at.value(),
                    make_place(&this_decl, {})
                ))
            );
        }

        body.children.push_back(
            make_ref(branch_when_case(&other_decl, ct, entry->discriminant, scope, at.value()))
        );
    }

    close_constructor_body(*_current_module, decl, this_decl);

    // a synthesized copy does not run `init`; a written copy constructor still does
    publish_synthesized_decl(decl);

    return &decl;
}

FunctionDeclNode *OwnershipPass::ensure_inline_array_copy(
    const ValueType &type,
    const TokenReference &site
)
{
    // the value produced is a fresh T[N], never a const one. a const source is the parameter's
    // question, answered below through copy_source_may_be_const the way a synthesized copy
    // constructor answers it
    const ValueType own_type = ValueType::make_mutable(type);

    if (auto found = _inline_array_copies.find(own_type); found != _inline_array_copies.end()) {
        return found->second;
    }

    // the caller's switch reaches this from the t_elements arm only. restated because a body
    // built around an assumption held in another file is how the copy ladder came to be walked
    // twice
    if (classify_copy(own_type) != CopyKind::t_elements) {
        return nullptr;
    }

    auto &decl = begin_synthesized_decl("$copy_inline_array", site);
    decl.is_inline_array_copy = true;
    const BodyMutationScope mutating(*this, decl);

    auto &return_type = _current_module->nodes.emplace_back<TypeNode>(own_type);
    decl.return_type = &return_type;

    const ValueType source_type =
        copy_source_may_be_const(own_type) ? ValueType::make_const(own_type) : own_type;

    auto &other_decl = add_borrow_parameter(decl, "$other", source_type, site);

    ScopeNode &body = *decl.body;

    auto &dst_type = _current_module->nodes.emplace_back<TypeNode>(own_type);
    auto &dst_decl = _current_module->nodes.emplace_back<VarDeclNode>(
        virtual_token("$dst", Token::Type::t_varname, site),
        &dst_type
    );
    body.add_vardecl(dst_decl);

    emit_inline_array_copies(
        &local_place(*_current_module, dst_decl),
        &local_place(*_current_module, other_decl),
        own_type,
        site,
        body
    );

    auto &ret = _current_module->nodes.emplace_back<ReturnNode>(
        &local_place(*_current_module, dst_decl)
    );
    body.children.push_back(make_ref(ret));

    _inline_array_copies[own_type] = &decl;
    publish_synthesized_decl(decl);

    return &decl;
}

ExprNode *OwnershipPass::member_place(ExprNode *base, const std::string &name, const TokenReference &at)
{
    return &_current_module->nodes.emplace_back<MemberAccessNode>(
        make_ref(base),
        virtual_token(name, Token::Type::t_identifier, at)
    );
}

ExprNode *OwnershipPass::make_place(VarDeclNode *root, const std::vector<std::string> &path)
{
    ExprNode *place = &AST::local_place(*_current_module, *root);

    for (const auto &name : path) {
        place = member_place(place, name, root->token_varname);
    }

    return place;
}

};
