#include "Compiler/LLVM/Codegen/LValueCodegen.h"

#include "AST/StaticPropertyExprNode.h"
#include "Compiler/LLVM/Codegen/EnumIndirect.h"
#include "Compiler/LLVM/Codegen/ReturnAbi.h"
#include "Compiler/LLVM/Codegen/SimdCodegen.h"
#include "Compiler/LLVM/Codegen/StaticStorageCodegen.h"
#include "Compiler/LLVM/Codegen/StmtCodegen.h"
#include "Compiler/LLVM/Codegen/ProfileCodegen.h"
#include "Compiler/LLVM/Codegen/TypeLowering.h"
#include "Compiler/LLVM/CodegenContext.h"
#include "Compiler/LLVM/CompilationUnit.h"

#include "AST/ExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/TemporaryBindExprNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTReturnedPlace.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Type.h>

#include <fmt/core.h>

namespace Compiler::LLVM
{

namespace
{
    // what a call that answers an address says of the storage behind it
    Provenance answered_provenance(const AST::ExprNode &answer)
    {
        if (answer.result_type().is_nullable()) {
            return Provenance::t_raw;
        }

        const auto *call = answer.get_node_type() == AST::NodeType::n_expr_call
            ? static_cast<const AST::FunctionCallExprNode *>(&answer)
            : nullptr;

        if (call == nullptr || call->decl == nullptr) {
            return Provenance::t_borrowed;
        }

        return AST::hands_out_element(*call->decl) ? Provenance::t_typed : Provenance::t_borrowed;
    }
}

bool LValueCodegen::addresses_a_buffers_block(AST::ExprNode &address) const
{
    if (address.get_node_type() != AST::NodeType::n_member_access) {
        return false;
    }

    AST::Node *base = static_cast<AST::MemberAccessNode &>(address).get_base_node().node();
    if (base == nullptr || !AST::make_ref(base).is_expression_node()) {
        return false;
    }

    AST::ValueType owner = static_cast<AST::ExprNode *>(base)->result_type();
    while (owner.is_pointer()) {
        owner = AST::value_type_of(owner);
    }

    const AST::ComplexType *buffer = _ctx.core_types().declared_template(AST::CoreTypeKind::t_buffer);

    return buffer != nullptr && owner.is_struct() && owner.get_complex_type()->template_or_self() == buffer;
}

LValue LValueCodegen::gen_lent_place(AST::ExprNode &borrow)
{
    const AST::ValueType storage = AST::value_type_of(borrow.result_type());

    if (borrow.get_node_type() == AST::NodeType::n_expr_addrof
        && !static_cast<AST::AddrOfExprNode &>(borrow).denotes_weak_reference()) {
        AST::ExprNode &operand = *static_cast<AST::AddrOfExprNode &>(borrow).operand;
        const AST::ValueType operand_type = operand.result_type();

        LValue place = operand_type.is_pointer() && !operand_type.is_nullable()
            ? gen_place(operand)
            : gen_lvalue(operand);

        // a `T&` was formed of it, which is a promise a raw place does not make
        if (place.provenance == Provenance::t_raw) {
            place.provenance = Provenance::t_borrowed;
        }

        return LValue{ place.address, storage, place.provenance };
    }

    return LValue{ _ctx.gen_scalar(borrow), storage, Provenance::t_borrowed };
}

LValue LValueCodegen::gen_lvalue(AST::ExprNode &expr)
{
    // dispatch on the node tag rather than rtti, matching the has_type<T>() idiom used
    // everywhere else in the tree
    switch (expr.get_node_type()) {
        case AST::NodeType::n_varref:
        {
            auto &var_ref = static_cast<AST::VarRefNode &>(expr);
            if (!var_ref.is_var()) {
                throw _ctx.error("Unknown VarRef target type");
            }

            auto &var_node = var_ref.get_var();
            auto it = _ctx.var_map.find(&var_node.decl());
            if (it == _ctx.var_map.end()) {
                throw _ctx.error(fmt::format(
                    "Variable '{}' has no allocation in scope {}",
                    var_node.decl().name(), _ctx.function_context()
                ));
            }

            // the alloca is the slot; the declared type is what the slot holds
            return LValue{ it->second, var_node.decl().type_node()->type };
        }

        // **storage the type owns, with its initializer already run.** the address is a global
        // rather than a frame slot, and the one thing this arm does beyond handing it over is emit
        // the call that seats the value - once, here, so a read and a write do not emit two
        //
        // **typed provenance**: the address never left the compiler's accounting, so an access
        // through it carries its type's tbaa node exactly as a local's does
        case AST::NodeType::n_expr_static_property:
        {
            auto &static_property = static_cast<AST::StaticPropertyExprNode &>(expr);

            return LValue{
                _ctx.statics->gen_address(static_property),
                static_property.result_type(),
                Provenance::t_typed
            };
        }

        case AST::NodeType::n_member_access:
            return gen_member_lvalue(expr);

        case AST::NodeType::n_expr_index:
        {
            auto &index_expr = static_cast<AST::IndexExprNode &>(expr);

            // **a container's element, and it needs nothing of its own.** the element contract
            // returns a borrow, so the call's value *is* the address this function exists to
            // produce - the same `{address, what is stored there}` pair the GEP below builds.
            // that one equivalence is why reading, writing, `&` and `->` all work at once: they
            // already route through here, and none of them knows which arm answered
            if (index_expr.element_call != nullptr) {
                llvm::Value *address = _ctx.gen_scalar(*index_expr.element_call);

                return LValue{
                    address, index_expr.result_type(), answered_provenance(*index_expr.element_call) };
            }

            llvm::Value *offset = _ctx.gen_scalar(*index_expr.indices[0]);

            const AST::ValueType base_type = index_expr.base->result_type();
            const AST::ValueType indexed = index_expr.indexed_base_type();

            // `T[N]` and `T[N]&` are one GEP: {0, offset} over the array type. the borrow is
            // indexed_base_type's peel - OperatorRewriter already decided this is an array index
            // rather than a pointer one, so a single-index GEP here would step by the whole
            // array rather than by T
            if (indexed.is_inline_array()) {
                llvm::Value *array_address;
                Provenance provenance;

                if (base_type.is_inline_array()) {
                    LValue array_place = gen_lvalue(*index_expr.base);
                    array_address = array_place.address;
                    provenance = array_place.provenance;
                } else {
                    array_address = gen_address_value(*index_expr.base);
                    provenance = Provenance::t_borrowed;
                }

                llvm::Value *zero = llvm::ConstantInt::get(
                    llvm::Type::getInt32Ty(*_ctx.llvm_context),
                    0
                );
                llvm::Value *address = _ctx.builder->CreateGEP(
                    _ctx.types->get_llvm_type(indexed, *_ctx.current_cmp_unit),
                    array_address,
                    { zero, offset },
                    "elem"
                );

                return LValue{ address, index_expr.result_type(), provenance };
            }

            llvm::Value *base_address = gen_address_value(*index_expr.base);

            // GEP over the pointee type scales the offset by the element size, so `+ 1` on a
            // ptr<int32> advances four bytes rather than one
            AST::ValueType element_type = AST::value_type_of(base_type);

            llvm::Value *address = _ctx.builder->CreateGEP(
                _ctx.types->get_llvm_type(element_type, *_ctx.current_cmp_unit),
                base_address,
                { offset },
                "elem"
            );

            // **raw**, and this is the arm that keeps the whole scheme honest. `$p:$[3]` walks an
            // address the compiler is not accounting for - inside `mem::copy`, inside a container's
            // own body, through anything an FFI call handed back - so nothing about the storage's
            // type is knowable and nothing is claimed. the one address it does account for is the block
            // a buffer owns
            return LValue{
                address,
                element_type,
                addresses_a_buffers_block(*index_expr.base) ? Provenance::t_typed : Provenance::t_raw
            };
        }

        case AST::NodeType::n_expr_deref:
        {
            // a deref addresses what its operand points at, which is exactly one auto-deref
            // applied to the operand's own place
            auto &deref = static_cast<AST::DerefExprNode &>(expr);
            return gen_place(*deref.operand);
        }

        // a match arm that is an element whose key needed a slot. the address is the container's, so it
        // outlives the key; one into a temporary itself would not, and stays refused below
        case AST::NodeType::n_expr_temp_bind:
        {
            auto &bind = static_cast<AST::TemporaryBindExprNode &>(expr);

            if (AST::place_names_one_of(*bind.body, bind.temporaries)) {
                throw _ctx.error(fmt::format(
                    "A place inside a temporary is not addressable {}",
                    _ctx.function_context()
                ));
            }

            for (AST::VarDeclNode *temp : bind.temporaries) {
                temp->accept(*_ctx.visitor);
            }

            for (auto &stmt : bind.statements) {
                _ctx.stmts->gen_statement(*stmt.node());
            }

            const LValue place = gen_lvalue(*bind.body);

            for (auto &drop : bind.teardown) {
                drop.node()->accept(*_ctx.visitor);
            }

            return place;
        }

        case AST::NodeType::n_expr_chain_base:
        {
            // the place a `?->` seated its unwrapped base at, before running the continuation this
            // marker sits inside. so a method call in a chain gets an ordinary receiver address, and a
            // write through a chain has somewhere to write - both without the chain node knowing anything
            // about member access. keyed on the marker, and an LValue so a raw base stays raw
            auto &chain_base = static_cast<AST::ChainBaseNode &>(expr);
            auto it = _ctx.chain_base_slots.find(&chain_base);

            if (it == _ctx.chain_base_slots.end()) {
                throw _ctx.error(fmt::format(
                    "a chain base marker was addressed outside a '?->' chain {}",
                    _ctx.function_context()
                ));
            }

            return it->second;
        }

        default:
            throw _ctx.error(fmt::format(
                "Expression is not addressable {}",
                _ctx.function_context()
            ));
    }
}

CodegenValue LValueCodegen::gen_load(const LValue &place, const char *name)
{
    llvm::Type *llvm_type = _ctx.types->get_llvm_type(place.storage_type, *_ctx.current_cmp_unit);

    if (aggregate_lives_in_memory(llvm_type, _ctx.layout())) {
        return CodegenValue::aggregate(place.address, llvm_type, place.provenance);
    }

    llvm::LoadInst *load = _ctx.builder->CreateLoad(llvm_type, place.address, name);

    if (place.storage_type.is_simd() && place.provenance == Provenance::t_raw) {
        load->setAlignment(_ctx.simd->packed_alignment(place.storage_type));
    }

    tag_access(load, place);

    return CodegenValue::scalar(load);
}

void LValueCodegen::gen_store(const LValue &place, CodegenValue value)
{
    llvm::Type *llvm_type = _ctx.types->get_llvm_type(place.storage_type, *_ctx.current_cmp_unit);

    if (value.is_aggregate() || aggregate_lives_in_memory(llvm_type, _ctx.layout())) {
        llvm::Value *src = value.is_aggregate()
            ? value.value
            : [&]() {
                llvm::Value *slot = _ctx.entry_alloca(llvm_type, "agg.src");
                _ctx.builder->CreateStore(value.scalar(), slot);
                return slot;
            }();

        if (src == place.address) {
            return;
        }

        const llvm::Align align = _ctx.layout().getABITypeAlign(llvm_type);
        _ctx.builder->CreateMemMove(
            place.address,
            align,
            src,
            align,
            _ctx.layout().getTypeAllocSize(llvm_type)
        );
        return;
    }

    llvm::StoreInst *store = _ctx.builder->CreateStore(value.scalar(), place.address);

    if (place.storage_type.is_simd() && place.provenance == Provenance::t_raw) {
        store->setAlignment(_ctx.simd->packed_alignment(place.storage_type));
    }

    tag_access(store, place);
}

void LValueCodegen::gen_zero(const LValue &place)
{
    llvm::Type *llvm_type = _ctx.types->get_llvm_type(place.storage_type, *_ctx.current_cmp_unit);

    if (aggregate_lives_in_memory(llvm_type, _ctx.layout())) {
        const llvm::Align align = _ctx.layout().getABITypeAlign(llvm_type);
        _ctx.builder->CreateMemSet(
            place.address,
            llvm::ConstantInt::get(llvm::Type::getInt8Ty(*_ctx.llvm_context), 0),
            _ctx.layout().getTypeAllocSize(llvm_type),
            align
        );
        return;
    }

    llvm::StoreInst *store = _ctx.builder->CreateStore(
        llvm::Constant::getNullValue(llvm_type),
        place.address
    );
    tag_access(store, place);
}

void LValueCodegen::tag_access(llvm::Instruction *access, const LValue &place)
{
    // **a raw place is never tagged.** it went through a `ptr<T>`, and an instruction with no `!tbaa` may
    // alias anything - the conservative answer, said by omission
    if (place.provenance == Provenance::t_raw || _ctx.tbaa == nullptr || _ctx.options.no_tbaa) {
        return;
    }

    const AST::AccessStorage storage = place.provenance == Provenance::t_typed
        ? AST::AccessStorage::t_fixed
        : AST::AccessStorage::t_reused;

    if (llvm::MDNode *tag = _ctx.tbaa->scalar_tag(place.storage_type, storage)) {
        access->setMetadata(llvm::LLVMContext::MD_tbaa, tag);
    }
}

CodegenValue LValueCodegen::gen_load(const LValue &place, AST::ExprNode &expr, const char *name)
{
    _ctx.profile->note_arrival(expr);
    return gen_load(place, name);
}

CodegenValue LValueCodegen::gen_load(AST::ExprNode &expr, const char *name)
{
    return gen_load(gen_lvalue(expr), expr, name);
}

LValue LValueCodegen::deref_once(const LValue &place)
{
    if (!place.storage_type.is_pointer()) {
        return place;
    }

    // **a nullable `ptr<T>` is raw; a borrow is borrowed, or raw where it was read from a raw place.**
    //
    // the difference between the two is exactly one bit - whether null is allowed - and it happens to
    // be the bit that separates the two ways an address is obtained. a borrow comes from `&place` or
    // from a checked narrowing of one, so what it points at is what it says, for as long as it says it. a `ptr<T>` is what a
    // reinterpretation produces and what an FFI call hands back, and a program that writes `unsafe`
    // is a program where the pointee type is a claim rather than a fact
    const Provenance through = place.storage_type.is_nullable() || place.provenance == Provenance::t_raw
        ? Provenance::t_raw
        : Provenance::t_borrowed;

    // exactly one level: load the address out of the slot, and the result addresses the
    // pointee. `ptr<ptr<uint8>>` still lands on a `ptr<uint8>`, never on the uint8
    return LValue{ gen_load(place, "deref").scalar(), AST::value_type_of(place.storage_type), through };
}

LValue LValueCodegen::gen_place(AST::ExprNode &expr)
{
    // **a pointer with no slot of its own.** a call returning `T&` hands the address back as its
    // value - there is no storage holding it, which is why gen_lvalue has no arm for it and why
    // `$o->get()->x` and `$o->get()->m()` both died on "Expression is not addressable", an internal
    // exception with no location. that value *is* the place, the same equivalence the
    // element arm above rests on: the borrow a contract returns is the address
    //
    // the guard is the exact complement of gen_lvalue's switch - a place is what it has arms for -
    // so this can only answer where that used to throw. nothing that compiles today changes
    //
    // and it belongs here rather than in that switch, one level in rather than two: gen_lvalue would
    // have to invent a slot to hand back, and deref_once would then peel a level the expression never
    // had. for a `ptr<ptr<T>>` result that is not cosmetic - `gen_lvalue(Deref(E))` is this function,
    // and the parser spells one deref *per pointer level* into a receiver, so one peel too many points
    // `$this` at whatever the pointee happens to hold
    //
    // AST::is_place_expression stays as it is: a call is still not a place, so `&$o->get()` is still
    // refused in the parser. reading *through* the address a call returned is a different question
    if (!AST::is_place_expression(expr) && expr.result_type().is_pointer()) {
        return LValue{
            gen_address_value(expr), AST::value_type_of(expr.result_type()), answered_provenance(expr) };
    }

    return deref_once(gen_lvalue(expr));
}

LValue LValueCodegen::gen_member_lvalue(AST::ExprNode &expr)
{
    auto &node = static_cast<AST::MemberAccessNode &>(expr);

    auto *base = node.get_base_node().node();
    if (base == nullptr || !AST::make_ref(base).is_expression_node()) {
        throw _ctx.error(fmt::format(
            "Unsupported base for member access '{}' {}",
            node.get_member_name().value(), _ctx.function_context()
        ));
    }

    // gen_place, not gen_lvalue: `->` reaches through a pointer base, so a `ptr<Point>`
    // addresses the Point it points at. a value base addresses itself
    //
    // then keep going: the member lives on the struct however many addresses deep the base is,
    // so a `ptr<ptr<Point>>` loads twice. this is the one place that peels more than one level
    // - every other read is the single auto-deref the adjustment pass already made explicit
    LValue base_place = gen_place(static_cast<AST::ExprNode &>(*base));
    while (base_place.storage_type.is_pointer()) {
        base_place = deref_once(base_place);
    }

    if (!base_place.storage_type.has_property_layout() || !base_place.storage_type.get_complex_type()) {
        throw _ctx.error(fmt::format(
            "Cannot access member '{}' of '{}' {}",
            node.get_member_name().value(),
            base_place.storage_type.get_type_desciption(),
            _ctx.function_context()
        ));
    }

    auto *complex = base_place.storage_type.get_complex_type();

    // one more hop for a class: the peel loop above landed on the *slot* holding the handle, so load
    // it and step into the block's payload. only the address moves - the property table below is the
    // one on `complex` either way, and the GEP is over the payload struct type, which is the layout a
    // struct with the same body would have had. that is the whole reason the block wraps a payload
    // rather than prefixing the properties with header fields, which would have shifted every index
    if (base_place.storage_type.is_class()) {
        const ClassLayout layout = _ctx.types->get_or_create_class_layout(complex, *_ctx.current_cmp_unit);

        llvm::Value *handle = gen_load(base_place, "obj").scalar();

        base_place.address = _ctx.builder->CreateStructGEP(
            layout.box,
            handle,
            ClassBox::payload_index,
            "payload"
        );

        // the block is this class's own until it is freed, wherever the handle to it was kept
        if (base_place.provenance == Provenance::t_borrowed) {
            base_place.provenance = Provenance::t_typed;
        }
    }

    const auto &member_name = node.get_member_name().value();

    // one resolution for both the GEP index and the resulting storage type
    const AST::ComplexType::Property *member = complex->find_property(member_name);
    if (member == nullptr) {
        throw _ctx.error(fmt::format(
            "Member '{}' not found in type '{}' {}",
            member_name, complex->name.value_or("<anonymous>"), _ctx.function_context()
        ));
    }

    const std::string slot_name = member_name + "_ptr";

    return property_place(
        structure_of(complex, base_place.storage_type),
        base_place,
        member->index,
        member->type,
        slot_name.c_str()
    );
}

const Structure &LValueCodegen::structure_of(const AST::ComplexType *complex, const AST::ValueType &type)
{
    auto struct_id = _ctx.current_cmp_unit->structure_table->get_structure_id(complex);
    if (struct_id == 0) {
        // a generic instantiation is lowered lazily on first use. a class value's llvm type is
        // the handle, so the layout comes from the box, not from get_llvm_type
        if (type.is_class() || (complex != nullptr && complex->is_class_kind())) {
            _ctx.types->get_or_create_class_layout(complex, *_ctx.current_cmp_unit);
        } else {
            _ctx.types->get_llvm_type(type, *_ctx.current_cmp_unit);
        }

        struct_id = _ctx.current_cmp_unit->structure_table->get_structure_id(complex);
    }

    if (struct_id == 0) {
        throw _ctx.error(fmt::format(
            "Struct '{}' is not declared in this compilation unit {}",
            complex != nullptr ? complex->name.value_or("<anonymous>") : "<anonymous>",
            _ctx.function_context()
        ));
    }

    return _ctx.current_cmp_unit->structure_table->get_structure(struct_id);
}

LValue LValueCodegen::property_place(
    const Structure &structure,
    const LValue &base,
    size_t property_index,
    const AST::ValueType &property_type,
    const char *name
)
{
    if (structure.property_lives_in_heap(property_index)) {
        llvm::Value *cell = EnumIndirect::load_cell(_ctx, structure, base, property_index);
        llvm::Type *i8 = llvm::Type::getInt8Ty(*_ctx.llvm_context);
        llvm::Value *offset = llvm::ConstantInt::get(
            llvm::Type::getInt64Ty(*_ctx.llvm_context),
            structure.property_byte_offset[property_index]
        );
        llvm::Value *address = _ctx.builder->CreateGEP(i8, cell, offset, name);

        // the cell is exclusive to this case, so its fields do not overlay. a raw base stays raw
        return LValue{ address, property_type, base.provenance };
    }

    llvm::Value *address = gep_property(structure, base.address, property_index, name);

    // **inherited from the base, never assumed.** a field of a local is typed; the same field
    // reached through a `ptr<Point>` that a reinterpretation produced is not. a packed enum
    // payload overlays another case's field, so even a typed base becomes borrowed once
    // the access leaves `__tag`. `t_raw` stays `t_raw`
    Provenance provenance = base.provenance;
    if (provenance == Provenance::t_typed
        && structure.has_packed_payload()
        && property_index != AST::k_enum_tag_index) {
        provenance = Provenance::t_borrowed;
    }

    return LValue{ address, property_type, provenance };
}

llvm::Value *LValueCodegen::gep_property(
    const Structure &structure,
    llvm::Value *base,
    size_t property_index,
    const char *name
)
{
    if (structure.has_packed_payload()) {
        assert(property_index < structure.property_byte_offset.size());

        llvm::Type *i8 = llvm::Type::getInt8Ty(*_ctx.llvm_context);
        llvm::Value *offset = llvm::ConstantInt::get(
            llvm::Type::getInt64Ty(*_ctx.llvm_context),
            structure.property_byte_offset[property_index]
        );

        return _ctx.builder->CreateGEP(i8, base, offset, name);
    }

    return _ctx.builder->CreateStructGEP(
        structure.llvm_struct,
        base,
        static_cast<unsigned>(property_index),
        name
    );
}

llvm::Value *LValueCodegen::gen_address_value(AST::ExprNode &expr)
{
    if (!expr.result_type().is_pointer()) {
        throw _ctx.error(fmt::format(
            "Expected a pointer expression, got '{}' {}",
            expr.result_type().get_type_desciption(), _ctx.function_context()
        ));
    }

    // a place holding a pointer: load the slot to get the address it holds, with no deref
    // anything else already evaluates to an address, so just let it push its value
    if (AST::is_place_expression(expr)) {
        return gen_load(expr, "addr").scalar();
    }

    return _ctx.gen_scalar(expr);
}

};
