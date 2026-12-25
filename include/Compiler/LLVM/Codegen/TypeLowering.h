#ifndef TYPELOWERING_H
#define TYPELOWERING_H

#pragma once

#include "AST/ASTValueType.h"
#include "Compiler/LLVM/CompilationUnit.h"
#include "Compiler/LLVM/Codegen/ClassLayout.h"
#include "Compiler/LLVM/Codegen/CodegenValue.h"
#include "Compiler/LLVM/Codegen/ArgumentAbi.h"
#include "Compiler/LLVM/Codegen/ReturnAbi.h"

#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Alignment.h>

#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace AST
{
    class Bundle;
    class FunctionDeclNode;
    class FunctionCallExprNode;
    class TypeDeclNode;
    class ComplexType;
};

namespace Compiler::LLVM
{
    struct CodegenContext;

    // lowers echo types & declarations to their llvm equivalents: the primitive/struct type
    // mapping, the per-module function & struct declaration prepass, and lazy instantiation of a
    // generic struct instance on first use
    class TypeLowering
    {
    public:
        TypeLowering(CodegenContext &ctx) : _ctx(ctx) {};

        // the calling shape get_llvm_function_type prepends an environment for, or does not. one
        // argument rather than a second function, so the unconditional env prepend keeps one owner
        // and both callers say which they meant. t_c is also the integer-ext decision
        enum class FunctionCallingShape
        {
            t_echo,
            t_c,
        };

        // one unit per module, **except the ones named in `cached_modules`**.
        //
        // A module whose compiled object comes from the cache gets no unit at all, which is the whole of the
        // gate: every later step - build_struct_maps, both loops of build_function_maps, the body walk, the
        // drain - iterates `_ctx.cmp_units`, so it is skipped by construction rather than by a flag each of
        // them has to remember to ask about. References to its symbols still resolve, because a caller
        // declares what it needs into its *own* unit.
        //
        // DeclarationOrigin is read over every module in the bundle, cached or not: an
        // ODR-shared body from a cached module's template can be emitted into a fresh unit, and it has to
        // carry the source position it was written at
        void create_cmp_units(
            const AST::Bundle &bundle,
            const std::set<std::string> &cached_modules = {}
        );

        // both walk `_ctx.cmp_units`, which create_cmp_units has already built out of the bundle -
        // so neither takes the bundle again, and neither is a whole-program pass despite running
        // once for the program
        void build_function_maps();
        void build_struct_maps();

        // interned StructTypes belong to the LLVMContext they were minted in. compile_bundle
        // replaces that context and reconstructs TbaaTree; this map has to go with it or a
        // second compile looks up destroyed ComplexType* keys and returns types from the
        // previous context
        void forget_interned_structs();

        llvm::Function *create_llvm_func_decl(const AST::FunctionDeclNode *node, Compiler::LLVM::CmpUnit &cmp_unit);

        // **what the type system knows and the IR did not say.** every declaration went to LLVM with no
        // attribute of any kind, so the optimizer had to re-derive from raw IR what `ValueType` had
        // already decided - most of all that a borrow is never null, which is one bit on the type
        // (`t_nullable`) and was the difference between a load it may forward and one it must repeat.
        //
        // here rather than in the AST layer because it needs a `DataLayout` and a lowered `llvm::Type` to
        // say how a pointee is aligned, and neither exists before codegen. the AST supplies the
        // facts, this supplies the spelling - one owner, called from the one place that mints a Function
        void apply_function_attributes(
            const AST::FunctionDeclNode *node,
            llvm::Function *func,
            Compiler::LLVM::CmpUnit &cmp_unit,
            const ReturnAbi &abi
        );

        // zeroext/signext for a C-ABI i1/i8/i16. C reads the whole register; without
        // the extend the upper bits are undef. a no-op unless `shape` is t_c, so the
        // calling shape is the one decision. two spellings of one loop: a Function
        // (declaration or the unit-local adapter `&name` produces) and a CallBase
        void apply_c_integer_ext(
            llvm::Function &func,
            const AST::CallableSignature &signature,
            FunctionCallingShape shape
        );
        void apply_c_integer_ext(
            llvm::CallBase &call,
            const AST::CallableSignature &signature,
            FunctionCallingShape shape
        );

        // t_c for an `extern` or an `#[export]`; t_echo otherwise. the declaration's
        // own LLVM Function uses this, so integer-ext cannot be decided a second time
        static FunctionCallingShape calling_shape_of(const AST::FunctionDeclNode &node);

        // `&name` as an Echo callable or as a C function pointer, and an ABI
        // table slot. one chassis: look up, mint, coerce each argument from this
        // shape to calling_shape_of(*decl), return. t_echo is linkonce_odr and
        // skips the environment; t_c is unit-local InternalLinkage with
        // integer-ext and a tail call, so an `#[inline]` body defined in every
        // unit stays ODR-identical
        llvm::Function *ensure_function_adapt(
            AST::FunctionDeclNode *decl,
            FunctionCallingShape shape
        );

        // **how *this declaration* hands its answer back**, which is the aggregate rule
        // Compiler::LLVM::return_abi_for owns plus the one thing it cannot see: whether the declaration
        // uses Echo's convention at all.
        //
        // an `extern` is exempt, and that exemption is the load-bearing half - the rule below is Echo's
        // own, chosen because Echo emits both halves of every call it makes, and claiming it for a
        // foreign symbol replaces one wrong answer with a different wrong answer. it lives here rather
        // than at each site because ReturnAbi.h says four places must agree byte for byte or the
        // arguments shift one register in silence, and a rule that must not drift may not be written
        // four times
        ReturnAbi return_abi_of(
            const AST::FunctionDeclNode *node,
            Compiler::LLVM::CmpUnit &cmp_unit
        );

        // **hand this function's answer back**, sret or first-class. one owner so a LUT body and
        // gen_return do not each re-derive the store. the value is already coerced. a large
        // aggregate is memcpy into sret, a small SSA one is stored fieldwise, and a constructor's
        // `$this` that *is* sret stores nothing
        void emit_returned_value(const CodegenValue &value);

        // **how this parameter travels in IR.** Compiler::LLVM::argument_abi_for owns the
        // aggregate rule; this is that plus the one thing it cannot see: whether the
        // declaration uses Echo's convention at all. t_c is identity. the signature, the
        // prologue, every call site and the adapter all ask, the same split return_abi_of
        // already has
        llvm::Type *parameter_llvm_type(
            const AST::ValueType &type,
            const Compiler::LLVM::CmpUnit &cmp_unit,
            FunctionCallingShape shape
        );

        // the llvm::Value a call site passes. identity for a scalar, for t_c, and for an
        // aggregate larger than k_integer_argument_bytes; a coerce load from the natural slot
        // for a small Echo aggregate — one alloca, never a pad plus memcpy
        llvm::Value *outgoing_argument(
            const CodegenValue &value,
            const AST::ValueType &type,
            const Compiler::LLVM::CmpUnit &cmp_unit,
            FunctionCallingShape shape
        );

        // seat an incoming argument in a slot of the *natural* type, so GEPs and debug
        // info never see the coerce type. the prologue stores the result in var_map
        llvm::AllocaInst *incoming_argument(
            llvm::Argument &arg,
            const AST::ValueType &type,
            FunctionCallingShape shape
        );
        llvm::StructType *create_llvm_struct_decl(const AST::TypeDeclNode *node, Compiler::LLVM::CmpUnit &cmp_unit);

        // lowers a generic struct instantiation (an interned ComplexType with concrete property
        // types) to an llvm struct on first use, registering it in the compilation unit
        llvm::StructType *create_llvm_struct_for_instance(const AST::ComplexType *type, const Compiler::LLVM::CmpUnit &cmp_unit);

        // the heap block, payload and identity global of a class, lowered into this unit on first
        // use. separate from get_llvm_type because that answers what a class *value* is - an opaque
        // handle - and so cannot be the thing that lowers the layout: everything that needs the
        // layout (sizing an allocation, reaching the payload, touching the count, instanceof) asks
        // here instead. keyed on the ComplexType, so a generic instantiation and a class used from
        // another module both resolve
        ClassLayout get_or_create_class_layout(const AST::ComplexType *type, const Compiler::LLVM::CmpUnit &cmp_unit);

        // the `linkonce_odr` byte whose *address* is an interface's identity, minted on first use in this
        // unit. the interface counterpart of a class's typeinfo global and named the same way - from
        // mangled_token(), so two same-named interfaces in different namespaces are two identities
        //
        // public for the reason the layout above is: the two readers are the conformance table built here
        // and the `instanceof` scan in ClassCodegen, and both need the same global
        llvm::GlobalVariable *get_or_create_interface_identity(
            const AST::ComplexType &interface,
            const Compiler::LLVM::CmpUnit &cmp_unit
        );

        // seat vtables into each unit's `@Foo.conformances` after function maps. typeinfo is
        // built during struct maps, before method bodies exist, so each row starts
        // `{ identity, null }`. every unit that emitted the table is filled, including a
        // class box lowered later during body codegen (that path fills inline)
        void fill_conformance_vtables();

        // the `linkonce_odr` global whose *address* is `T`'s identity, which `type_id<T>()` wraps.
        // a class reuses its typeinfo, an interface its itype, everything else a one-byte `.typeid`.
        // `const` and the nullability flag are stripped; a pointer level and a tagged `T?` are not
        llvm::GlobalVariable *get_or_create_type_identity(
            const AST::ValueType &type,
            const Compiler::LLVM::CmpUnit &cmp_unit
        );

        // `type_id<T>()`: seat the identity global into the stdlib struct. the global is
        // get_or_create_type_identity; `$desc` is found by name. pushes the value
        void gen_type_id(AST::FunctionCallExprNode &node);

        llvm::Type *get_llvm_type(const AST::ValueType &type, const Compiler::LLVM::CmpUnit &cmp_unit);
        llvm::Type *get_llvm_type(const AST::ValueTypePrimitive type);

        // the fat pointer every `function<R(P...)>` value is: `{ ptr fn, ptr env }`. one shape for every
        // signature, because the *signature* only decides how the target is called, not how the value is
        // stored - which is what lets a callable be assigned, passed and returned without knowing what
        // it points at. an anonymous StructType, so two units agree structurally with no registration
        llvm::StructType *callable_llvm_type();

        // the fat pointer every interface value is: `{ ptr object, ptr vtable }`. one shape for every
        // interface, for the reason a callable has one shape for every signature - the *interface* only
        // decides how the target is called, not how the value is stored
        //
        // **field 0 holds the class handle**, which is what makes an erased receiver free: a class
        // method's `$this` is `Circle&`, the address of a slot holding a handle, and the address of
        // field 0 is exactly that. see Codegen/IfaceValue.h for the slot names
        llvm::StructType *iface_llvm_type();

        // **is this nullable value present?** an i1, and the one primitive `== null`, `??`, `?->` and
        // `guard` all branch on - so the two shapes a `T?` can have are told apart in exactly one place
        //
        //  - address-like (`ptr<T>`, a class handle, a weak handle): a null pointer comparison
        //  - wrapped (`{ i1 __has, T }`): the tag
        //
        // here rather than in ExprCodegen because three subsystems need it - the expression arm for
        // `== null` and `??`, the statement arm for `guard` - and this is the file that already owns what
        // shape a ValueType has, right beside coerce_value and the wrapper it mints below
        llvm::Value *gen_has_value(const CodegenValue &value, const AST::ValueType &type);

        // the payload of a nullable that is known present - the counterpart of gen_has_value, and only
        // ever emitted on a path that one has guarded. an address-like nullable *is* its payload, so this
        // is the identity there; a wrapped one gives up its value field
        CodegenValue gen_unwrapped(const CodegenValue &value, const AST::ValueType &type);

        // the payload of a nullable that is known present, as a place. gen_unwrapped loads a small
        // payload; a `?->` continuation mutates through the original storage, so this GEPs `__value`
        // and forwards provenance. an address-like nullable is the same address
        LValue unwrapped_place(const LValue &optional, const AST::ValueType &optional_ty);

        // **the empty value of a nullable** - the third of the set, and here for the reason the two above
        // are: `null` itself and a `?->` that short-circuited both have to produce one, and they produced
        // two different values before this (an all-zero wrapper against a wrapper with an undef payload).
        // both are correct, because nothing reads a payload gen_has_value said was not there - which is
        // exactly why the difference could sit there unnoticed
        //
        // `Constant::getNullValue` covers both shapes at once: a null pointer for an address-like nullable,
        // and an all-zero `{ i1 __has, T }` for a wrapped one, the two agreeing because
        // AST::k_optional_has_index is field 0 and false is zero
        CodegenValue gen_absent(const AST::ValueType &type, const Compiler::LLVM::CmpUnit &cmp_unit);

        // the shape a `T?` takes when `T` has no spare null value of its own: `{ i1 __has, T }`. asked only
        // for a type AST::ValueType::is_wrapped_optional() answers true for - a nullable primitive, struct,
        // interface or callable. over a pointer, a class handle or a weak handle there is no wrapper at
        // all and `T?` lowers to `T`, because a null address already *is* the empty case
        //
        // interned by the optional's ComplexType, the same map every other struct uses, so the
        // wrapper and its payload are one llvm::Type in every unit. looking the name up in the
        // context used to share the wrapper while each unit had its own payload, which is
        // `insertvalue` of `%Viewport.63` into a pair whose field is `%Viewport.31`
        llvm::StructType *optional_llvm_type(const AST::ValueType &type, const Compiler::LLVM::CmpUnit &cmp_unit);

        // the **header** every class block starts with, `{ i64 strong, ptr typeinfo }`, with no payload.
        // for a handle whose concrete class is not statically known - the object inside an erased value -
        // which is the one thing a full ClassLayout cannot be built for
        //
        // sound because the header is identical in every box by construction (see Codegen/ClassLayout.h):
        // the payload is *wrapped*, never prefixed, so the strong count and the typeinfo word sit at the
        // same two offsets for every class. it is the same reasoning gen_strong_inc already relies on when
        // it is handed a null layout and reads the count as the block's first word
        llvm::StructType *class_header_llvm_type();

        // the descriptor a block's typeinfo word points at, `{ i64 count, ptr conformances }` - see
        // Codegen/ClassLayout.h for the slot names. one answer for the writer that mints it and the
        // `instanceof` scan that GEPs through it, so a third slot cannot be added to one and not the
        // other; the two spelled it out independently and nothing would have caught the drift
        //
        // a literal StructType rather than a named one, like eco.callable is not: it is structural, and
        // llvm uniques an identical literal to one type across every unit
        llvm::StructType *typeinfo_llvm_type();

        // one `{ ptr identity, ptr vtable }` row of the array typeinfo.conformances points at.
        // a literal StructType, like typeinfo_llvm_type, so every unit agrees structurally
        llvm::StructType *conformance_entry_llvm_type();

        // the `[N x ptr]` of a class's implementations of an interface's requirements, in slot order -
        // `@Circle.8Drawable.vtable`. resolved at the **widening**, where the concrete class is still
        // statically known, which is what makes a dispatch one load rather than a table scan
        //
        // null when the class does not conform, when any requirement is unanswered, or when the interface
        // declares an operator requirement (which has no slot). every one of those is refused with a
        // located diagnostic before codegen, so a null here is a compiler bug rather than a program error
        llvm::Constant *get_or_create_vtable(
            const AST::ValueType &class_type,
            const AST::ValueType &interface,
            const Compiler::LLVM::CmpUnit &cmp_unit
        );

        // the llvm::FunctionType a callable's `fn` slot points at. the environment is parameter 0
        // under t_echo, always, exactly the way a method's `$this` is - a capturing closure has
        // nowhere else to read its captures from, and a uniform shape is what lets one indirect
        // call site invoke either kind. t_c is C's one-word shape: no environment
        llvm::FunctionType *get_llvm_function_type(
            const AST::CallableSignature &signature,
            const Compiler::LLVM::CmpUnit &cmp_unit,
            FunctionCallingShape shape
        );

        // converts `value` from one echo type to another, emitting the widening, narrowing or
        // int/float conversion the pair calls for. returns the value unchanged when no
        // conversion is needed, and throws when the pair has no meaning
        //
        // keyed on ValueType rather than llvm::Type because signedness does not survive
        // lowering: i8 -> i32 is a sign extend for int8 and a zero extend for uint8, and the
        // llvm types are identical either way
        //
        // `from` may be unknown - BinaryExprNode::result_type() answers unknown whenever
        // its operands differ - in which case the value's own llvm type stands in for it and
        // `to` supplies the signedness
        CodegenValue coerce_value(const CodegenValue &value, const AST::ValueType &from, const AST::ValueType &to, const Compiler::LLVM::CmpUnit &cmp_unit);

    private:
        // SSA conversion table. `coerce_value` is the public seam and the wrap/unwrap owner;
        // this is the instruction half, asked only of a scalar that is not a tagged optional
        llvm::Value *coerce_ssa(llvm::Value *value, const AST::ValueType &from, const AST::ValueType &to, const Compiler::LLVM::CmpUnit &cmp_unit);
        llvm::Value *has_value_ssa(llvm::Value *value, const AST::ValueType &type);
        llvm::Value *unwrapped_ssa(llvm::Value *value, const AST::ValueType &type);
        // **write an aggregate into storage one leaf field at a time, never as a whole-struct store.**
        // the granularity is the point: a `store %Foo %v, ptr %slot` of an already-assembled value is
        // something SROA folds back into the insertvalue chain it came from, restoring the first-class
        // aggregate this ABI exists to remove. large aggregates never reach here: they arrive as
        // CodegenValue::aggregate and memcpy into sret
        void store_aggregate_fieldwise(llvm::Value *value, llvm::Value *slot, llvm::Type *type);

        ArgumentAbi argument_abi_of(
            const AST::ValueType &type,
            const Compiler::LLVM::CmpUnit &cmp_unit,
            FunctionCallingShape shape
        );

        // adapter parameter in `from`'s ABI, as the target wants it in `to`'s.
        // identity when they match; otherwise incoming_argument then outgoing_argument
        llvm::Value *adapt_argument(
            llvm::Argument &arg,
            const AST::ValueType &type,
            FunctionCallingShape from,
            FunctionCallingShape to
        );

        // wraps an already-lowered payload in its heap block and mints the class's typeinfo global
        // idempotent - a second call over a structure that already has a box does nothing
        //
        // takes the id, not a Structure&, because typeinfo construction can intern another
        // struct (an interface method returning string, a generic payload) and grow the table.
        // fill_structure_body is the same split
        //
        // takes the ComplexType rather than a name, because the two names it needs are different
        // questions: the block's llvm name is cosmetic (llvm uniques it anyway), while the typeinfo
        // global's name *is* the class's runtime identity and has to be the mangled token. every
        // caller had a ComplexType to hand and passed a display string, which is how the two came
        // apart - `Foo` in two namespaces, and an instantiation whose name is the string `Box<int32>`
        void build_class_box(
            structure_id_t struct_id,
            const AST::ComplexType &type,
            const Compiler::LLVM::CmpUnit &cmp_unit
        );

        // the body of an interned aggregate, a tagged optional included. **the only way one gets a body**: it
        // counts what is being filled, so nothing measures a type that is not complete
        void fill_interned_body(
            structure_id_t struct_id,
            const AST::ComplexType &type,
            const Compiler::LLVM::CmpUnit &cmp_unit
        );

        // the `[N x { ptr identity, ptr vtable }]` a class conforms to, or null when none.
        // identities are known here; vtables are filled after function maps, or immediately
        // when those maps already exist (a class box lowered during body codegen)
        llvm::Constant *build_conformance_table(
            const AST::ComplexType &type,
            const Compiler::LLVM::CmpUnit &cmp_unit
        );

        // the array initializer build_conformance_table and fill_conformance_vtables share.
        // `with_vtables` is false during struct maps, true once function maps exist
        llvm::Constant *conformance_table_constant(
            const AST::ComplexType &type,
            CmpUnit &cmp_unit,
            bool with_vtables
        );

        void fill_unit_conformance_table(const AST::ComplexType &type, CmpUnit &cmp_unit);

        // the one way this file mints a runtime structure: a `linkonce_odr constant` looked up by name
        // first, so a unit that already emitted it reuses the definition rather than colliding with it.
        // every global the interface machinery emits follows the same policy - a typeinfo, an interface
        // identity, a conformance table and a vtable - and the policy is what makes an *address* a
        // stable identity across modules with no numbering scheme to keep in sync. spelled out four
        // times, one copy forgetting `isConstant` or the name pre-check is a silent duplicate symbol
        //
        // the initializer is built through a callback rather than passed, so a miss is what pays for it:
        // a vtable's costs a whole conformance walk, and the hit is the common case at a widening.
        // `build` may answer null, which declines to emit and answers null - the vtable's own refusals
        llvm::GlobalVariable *get_or_create_odr_constant(
            const std::string &name,
            const std::function<llvm::Constant *()> &build,
            const Compiler::LLVM::CmpUnit &cmp_unit
        );

        // one llvm::StructType per Echo ComplexType per LLVMContext. first unit to lower a type
        // creates it opaque; every later unit reuses the pointer and still registers its own
        // StructureTable row. sharing the wrapper without sharing the payload was the optional
        // insertvalue failure; sharing neither left two `%Viewport`s in one unit. compile_bundle
        // forgets the map when it replaces the context
        llvm::StructType *intern_struct_type(const AST::ComplexType *type, const std::string &name);

        CodegenContext &_ctx;

        std::unordered_map<const AST::ComplexType *, llvm::StructType *> _context_structs;

        // `{type, unit}` for each conformance table minted before function maps.
        // fill_conformance_vtables walks this so every ODR copy is filled, not the first
        struct PendingConformanceFill
        {
            const AST::ComplexType *type = nullptr;
            CmpUnit *unit = nullptr;
        };
        std::vector<PendingConformanceFill> _pending_conformance_fills;
        bool _function_maps_ready = false;
    };
};

#endif
