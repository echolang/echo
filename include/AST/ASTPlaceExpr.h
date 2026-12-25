#ifndef ASTPLACEEXPR_H
#define ASTPLACEEXPR_H

#pragma once

#include "AST/ASTCompleteness.h"
#include "AST/ASTNodeTypes.h"
#include "AST/ASTSourceToken.h"
#include "AST/ExprNode.h"
#include "AST/TypeCastNode.h"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace AST
{
    class VarDeclNode;
    class FunctionDeclNode;
    class ChainBaseNode;

    // **what storage does this expression have?** the one taxonomy behind every question the compiler
    // asks about an expression's address
    //
    // total by construction: the switch below names only the two answers that are *not* the common case,
    // so a node kind added later lands in `t_materializable` - the useful default - instead of silently
    // answering "no" the way an allow-list makes it (the same trap CLAUDE.md lists for
    // `NodeReference::is_expression_node()`)
    enum class StorageClass
    {
        // it has an address already, so `&E`, `E:$` and assigning to E are all meaningful
        t_place,

        // no address, but one can be minted: the value is bound to a temporary and *that* is addressed.
        // which is what a method receiver needs, a method taking the address of the value it is called
        // on, and what lets a literal answer a borrow parameter
        t_materializable,

        // no address, and it must not be given one. each of these is load-bearing, and each for its
        // own reason - see the switch
        t_addressless,
    };

    // **asked of the tag, because the tag is the whole of the rule.** the node-taking overload below is
    // what every caller uses; this one exists because the classification can then be stated and tested
    // for kinds no small program produces - a closure environment's allocation, a retain the ownership
    // pass inserts - without having to build one of each
    inline StorageClass storage_of(NodeType kind)
    {
        switch (kind) {
            case NodeType::n_varref:
            case NodeType::n_member_access:
            case NodeType::n_expr_deref:
            case NodeType::n_expr_index:
                return StorageClass::t_place;

            // **a `?->` chain's unwrapped base is a place**, and it has to be: everything after the `?->`
            // is an ordinary member chain, and a method call in there needs a receiver with an address.
            // a place-base wrapped optional GEPs into `__value`; a non-place base spills. either way
            // the marker names storage - see ExprCodegen::gen_optional_chain
            //
            // it owns nothing, exactly like `$this`: the slot borrows the value the chain already holds,
            // so nothing here is retained and nothing is dropped
            case NodeType::n_expr_chain_base:
            // `Session::$count` names storage the *type* owns - one global per (type, property).
            // a place like any other from here on: `&` takes its address, an assignment writes
            // through it, a borrow argument binds it. what is different is only where the address
            // comes from, which is LValueCodegen's arm and nothing else's
            case NodeType::n_expr_static_property:
                return StorageClass::t_place;

            // an array literal fills storage, so it has to *name* it - AST::OperatorRewriter expands it
            // into a declaration and one append per element, which needs a place to append into rather
            // than a slot to copy a value in to
            case NodeType::n_expr_array_literal:
            // a map literal is the same shape with a key: constructor plus one `$dest[k] = v` per
            // entry, so it also has to name the storage rather than sit in a slot
            case NodeType::n_expr_map_literal:
            // NullNode::bound_type is set by the destination, so there is nothing here to size a slot
            // from until somebody else has spoken
            case NodeType::n_null:
            // already values that *mean* an address; giving one storage hands out a ptr<ptr<T>>
            case NodeType::n_expr_addrof:
            case NodeType::n_expr_peel:
            // a transient marker saying a *place* is being handed over. the tag cannot see the
            // operand, so this is addressless; storage_of(const ExprNode&) peels and asks it.
            // a `mv` that survives to codegen is a compiler defect either way
            case NodeType::n_expr_move:
            // likewise transient: a constant reference is replaced by a clone of the constant's
            // initializer before anything asks about storage, and whatever *that* is answers for it. one
            // that survives is a compiler defect, so the honest answer here is "not addressable"
            case NodeType::n_expr_const_ref:
            // a const generic parameter as a value. it becomes a literal at instantiation, and
            // the address of a compile-time integer is not a thing the program can be given
            case NodeType::n_expr_generic_value:
            // transient for the same reason and answered the same way: a `const(...)` is replaced by the
            // literal it folded to before anything asks about storage, and *that* literal answers. the
            // question would be incoherent anyway - the address of a value the compiler worked out is not
            // a thing the program can be given
            case NodeType::n_expr_const:
            // a function's address is already a value. giving it a slot would hand
            // MaterializationScope storage it does not need
            case NodeType::n_expr_function_ref:
            // a constant table already is an address, same reason
            case NodeType::n_expr_constant_data:
                return StorageClass::t_addressless;

            // a call, an indirect call, every literal, an arithmetic result, a cast, `strong($w)`,
            // `??`, `?->`, a closure, an `instanceof` - all the same thing, a value the program
            // computed and did not name.
            //
            // **an interpolated string literal is here on purpose**, unlike the two transient nodes
            // above: it stands for a buffer of appends, so it is a computed value and can be *given*
            // storage. answering addressless instead was silently wrong in one direction - a
            // `const string&` parameter stopped ranking as a temporary borrow, so `println("{$x}")`
            // was refused as an impossible conversion rather than bound to a slot
            //
            // **a TemporaryBind is the same kind of computed value.** wrapping `pick(['x'])` so the
            // nested `$__lit` dies with the index does not change what `pick` returned, and a
            // `const K&` parameter still needs a slot for that. addressless here made
            // `$m[pick(['x','delta'])]` fail to resolve `operator []`
            default:
                return StorageClass::t_materializable;
        }
    }

    // a `mv` is a transfer of whatever the operand is. the tag cannot see that operand, so
    // storage_of is addressless; argument_fit peels before asking is_place_expression so a
    // borrow dest still ranks `mv $x`. peeling in storage_of made `guard mv $maybe` look like
    // a T? place and copy a unique payload
    inline ExprNode *peel_move(ExprNode *expr)
    {
        while (expr != nullptr && expr->get_node_type() == NodeType::n_expr_move) {
            expr = static_cast<MoveExprNode *>(expr)->operand;
        }

        return expr;
    }

    inline const ExprNode *peel_move(const ExprNode *expr)
    {
        return peel_move(const_cast<ExprNode *>(expr));
    }

    inline StorageClass storage_of(const ExprNode &expr)
    {
        return storage_of(expr.get_node_type());
    }

    // **is this a `match` every arm of which named storage?** one of the two shapes whose *value* is an
    // address without their being a place - the other is a call returning `T&`, which stays inside
    // AST::read_reaches_storage below because deciding it needs a `result_type` this signature does not
    // take. false for everything that merely holds a pointer, which is a *place* and is covered there too.
    //
    // the two shapes are one situation: there is no slot holding the address, the value is the address, and
    // reading through it is what the expression means. a `match` earns it the way a call does -
    // `E::one($v) => $v` hands back a borrow into the subject, and the phi joining the arms is of those
    // addresses. it is deliberately **not** AST::storage_of: a match has no address of its own, so
    // `&match (...) { ... }` is refused exactly as `&$o->get()` is, and for the same reason
    bool value_is_an_address(const ExprNode &expr);

    // true when the expression denotes storage: it has an address
    //
    // shared deliberately. four places have to agree on this question - the parser rejecting
    // `&($a + $b)`, the adjustment pass deciding value versus place position, the type checker
    // locating a diagnostic, and the lvalue codegen's dispatch. when each kept its own switch
    // they drifted, which is how member reads and member writes ended up disagreeing
    inline bool is_place_expression(const ExprNode &expr)
    {
        return storage_of(expr) == StorageClass::t_place;
    }

    // ranking's place: a real place, or a collection literal expansion will hoist as `$__lit`.
    // storage_of stays addressless for the node; the hoist is the slot. argument_fit peels `mv`
    // then asks this so `const T&` scores `t_borrow` for `[...]` the same way it does for the name
    inline bool ranks_as_place(const ExprNode &expr)
    {
        const NodeType kind = expr.get_node_type();
        if (kind == NodeType::n_expr_array_literal || kind == NodeType::n_expr_map_literal) {
            return true;
        }

        return is_place_expression(expr);
    }

    // every place, plus a call returning a non-nullable borrow (`$a->at(0)`). a `ptr<T>` a call
    // returned is not one: the program has to say `:$` / `guard`. four mirrors of this: PointerAdjuster's
    // deref, value_result_type, argument_fit t_read_through, OwnershipPass's copy
    inline bool read_reaches_storage(const ExprNode &expr, const ValueType &result_type)
    {
        if (is_place_expression(expr)) {
            return true;
        }

        // a `match` whose arms all named storage, which is the second shape whose value is an address. it
        // needs no nullability test the way a call does: a payload borrow is minted by AST::MatchResolution
        // and is non-nullable by construction, so there is no `ptr<T>` spelling of it to exclude
        if (value_is_an_address(expr)) {
            return true;
        }

        if (!is_call_expression(expr)) {
            return false;
        }

        return result_type.is_pointer() && !result_type.is_nullable();
    }

    inline bool read_reaches_storage(const ExprNode &expr)
    {
        return read_reaches_storage(expr, expr.result_type());
    }

    // **does a read of this expression load through a pointer to a value?**
    //
    // the four mirrors of auto-deref — the Deref PointerAdjuster writes, the type
    // value_result_type yields, argument_fit's t_read_through, and the copy OwnershipPass
    // owes — all ask this. a `ptr<Handle>` place still *has* storage (`read_reaches_storage`),
    // but the pointee has no value to load, so a read yields the pointer. do not fold this
    // into `read_reaches_storage`
    //
    // pending (`ptr<T>` in a template) still peels: the instantiation classifies again once T
    // is bound. only `t_incomplete` is "never"
    inline bool read_peels_pointer(const ExprNode &expr, const ValueType &result_type)
    {
        if (!result_type.is_pointer() || !read_reaches_storage(expr, result_type)) {
            return false;
        }

        return type_completeness(result_type.pointee()) != TypeCompleteness::t_incomplete;
    }

    inline bool read_peels_pointer(const ExprNode &expr)
    {
        return read_peels_pointer(expr, expr.result_type());
    }

    // **the expression the author wrote, under whatever the compiler wrapped around it.** an implicit
    // cast is inserted to reconcile a type, never to change a value the program can observe, so every
    // question about *what this expression is* has to be asked underneath one. an **explicit** cast
    // stops the walk: the user wrote that one, and `(int32?)null` is a null they meant to give a type to
    //
    // one owner because it had already been written three times - in AST::written_null_of, in the type
    // checker and inside AST::literal_string_value - and a fourth was about to be added below
    inline ExprNode *strip_implicit_casts(ExprNode *expr)
    {
        while (expr != nullptr && expr->get_node_type() == NodeType::n_type_cast) {
            auto *cast = static_cast<TypeCastNode *>(expr);

            if (!cast->is_implcit) {
                break;
            }

            expr = cast->expr;
        }

        return expr;
    }

    inline const ExprNode *strip_implicit_casts(const ExprNode *expr)
    {
        return strip_implicit_casts(const_cast<ExprNode *>(expr));
    }

    // **is there a place underneath the implicit casts, and which cast sits directly over it?**
    //
    // `storage_of` answers on the tag alone, deliberately, so a cast is `t_materializable` - it is a
    // value the program computed. That is right for a cast the *user* wrote and wrong for one
    // AST::CallResolver inserted to reconcile an argument with a parameter, which computes nothing:
    // what is under it is still the caller's storage, still owned by whoever named it. reading such a
    // cast as "not a place" is how a borrow read into a by-value parameter came to be handed over with
    // no copy and no retain
    //
    // hands back the **innermost** cast rather than the place itself, because the caller's job is to
    // rewrite the edge *under* it: a retain or a copy has to be typed as the value, not as whatever the
    // cast widened it to
    inline TypeCastNode *place_under_implicit_cast(ExprNode &expr)
    {
        if (expr.get_node_type() != NodeType::n_type_cast) {
            return nullptr;
        }

        auto *cast = static_cast<TypeCastNode *>(&expr);

        if (!cast->is_implcit || cast->expr == nullptr) {
            return nullptr;
        }

        if (TypeCastNode *inner = place_under_implicit_cast(*cast->expr)) {
            return inner;
        }

        return read_reaches_storage(*cast->expr) ? cast : nullptr;
    }

    // **may this expression be *given* storage?** asked in the parser, which is where a receiver is
    // decided and no type is known yet, and in AST::argument_fit, which has the expression but not yet
    // a decision. AST::OwnershipPass asks the type question that goes with it
    // (borrow_operand_needs_storage below) and is what actually binds the temporary
    inline bool can_bind_temporary(const ExprNode &expr)
    {
        return storage_of(expr) == StorageClass::t_materializable;
    }

    // storage reached through a pointer (`$p:$`, `$p:$[$i]`), so no scope owes it an end. the two
    // `mem::take` / `mem::init` seams. a member of that index is the same storage; `$s->field` is not
    bool is_unaccounted_storage(const ExprNode &expr);

    // a `T&` argument to `mem::take` / `mem::init`: an AddrOf of is_unaccounted_storage, **nothing else**.
    // a call returning `T&` (`$arr->at(0)`) is a slot its owner still counts, so taking from one double-frees
    bool is_unaccounted_address(const ExprNode &address);

    // does this operand need a slot minted: not a place, not already a pointer. returns the type so
    // the two callers share one derivation (MemberAccessNode::result_type walks the whole `->` chain)
    inline std::optional<ValueType> storageless_operand_type(const ExprNode &operand)
    {
        if (is_place_expression(operand)) {
            return std::nullopt;
        }

        const ValueType type = operand.result_type();

        if (type.is_pointer()) {
            return std::nullopt;
        }

        return type;
    }

    // **does an `&`'s operand need storage minted for it?** everything that lacks storage and has a type
    // concrete enough to size a slot from - which is every value the language can
    // produce, a literal and an arithmetic result included, not only the struct and class a member base
    // has to be
    //
    // is_undetermined_type is the one predicate covering the shapes that cannot be given a slot:
    // an unsettled call, whose result_type() is still unknown; and anything still mentioning a type
    // parameter, which a template body must never allocate for before the monomorphizer has
    // substituted it. both are left to the type checker's located error, which is where a reason belongs
    //
    // **two passes must agree on this exactly**, which is why it lives here rather than beside either:
    // AST::OwnershipPass mints the slot, and AST::TypeChecker's guard rail reports the case where nothing
    // did. a guard rail spelling its own copy of the predicate it polices cannot catch the predicate
    // drifting, which is the one thing it is for
    inline bool borrow_operand_needs_storage(const ExprNode &operand)
    {
        const std::optional<ValueType> type = storageless_operand_type(operand);
        return type.has_value() && !is_undetermined_type(*type);
    }

    // **does a member access's base need storage minted for it?** a strictly narrower question than the
    // one above, and narrower on purpose: this arm does not ask whether the value *can* be stored but
    // whether there is a member to reach once it is. so it stays on has_property_layout, which leaves an
    // interface base - requirements, storing nothing a `->` can index - on the type checker's error
    // rather than silently binding a temporary nothing will read
    inline bool member_base_needs_storage(const ExprNode &operand)
    {
        const std::optional<ValueType> type = storageless_operand_type(operand);
        return type.has_value() && type->has_property_layout();
    }

    // **does a `T[N]` index's base need storage minted for it?** an element is a GEP, and a call's array has
    // no address to step from
    inline bool inline_array_base_needs_storage(const ExprNode &operand)
    {
        const std::optional<ValueType> type = storageless_operand_type(operand);
        return type.has_value() && type->is_inline_array() && !is_undetermined_type(*type);
    }

    // true when the expression can stand on the left of an assignment. every place can, plus one
    // shape that is not a place: `E:$` names the pointer slot itself, and writing to it re-seats
    // the pointer (`$p:$ = &$b`). an address (`$p:$:$`, which collapses to `&$p`) has nothing to
    // write back into, so it is not one
    inline bool is_assignable_target(const ExprNode &expr)
    {
        return is_place_expression(expr) || expr.get_node_type() == NodeType::n_expr_peel;
    }

    // the variable an expression ultimately addresses, walking through everything that only
    // re-addresses existing storage rather than naming new storage: every place, plus `&E` and
    // `E:$`, which change what is being said about an address without changing whose it is
    // null when the expression names no *local* at all - a call result, a field of one, and a
    // static property. a static's `decl` is the template's, shared across instantiations, and
    // LastRead / Mutation / construction treat a non-null result as a frame local, so this
    // must not return one
    //
    // AST::place_outlives_statement is the "does this storage already live?" twin, and the two
    // share the spine walk. a new place kind that updates one and not the other fails silently
    VarDeclNode *place_root_of(ExprNode *expr);

    // **the address held inside a value that this place goes through, or null.** `$w->s->a` where `s` is a
    // `S&` is storage of whatever `$w` was made over and none of `$w`'s. the borrow nearest the storage;
    // `written_through` says the place is itself an address being written through, as a lent argument is.
    // a borrow local is no value's field and answers null
    ExprNode *held_address_in(ExprNode *place, bool written_through = false);

    // the local a member chain addresses, plus the property names from the root outward.
    // `$this->a->b` answers `$this` and `["a", "b"]`. null when the place is not a plain
    // member chain: an index has a runtime identity, a static has no frame local.
    // peels the same AddrOf / Deref / Move / Retain / peel / implicit-cast spine
    // place_anchor does, so a later wrap on a member-call argument still names the path
    VarDeclNode *member_path_of(ExprNode *expr, std::vector<std::string> &path);

    typedef std::vector<std::string> MemberPath;

    inline bool path_is_prefix(const MemberPath &prefix, const MemberPath &path)
    {
        if (prefix.size() > path.size()) {
            return false;
        }

        return std::equal(prefix.begin(), prefix.end(), path.begin());
    }

    inline bool paths_overlap(const MemberPath &a, const MemberPath &b)
    {
        return path_is_prefix(a, b) || path_is_prefix(b, a);
    }

    std::string place_spelling(const VarDeclNode *root, const MemberPath &path);

    // a method's borrowed `$this`, null in a destructor, a requirement and any other function
    const VarDeclNode *method_this_of(const FunctionDeclNode *fn);

    // empty when this path may be moved. a whole variable (empty path) is not this
    // question. `method_this` is the enclosing method's `$this`, or null
    std::optional<std::string> field_move_refusal(
        const VarDeclNode *root,
        const MemberPath &path,
        const VarDeclNode *method_this
    );

    // the `?->` marker this place sits on, if the spine ends at one. the same walk as
    // place_root_of, with ChainBase as the other leaf - so `$el?->items[0]->bump()` and
    // `$el?->trace()` cannot disagree about whose continuation they are
    ChainBaseNode *chain_base_of(ExprNode *expr);

    // what each `?->` marker stands for, kept by a walk that looks behind one: the marker has no edge back
    typedef std::unordered_map<const ChainBaseNode *, ExprNode *> ChainBases;

    // **the storage a written place is a part of, or is reached through, one step out.** empty where it ends:
    // a local, a static, a value nobody else names, or an address a call answers. nothing for a shape it
    // does not know, which a caller refuses
    std::optional<std::vector<ExprNode *>> place_opened_on(ExprNode &place, const ChainBases &chains);

    // is any storage this place is opened on one of these. yes where nothing says what it is
    bool place_names_one_of(ExprNode &place, const std::vector<VarDeclNode *> &locals);

    // **does this place's storage outlive the statement it sits in?** the same spine
    // place_root_of walks (varref / member / index / deref / peel / addrof / chain_base), yes for a
    // local *and* for `n_expr_static_property`. a rewritten container index walks the
    // `operator []` receiver, because `base` is cleared once the call owns the operands.
    // a call result, a `?->` marker, and a place rooted in one (`Box()->n`, `Rows()->rows`),
    // answers no: that storage dies at the end of the statement, so ForeachLowering binds
    // `$__src` and statement-form `T?` hoists `$__guardN`. seat_receiver_local borrows vs
    // copies on this answer
    bool place_outlives_statement(ExprNode *expr);

    // is this place inside a value its own expression computed (`mk()->field`)? sees through a T& call
    bool place_is_in_a_temporary(ExprNode *expr);

    // **would this return hand the caller an address that dies with the call?**
    // AddrOf of callee-frame value storage is yes. a T& local walks init_expr so
    // `return $t` and `return $t->field` follow the binding; `&$t` names the slot.
    // a class handle's slot (`&$box`, `pass($box) : Box&`) is frame; a projection
    // (`$box->n`, `$box->slot() : int32&`) is the heap object. a match that yields
    // a place asks the same of each arm. a call returning `T&` walks every argument,
    // skipping a const parameter when the result is mutable. a ptr load copies bits
    // and is not. the VarDeclNode is the root the diagnostic names
    VarDeclNode *names_callee_frame_storage(ExprNode *expr, FunctionDeclNode *function);

    // T& / const T& local: non-nullable pointer, not a parameter. ptr<T> copies bits.
    // names_callee_frame_storage and borrow_result_of both follow such a local's initializer
    bool is_borrow_local(const VarDeclNode *decl, const FunctionDeclNode *function);

    // **where does a diagnostic about this expression point?** re-exported here, where its four callers
    // already look, but owned by AST::source_token_of ([ASTSourceToken.h]) - which answers the same
    // question over *every* node kind rather than over expressions only, because a DILocation is asked
    // about whatever a walk is standing on. Keeping a second copy here would answer it differently the
    // first time either grew an arm, which is the whole reason the arms moved

    // the type an expression yields when it is *read*, which is what an inferred declaration
    // and an assignment target both want
    //
    // reading something that holds a pointer auto-dereferences it once, so `$copy = $r` over an
    // `int32&` infers int32 and copies the value - and so does `$copy = $a->at(0)`, a call whose
    // value *is* an address. an expression that computed its value is already the value it means:
    // `&$x` yields an address, so `$ref = &$var` still infers a pointer
    //
    // read_reaches_storage above is the whole of which is which, and it being shared is what stops
    // this from disagreeing with the deref AST::PointerAdjuster writes over the same expression -
    // they were two spellings, and this one answered `int32&` for a call while a declared
    // `operator +` over that operand was never minted at all
    //
    // the overload taking a `result_type()` the caller already has, for a site that wants both the
    // read type and the raw one - result_type() walks the expression's subtree, so a caller holding
    // the answer passes it rather than provoking it again. the place rule stays in one place
    inline ValueType value_result_type(const ExprNode &expr, const ValueType &result_type)
    {
        if (!read_reaches_storage(expr, result_type)) {
            return result_type;
        }

        // an incomplete pointee has no value to read. the pointer *is* the value, so `$h` of
        // type `ptr<Handle>` infers and copies as the address. peeling here made OwnershipPass
        // try to copy the incomplete type itself. AST::read_peels_pointer is the shared
        // question, the same one PointerAdjuster and argument_fit ask
        if (result_type.is_pointer() && !read_peels_pointer(expr, result_type)) {
            return result_type;
        }

        return value_type_of(result_type);
    }

    inline ValueType value_result_type(const ExprNode &expr)
    {
        return value_result_type(expr, expr.result_type());
    }

    // **the** type an inferred declaration takes from its initializer: the value the initializer
    // reads as, with the `const` the declaration was written with put back on top - the inferred type
    // is the single source of truth, const included, so there is no node-level flag to disagree with
    //
    // two askers at two moments, which is the only difference between them: the parser, where the
    // declaration is written, and the monomorphizer's re-derivation sweep, for a declaration whose
    // initializer was a call that could not be settled yet. a second spelling that dropped either
    // half would make `const $x = f();` silently lose its `const` for the initializers the
    // fixpoint has to finish
    //
    // the overload below is the second half on its own, for the **third** moment: an array literal's
    // `result_type()` is unknown by construction, so a declaration initialized by one is typed from
    // its *elements* by AST::array_literal_type_for, and only the `const` half applies there
    inline ValueType infer_declaration_type(const ValueType &inferred, bool is_const)
    {
        // a pointer to unknown/void is still no information: `&$a[0]` is `unknown&` until the
        // bracket becomes an `operator []` call. collapsing it here - the one owner of what
        // an inferred declaration takes from its initializer - is what keeps the stale-variable
        // sweep asking, without teaching that sweep to peel. a `T&` stays `T&`: a type
        // parameter is information, and collapsing it would erase a generic's borrow. void is
        // not a value, so a `void&` is the same "no information" as unknown
        if (inferred.is_pointer()) {
            const ValueType inner = value_type_of(inferred);
            if (inner.is_unknown() || inner.is_void()) {
                return infer_declaration_type(ValueType::make_unknown(), is_const);
            }
        }

        return is_const ? ValueType::make_const(inferred) : inferred;
    }

    inline ValueType infer_declaration_type(const ExprNode &init_expr, bool is_const)
    {
        return infer_declaration_type(value_result_type(init_expr), is_const);
    }
};

#endif
