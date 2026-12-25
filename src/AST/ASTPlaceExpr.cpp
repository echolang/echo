#include "AST/ASTPlaceExpr.h"

#include "AST/ASTArgumentFit.h"
#include "AST/ASTBuiltin.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTValueType.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/TypeCastNode.h"
#include "AST/VarRefNode.h"

#include <algorithm>
#include <cassert>
#include <fmt/core.h>
#include <unordered_set>

namespace AST
{

bool value_is_an_address(const ExprNode &expr)
{
    if (expr.get_node_type() != NodeType::n_expr_match) {
        return false;
    }

    // **asked of the node, because the answer is in the arms rather than in the tag.** an undecided match
    // answers false, which is the honest reading while the fixpoint is still running: the arms have not
    // agreed yet, and this is asked from inside that fixpoint
    return static_cast<const MatchExprNode &>(expr).yields_a_place;
}

namespace
{

ExprNode *member_base(ExprNode *expr)
{
    return static_cast<MemberAccessNode *>(expr)->base_expr();
}

// the last node of a place that only re-addresses existing storage: a variable, a static
// property, or a `?->` marker. null when the expression names no lasting storage at all -
// a call result, a field of one (`Box()->n`)
ExprNode *place_anchor(ExprNode *expr, ExprNode **leaf = nullptr)
{
    while (expr != nullptr) {
        switch (expr->get_node_type()) {
            case NodeType::n_varref:
            case NodeType::n_expr_static_property:
            // the unwrapped base of a `?->`: a place, and the leaf `chain_base_of` asks for.
            // place_root_of still answers null (not a frame local); place_outlives_statement
            // answers no (the continuation's temp)
            case NodeType::n_expr_chain_base:
                return expr;

            case NodeType::n_expr_addrof:
                expr = static_cast<AddrOfExprNode *>(expr)->operand;
                break;

            // a transfer of the same place. the spine has to follow it or `mv $x` at a
            // borrow dest looks like it names no storage
            case NodeType::n_expr_move:
                expr = static_cast<MoveExprNode *>(expr)->operand;
                break;

            case NodeType::n_expr_retain:
                expr = static_cast<RetainExprNode *>(expr)->operand;
                break;

            case NodeType::n_type_cast:
            {
                auto *cast = static_cast<TypeCastNode *>(expr);

                if (!cast->is_implcit) {
                    return nullptr;
                }

                expr = cast->expr;
                break;
            }

            case NodeType::n_expr_deref:
                expr = static_cast<DerefExprNode *>(expr)->operand;
                break;

            case NodeType::n_expr_peel:
                expr = static_cast<PointerValueNode *>(expr)->operand;
                break;

            case NodeType::n_expr_index:
            {
                auto *index = static_cast<IndexExprNode *>(expr);

                // after the rewrite the container lives as the operator [] receiver, not
                // `base` (that edge is cleared so PointerAdjuster cannot rewrite it twice).
                // the spine has to follow it or every `$a[0]` looks like a call result:
                // place_outlives_statement goes false and a T& of a local element is
                // TemporaryMember; place_root_of goes null and `return $a[0]` of a by-value
                // array skips the dangling-return gate
                if (index->element_call != nullptr && !index->element_call->arguments.empty()) {
                    expr = index->element_call->arguments[0];
                    break;
                }

                expr = index->base;
                break;
            }

            case NodeType::n_member_access:
                expr = member_base(expr);
                break;

            default:
                if (leaf != nullptr) {
                    *leaf = expr;
                }

                return nullptr;
        }
    }

    return nullptr;
}

}

bool place_is_in_a_temporary(ExprNode *expr)
{
    ExprNode *leaf = nullptr;

    if (place_anchor(expr, &leaf) != nullptr || leaf == nullptr) {
        return false;
    }

    if (leaf->get_node_type() != NodeType::n_expr_call || !leaf->result_type().is_pointer()) {
        return !leaf->result_type().is_pointer();
    }

    const auto &arguments = static_cast<FunctionCallExprNode *>(leaf)->arguments;

    return std::any_of(arguments.begin(), arguments.end(), [](ExprNode *argument) {
        return argument != nullptr && argument->result_type().is_pointer() && place_is_in_a_temporary(argument);
    });
}

bool is_unaccounted_storage(const ExprNode &expr)
{
    const ExprNode *cur = strip_implicit_casts(&expr);

    while (cur != nullptr && cur->get_node_type() == NodeType::n_member_access) {
        cur = strip_implicit_casts(member_base(const_cast<ExprNode *>(cur)));
    }

    if (cur == nullptr) {
        return false;
    }

    if (cur->get_node_type() == NodeType::n_expr_deref) {
        return true;
    }

    if (cur->get_node_type() == NodeType::n_expr_index) {
        return static_cast<const IndexExprNode *>(cur)->indexed_base_type().is_pointer();
    }

    return false;
}

bool is_unaccounted_address(const ExprNode &address)
{
    const ExprNode *cur = strip_implicit_casts(&address);

    if (cur == nullptr) {
        return false;
    }

    // **an allow-list: the address of storage reached through a pointer, and nothing else.**
    // a call returning `T&` (`$arr->at(0)`) is a slot its owner still counts. emptying one goes through
    // the owner's own method (`mem::buffer::take`, `put`)
    if (cur->get_node_type() == NodeType::n_expr_addrof) {
        const ExprNode *operand = static_cast<const AddrOfExprNode *>(cur)->operand;
        return operand != nullptr && is_unaccounted_storage(*operand);
    }

    return false;
}

VarDeclNode *place_root_of(ExprNode *expr)
{
    ExprNode *anchor = place_anchor(expr);

    if (anchor == nullptr || anchor->get_node_type() != NodeType::n_varref) {
        return nullptr;
    }

    auto *var_ref = static_cast<VarRefNode *>(anchor);

    return var_ref->is_var() ? &var_ref->get_var().decl() : nullptr;
}

ExprNode *held_address_in(ExprNode *place, bool written_through)
{
    bool through = written_through;

    while (place != nullptr) {
        place = strip_implicit_casts(place);

        switch (place->get_node_type()) {
            // `&E` over a borrow is the address the borrow holds, not the slot's
            case NodeType::n_expr_addrof: {
                ExprNode *operand = static_cast<AddrOfExprNode *>(place)->operand;
                const ValueType taken = place->result_type();
                through = operand != nullptr && operand->result_type().is_pointer()
                    && !(taken.is_pointer() && taken.pointee().is_pointer());
                place = operand;
                break;
            }

            case NodeType::n_expr_deref:
                place = static_cast<DerefExprNode *>(place)->operand;
                through = true;
                break;

            case NodeType::n_expr_peel:
                place = static_cast<PointerValueNode *>(place)->operand;
                break;

            case NodeType::n_expr_move:
                place = static_cast<MoveExprNode *>(place)->operand;
                break;

            case NodeType::n_expr_retain:
                place = static_cast<RetainExprNode *>(place)->operand;
                break;

            case NodeType::n_member_access: {
                if (through && place->result_type().is_pointer()) {
                    return place;
                }

                place = member_base(place);
                through = place != nullptr && place->result_type().is_pointer();
                break;
            }

            case NodeType::n_expr_index: {
                auto *index = static_cast<IndexExprNode *>(place);
                const bool called = index->element_call != nullptr && !index->element_call->arguments.empty();
                const ValueType element = index->result_type();

                // an element operator answers the element's address, so an element that is one is a level deeper
                if (through && element.is_pointer() && (!called || element.pointee().is_pointer())) {
                    return place;
                }

                place = called ? index->element_call->arguments[0] : index->base;
                through = place != nullptr && place->result_type().is_pointer();
                break;
            }

            default:
                return nullptr;
        }
    }

    return nullptr;
}

VarDeclNode *member_path_of(ExprNode *expr, std::vector<std::string> &path)
{
    std::vector<std::string> names;
    ExprNode *cur = expr;

    while (cur != nullptr) {
        switch (cur->get_node_type()) {
            case NodeType::n_varref:
                path.assign(names.rbegin(), names.rend());
                return place_root_of(cur);

            case NodeType::n_member_access:
                names.push_back(static_cast<MemberAccessNode *>(cur)->get_member_name().value());
                cur = member_base(cur);
                break;

            case NodeType::n_expr_addrof:
                cur = static_cast<AddrOfExprNode *>(cur)->operand;
                break;

            case NodeType::n_expr_deref:
                cur = static_cast<DerefExprNode *>(cur)->operand;
                break;

            case NodeType::n_expr_move:
                cur = static_cast<MoveExprNode *>(cur)->operand;
                break;

            case NodeType::n_expr_retain:
                cur = static_cast<RetainExprNode *>(cur)->operand;
                break;

            case NodeType::n_expr_peel:
                cur = static_cast<PointerValueNode *>(cur)->operand;
                break;

            case NodeType::n_type_cast:
            {
                auto *cast = static_cast<TypeCastNode *>(cur);

                if (!cast->is_implcit) {
                    return nullptr;
                }

                cur = cast->expr;
                break;
            }

            default:
                return nullptr;
        }
    }

    return nullptr;
}

std::string place_spelling(const VarDeclNode *root, const MemberPath &path)
{
    std::string spelling = root->name_full();

    for (const auto &segment : path) {
        spelling += "->" + segment;
    }

    return spelling;
}

const VarDeclNode *method_this_of(const FunctionDeclNode *fn)
{
    if (fn == nullptr || !fn->has_receiver() || fn->args.empty() || fn->args[0] == nullptr) {
        return nullptr;
    }

    if (fn->is_destructor() || fn->is_interface_requirement() || fn->is_default()) {
        return nullptr;
    }

    return fn->args[0];
}

std::optional<std::string> field_move_refusal(
    const VarDeclNode *root,
    const MemberPath &path,
    const VarDeclNode *method_this
)
{
    if (root == nullptr || path.empty() || !root->has_type()) {
        return std::nullopt;
    }

    ValueType cursor = root->type();

    if (parameter_auto_borrows(cursor)) {
        if (root == method_this) {
            if (cursor.pointee().is_const()) {
                return "'mv' cannot move a field out of a const receiver";
            }

            cursor = ValueType::make_mutable(cursor.pointee());
        }
        else {
            return fmt::format(
                "'mv' can only move a whole variable - '{}' is a borrow into storage owned elsewhere",
                root->name_full()
            );
        }
    }

    for (const auto &segment : path) {
        if (cursor.is_class() || cursor.is_interface()) {
            return fmt::format(
                "'mv' cannot move a field out of '{}': a class handle is shared storage",
                place_spelling(root, {})
            );
        }

        if (!cursor.has_complex_type()) {
            return "'mv' can only move a whole variable - moving a field or an element out of a "
                "value is not supported yet";
        }

        const ComplexType *ct = cursor.get_complex_type();

        if (find_destructor(ct) != nullptr) {
            return fmt::format(
                "'mv' cannot move a field out of '{}', which declares a destructor - leftover "
                "fields are not what that destructor describes",
                cursor.get_type_desciption()
            );
        }

        if (ct->is_enum_kind() || ct->is_optional) {
            return "'mv' cannot move a field out of an enum or a tagged optional";
        }

        const ComplexType::Property *prop = ct->find_property(segment);

        if (prop == nullptr) {
            return "'mv' can only move a whole variable - moving a field or an element out of a "
                "value is not supported yet";
        }

        cursor = prop->type;
    }

    return std::nullopt;
}

ChainBaseNode *chain_base_of(ExprNode *expr)
{
    ExprNode *anchor = place_anchor(expr);

    if (anchor == nullptr || anchor->get_node_type() != NodeType::n_expr_chain_base) {
        return nullptr;
    }

    return static_cast<ChainBaseNode *>(anchor);
}

bool place_names_one_of(ExprNode &place, const std::vector<VarDeclNode *> &locals)
{
    std::vector<ExprNode *> pending { &place };

    while (!pending.empty()) {
        ExprNode *next = pending.back();
        pending.pop_back();

        if (next->get_node_type() == NodeType::n_varref) {
            if (std::find(locals.begin(), locals.end(), place_root_of(next)) != locals.end()) {
                return true;
            }

            continue;
        }

        const auto outer = place_opened_on(*next, {});

        if (!outer.has_value()) {
            return true;
        }

        pending.insert(pending.end(), outer->begin(), outer->end());
    }

    return false;
}

std::optional<std::vector<ExprNode *>> place_opened_on(ExprNode &place, const ChainBases &chains)
{
    const auto one = [](ExprNode *next) {
        return next != nullptr ? std::vector<ExprNode *>{ next } : std::vector<ExprNode *>{};
    };

    switch (place.get_node_type()) {
        case NodeType::n_member_access:
            return one(member_base(&place));

        case NodeType::n_expr_deref:
            return one(static_cast<DerefExprNode &>(place).operand);

        case NodeType::n_expr_addrof:
            return one(static_cast<AddrOfExprNode &>(place).operand);

        case NodeType::n_expr_peel:
            return one(static_cast<PointerValueNode &>(place).operand);

        case NodeType::n_expr_move:
            return one(static_cast<MoveExprNode &>(place).operand);

        case NodeType::n_expr_retain:
            return one(static_cast<RetainExprNode &>(place).operand);

        case NodeType::n_type_cast:
            return one(static_cast<TypeCastNode &>(place).expr);

        case NodeType::n_expr_temp_bind:
            return one(static_cast<TemporaryBindExprNode &>(place).body);

        // rewritten, the container is the element operator's receiver
        case NodeType::n_expr_index: {
            auto &index = static_cast<IndexExprNode &>(place);

            return one(index.element_call != nullptr && !index.element_call->arguments.empty()
                ? index.element_call->arguments.front()
                : index.base);
        }

        case NodeType::n_expr_chain_base: {
            const auto found = chains.find(static_cast<const ChainBaseNode *>(&place));
            return found != chains.end() ? std::optional(one(found->second)) : std::nullopt;
        }

        // the storage its arms named, or a value of its own
        case NodeType::n_expr_match: {
            std::vector<ExprNode *> arms;

            if (value_is_an_address(place)) {
                for (const MatchExprNode::Arm &arm : static_cast<MatchExprNode &>(place).arms) {
                    if (arm.value != nullptr) {
                        arms.push_back(arm.value);
                    }
                }
            }

            return arms;
        }

        case NodeType::n_varref:
        case NodeType::n_expr_static_property:
        case NodeType::n_expr_call:
        case NodeType::n_expr_indirect_call:
        case NodeType::n_expr_class_alloc:
        case NodeType::n_expr_strong:
        case NodeType::n_expr_null_coalesce:
        case NodeType::n_expr_optional_chain:
        case NodeType::n_expr_closure:
        case NodeType::n_expr_function_ref:
        case NodeType::n_expr_instanceof:
        case NodeType::n_expr_binary:
        case NodeType::n_expr_unary:
        case NodeType::n_expr_constant_data:
        case NodeType::n_expr_array_literal:
        case NodeType::n_expr_map_literal:
        case NodeType::n_expr_generic_value:
        case NodeType::n_expr_void:
        case NodeType::n_string_interpolation:
        case NodeType::n_literal:
        case NodeType::n_literal_int:
        case NodeType::n_literal_float:
        case NodeType::n_literal_bool:
        case NodeType::n_literal_string:
        case NodeType::n_null:
        case NodeType::n_void:
            return std::vector<ExprNode *>{};

        default:
            return std::nullopt;
    }
}

bool place_outlives_statement(ExprNode *expr)
{
    ExprNode *anchor = place_anchor(expr);

    if (anchor == nullptr) {
        return false;
    }

    if (anchor->get_node_type() == NodeType::n_expr_static_property) {
        return true;
    }

    if (anchor->get_node_type() != NodeType::n_varref) {
        return false;
    }

    auto *var_ref = static_cast<VarRefNode *>(anchor);

    return var_ref->is_var();
}

namespace
{

bool is_pointer_typed_parameter(const VarDeclNode *decl, const FunctionDeclNode *function)
{
    if (decl == nullptr || function == nullptr) {
        return false;
    }

    for (auto *arg : function->args) {
        if (arg == decl && arg->has_type() && arg->type().is_pointer()) {
            return true;
        }
    }

    return false;
}

// a body local of `function`, not a parameter and not file-scope / another body
bool is_function_local(const VarDeclNode *decl, FunctionDeclNode *function)
{
    if (decl == nullptr || function == nullptr) {
        return false;
    }

    if (decl->declaring_function != function) {
        return false;
    }

    for (VarDeclNode *arg : function->args) {
        if (arg == decl) {
            return false;
        }
    }

    return true;
}

// `$this->view()` / `assume<T>($held)` copy a handle that still lives elsewhere.
// a constructor, a factory, or no initializer is the last handle
bool copies_live_handle(const VarDeclNode *decl)
{
    if (decl == nullptr || decl->init_expr == nullptr) {
        return false;
    }

    ExprNode *init = strip_implicit_casts(decl->init_expr);

    if (init == nullptr || init->get_node_type() != NodeType::n_expr_call) {
        return false;
    }

    const FunctionDeclNode *callee = static_cast<FunctionCallExprNode *>(init)->decl;

    if (callee == nullptr) {
        return false;
    }

    if (callee->is_builtin() && callee->builtin.has_value()
        && builtin_kind_for(callee->builtin.value()) == BuiltinKind::t_assume) {
        return true;
    }

    return callee->has_receiver();
}

// a class handle names a heap object. `&$box` is still the slot on the frame;
// `$box->n` / `$box->slot()` name the payload, which other handles may keep
bool is_class_handle(const VarDeclNode *decl)
{
    if (decl == nullptr || !decl->has_type()) {
        return false;
    }

    return value_type_of(decl->type()).is_class();
}

// the handle's own frame slot: `$local` or `&$local`. a member, index, or call is
// the heap object
bool is_class_handle_slot(const VarDeclNode *root, ExprNode *place)
{
    if (!is_class_handle(root)) {
        return false;
    }

    place = strip_implicit_casts(place);

    if (place == nullptr) {
        return false;
    }

    if (place->get_node_type() == NodeType::n_varref) {
        return true;
    }

    if (place->get_node_type() != NodeType::n_expr_addrof) {
        return false;
    }

    ExprNode *operand = strip_implicit_casts(static_cast<AddrOfExprNode *>(place)->operand);

    return operand != nullptr && operand->get_node_type() == NodeType::n_varref;
}

// `pass($local) : Box&` names the slot. `$local->slot() : int32&` names the payload
bool is_borrow_of_same_class(const ValueType &result, const VarDeclNode *root)
{
    if (!is_class_handle(root) || !result.is_pointer() || result.is_nullable()) {
        return false;
    }

    return ValueType::make_mutable(value_type_of(result.pointee()))
        == ValueType::make_mutable(value_type_of(root->type()));
}

VarDeclNode *names_callee_frame_storage_walk(
    ExprNode *expr,
    FunctionDeclNode *function,
    std::unordered_set<const VarDeclNode *> &visited
);

// CallResolver's AddrOf(Deref) for a T& that is already an address. peel it
// so `return pass($r)` still sees the borrow local
ExprNode *borrowed_through_deref(ExprNode *argument)
{
    ExprNode *address = strip_implicit_casts(argument);

    if (address == nullptr || address->get_node_type() != NodeType::n_expr_addrof) {
        return address;
    }

    ExprNode *operand = strip_implicit_casts(static_cast<AddrOfExprNode *>(address)->operand);

    if (operand == nullptr || operand->get_node_type() != NodeType::n_expr_deref) {
        return address;
    }

    return static_cast<DerefExprNode *>(operand)->operand;
}

VarDeclNode *names_callee_frame_storage_through_call(
    ExprNode *call,
    FunctionDeclNode *function,
    const std::unordered_set<const VarDeclNode *> &visited
)
{
    const ValueType result = call->result_type();

    if (!result.is_pointer() || result.is_nullable()) {
        return nullptr;
    }

    const FunctionDeclNode *callee = nullptr;
    std::vector<ExprNode *> *arguments = nullptr;

    if (call->get_node_type() == NodeType::n_expr_call) {
        auto *direct = static_cast<FunctionCallExprNode *>(call);
        callee = direct->decl;
        arguments = &direct->arguments;
    }
    else {
        arguments = &static_cast<IndirectCallExprNode *>(call)->arguments;
    }

    const bool yields_mutable = !result.pointee().is_const();
    const bool parameters_align = callee != nullptr && callee->args.size() == arguments->size();

    for (size_t i = 0; i < arguments->size(); i++) {
        if ((*arguments)[i] == nullptr) {
            continue;
        }

        if (yields_mutable && parameters_align && callee->args[i]->has_type()) {
            const ValueType parameter = callee->args[i]->type();

            if (parameter.is_pointer() && parameter.pointee().is_const()) {
                continue;
            }
        }

        std::unordered_set<const VarDeclNode *> argument_visited = visited;

        if (VarDeclNode *root = names_callee_frame_storage_walk(
            borrowed_through_deref((*arguments)[i]),
            function,
            argument_visited
        )) {
            if (is_class_handle(root) && !is_borrow_of_same_class(result, root)) {
                // a parameter / `$this` / file-scope outlives the call. a constructor or
                // factory here is the last handle. a method / assume copies one that still
                // lives elsewhere. follow copies (`Box $local = $param`) onto that source
                VarDeclNode *source = root;

                while (is_function_local(source, function) && source->init_expr != nullptr) {
                    VarDeclNode *from = place_root_of(source->init_expr);

                    if (from == nullptr || from == source) {
                        break;
                    }

                    source = from;
                }

                if (is_function_local(source, function) && !copies_live_handle(source)) {
                    return root;
                }

                continue;
            }

            return root;
        }
    }

    return nullptr;
}

VarDeclNode *names_callee_frame_storage_walk(
    ExprNode *expr,
    FunctionDeclNode *function,
    std::unordered_set<const VarDeclNode *> &visited
)
{
    expr = strip_implicit_casts(expr);

    if (expr == nullptr) {
        return nullptr;
    }

    if (expr->get_node_type() == NodeType::n_expr_addrof) {
        ExprNode *operand = strip_implicit_casts(static_cast<AddrOfExprNode *>(expr)->operand);

        if (operand == nullptr) {
            return nullptr;
        }

        // the address arrived through a pointer the compiler does not own
        if (is_unaccounted_storage(*operand)) {
            return nullptr;
        }

        VarDeclNode *root = place_root_of(operand);

        if (root == nullptr) {
            return nullptr;
        }

        if (is_pointer_typed_parameter(root, function)) {
            return nullptr;
        }

        // `&$t` names the T& slot (callee-frame). `$t->field` is the address the local
        // was bound to, so a projection walks the initializer
        if (is_borrow_local(root, function)
            && operand->get_node_type() != NodeType::n_varref) {
            if (!visited.insert(root).second) {
                return root;
            }

            return names_callee_frame_storage_walk(root->init_expr, function, visited);
        }

        if (is_class_handle(root) && !is_class_handle_slot(root, expr)) {
            return nullptr;
        }

        return root;
    }

    if (expr->get_node_type() == NodeType::n_varref) {
        VarDeclNode *root = place_root_of(expr);

        if (is_borrow_local(root, function)) {
            if (!visited.insert(root).second) {
                return root;
            }

            return names_callee_frame_storage_walk(root->init_expr, function, visited);
        }
    }

    // a match that hands back storage hands back whatever gen_place would address. a payload
    // binding is a T& local, so `$l` and `$l->field` walk the initializer onto the subject;
    // a value local, a field of one, and a by-value parameter are the slot itself. without
    // this arm `return match (make()) { .a($v) => $v }` handed out a dead payload.
    //
    // each arm walks with its own copy of `visited`: every arm reaches the one subject, and a
    // second arm meeting it again is a sibling path rather than a cycle
    if (expr->get_node_type() == NodeType::n_expr_match) {
        auto *match = static_cast<MatchExprNode *>(expr);

        for (const MatchExprNode::Arm &arm : match->arms) {
            if (!match->arm_yields_address(arm) || arm.value == nullptr) {
                continue;
            }

            ExprNode *place = strip_implicit_casts(arm.value);

            if (place == nullptr) {
                continue;
            }

            std::unordered_set<const VarDeclNode *> arm_visited = visited;

            if (is_unaccounted_storage(*place)) {
                continue;
            }

            VarDeclNode *root = place_root_of(place);

            if (root == nullptr) {
                if (VarDeclNode *nested = names_callee_frame_storage_walk(
                    place,
                    function,
                    arm_visited
                )) {
                    return nested;
                }

                continue;
            }

            if (is_pointer_typed_parameter(root, function)) {
                continue;
            }

            if (is_borrow_local(root, function)) {
                if (!arm_visited.insert(root).second) {
                    return root;
                }

                if (VarDeclNode *from_init = names_callee_frame_storage_walk(
                    root->init_expr,
                    function,
                    arm_visited
                )) {
                    return from_init;
                }

                continue;
            }

            if (is_class_handle(root) && !is_class_handle_slot(root, place)) {
                continue;
            }

            return root;
        }

        return nullptr;
    }

    if (is_call_expression(*expr)) {
        return names_callee_frame_storage_through_call(expr, function, visited);
    }

    // a load of pointer bits copies an address; it is not callee-frame storage
    return nullptr;
}

}

bool is_borrow_local(const VarDeclNode *decl, const FunctionDeclNode *function)
{
    if (decl == nullptr || !decl->has_type()) {
        return false;
    }

    if (is_pointer_typed_parameter(decl, function)) {
        return false;
    }

    const ValueType type = decl->type();
    return type.is_pointer() && !type.is_nullable();
}

VarDeclNode *names_callee_frame_storage(ExprNode *expr, FunctionDeclNode *function)
{
    if (expr == nullptr || function == nullptr) {
        return nullptr;
    }

    std::unordered_set<const VarDeclNode *> visited;
    return names_callee_frame_storage_walk(expr, function, visited);
}

};  // namespace AST
