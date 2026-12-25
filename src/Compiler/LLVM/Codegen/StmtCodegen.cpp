#include "Compiler/LLVM/Codegen/StmtCodegen.h"
#include "Compiler/LLVM/Codegen/EnumMapCodegen.h"
#include "Compiler/LLVM/Codegen/LValueCodegen.h"
#include "Compiler/LLVM/Codegen/StaticStorageCodegen.h"
#include "Compiler/LLVM/Codegen/TypeLowering.h"
#include "Compiler/LLVM/Codegen/AbortCodegen.h"
#include "Compiler/LLVM/Codegen/ClassCodegen.h"
#include "Compiler/LLVM/Codegen/DebugInfoCodegen.h"
#include "Compiler/LLVM/Codegen/ProfileCodegen.h"
#include "Compiler/LLVM/Codegen/CoverageCodegen.h"
#include "Compiler/LLVM/Codegen/ReturnAbi.h"
#include "Compiler/LLVM/CodegenContext.h"

#include "AST/ASTAccess.h"
#include "AST/ASTNode.h"
#include "AST/ASTNodeReference.h"
#include "AST/ASTFileRoot.h"
#include "AST/ASTFunctionEmission.h"
#include "AST/ASTNullability.h"
#include "AST/ScopeNode.h"
#include "AST/StaticPropertyExprNode.h"
#include "AST/ASTMangler.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/VarNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/AssignNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/ExprNode.h"
#include "AST/TypeCastNode.h"
#include "AST/ReturnNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/GuardNode.h"
#include "AST/LoopControlNode.h"
#include "AST/IfStatementNode.h"
#include "AST/WhileStatementNode.h"
#include "AST/ForStatementNode.h"
#include "AST/ASTPlaceExpr.h"

#include <utility>
#include <llvm/IR/Argument.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Type.h>

#include <fmt/core.h>

#include <cassert>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <vector>

namespace Compiler::LLVM
{

static llvm::Function *slot_function(llvm::Value *slot)
{
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(slot)) {
        return alloca->getFunction();
    }

    if (auto *arg = llvm::dyn_cast<llvm::Argument>(slot)) {
        return arg->getParent();
    }

    return nullptr;
}

void StmtCodegen::gen_scope(AST::ScopeNode &node)
{
    // asked before the slots below rather than only between statements: an alloca is an instruction, and
    // a block that already ends cannot take one - a second terminator in one block fails the verifier.
    // the same question gen_temporary_bind asks for the same reason
    if (_ctx.block_is_terminated()) {
        return;
    }

    // every declaration this scope makes is seated here, before the first statement runs - so its slot
    // exists for the whole scope, which is what stops a declaration's *position* among its siblings from
    // being load-bearing: a statement above it reads a slot that is already there
    //
    // the alloca itself does not land here. CodegenContext::entry_alloca puts it in the function's entry
    // block, so a loop body does not allocate one per iteration; what this sweep places is the *zero-init*,
    // and scope entry is the right height for it because it is the block a loop re-enters - a `Foo $x;`
    // inside one is re-cleared each turn
    //
    // named_declarations, not only VarDecl children: a guard binding is declare_variable only.
    // nested scopes seat their own

    // the block's own debug scope, opened before the slots below because that is where their variables
    // are declared - two locals of one name in sibling blocks resolve apart only if each is recorded
    // under the block it was written in. a no-op for a scope nobody wrote a brace for, which is what
    // the answer here records for the matching pop
    const bool debug_block = _ctx.debug_info->push_lexical_block(node);

    // child order: `_declared_variables` is hash order and would move `%acc` relative to `%i`.
    // ensure_var_slot is idempotent; gen_guard seats node.decl again
    for (AST::VarDeclNode *decl : node.named_declarations()) {
        if (decl != nullptr) {
            ensure_var_slot(*decl);
        }
    }

    for (auto &child : node.children) {

        // skip function declarations
        if (child.has_type<AST::FunctionDeclNode>()) {
            continue;
        }

        gen_statement(*child.node());

        if (_ctx.block_is_terminated()) {
            break;
        }
    }

    // the `break` above falls through to here, so this is the one exit and the stack stays balanced.
    // the early return at the top of this function is *ahead* of the push, deliberately
    _ctx.debug_info->pop_lexical_block(debug_block);
}

void StmtCodegen::gen_statement(AST::Node &node)
{
    // a statement must leave the value stack exactly as it found it. every value pushed by
    // a subexpression belongs to the parent that asked for it, so anything still on the
    // stack here is a leak - and a leak silently feeds the wrong value to a later pop
    const size_t depth_before = _ctx.value_stack.size();

    // **the statement seam.** set once here and inherited by every load, call and branch the
    // subtree below emits, which is the whole of how a line table falls out of a walk that knows
    // nothing about lines. Per statement rather than per expression deliberately: that is the
    // granularity a `step` command means, and a location per expression node triples the metadata
    // for no debugger benefit
    _ctx.debug_info->set_location(node);
    _ctx.coverage->instrument_statement(node);

    // a teardown is a scope of its own statements, and may stand inside a value nothing arrives at
    llvm::BasicBlock *outer_unreached = std::exchange(_ctx.unreached_block, nullptr);

    node.accept(*_ctx.visitor);

    // an expression statement discards its value: `mem::free($p);` is a whole statement even
    // though the call has a result, and libc's memcpy/memset return a pointer nobody wants.
    // this is the one place a pushed value legitimately has no parent to claim it, so drop
    // it here rather than making callees lie about their return type
    if (AST::make_ref(&node).is_expression_node()) {
        while (_ctx.value_stack.size() > depth_before) {
            _ctx.value_stack.pop();
        }
    }

    // anything else leaving a value behind is still a genuine codegen bug
    assert(_ctx.value_stack.size() == depth_before && "statement leaked a value onto the stack");

    _ctx.close_unreached_block();
    _ctx.unreached_block = outer_unreached;
}

llvm::Value *StmtCodegen::ensure_var_slot(AST::VarDeclNode &node)
{
    // a declaration carrying no type describes no slot. unreachable for a program that got this far -
    // every declaration the parser builds has a type node and AST::TypeChecker refuses an unresolved one -
    // but asked rather than left to type_node()'s assert, because the sweep in gen_scope reaches
    // declarations codegen never used to visit at all: one written after a `return` is now seated too
    if (!node.has_type()) {
        return nullptr;
    }

    // idempotent inside one body. gen_function_decl clears var_map, so a hit is this function's
    // slot. a leftover from another body is valid IR that loads an alloca it does not dominate
    auto found = _ctx.var_map.find(&node);
    if (found != _ctx.var_map.end()) {
        if (slot_function(found->second) != _ctx.builder->GetInsertBlock()->getParent()) {
            assert(false && "var_map hit an alloca from another function");
            std::abort();
        }

        return found->second;
    }

    llvm::Type *type = _ctx.types->get_llvm_type(node.type_node()->type, *_ctx.current_cmp_unit);

    // the slot itself goes to the function's entry block and the zero-init below stays here, which is the
    // one split that makes both right - see CodegenContext::entry_alloca. emitted where the builder stood,
    // a declaration in a loop body allocated a fresh slot every iteration
    llvm::AllocaInst *alloca = _ctx.entry_alloca(type, node.name());

    // store the variable in the map
    _ctx.var_map[&node] = alloca;

    // **once per slot per function**, which the guard above is already what guarantees: a second
    // declare record for one variable is what a re-entry here would produce. The record goes at the
    // alloca rather than at the written position, so it dominates every use - see declare_local
    _ctx.debug_info->declare_local(alloca, node, std::nullopt);

    // zero whatever has no initializer: a destructor over undef frees whatever was on the stack, a
    // class release reads the slot unconditionally, and an integer left undef is not one value - two
    // reads of it may differ. a guard's binding is written on one path; the else arm still releases it.
    // at scope entry, not at the declaration
    const bool releases = type->isAggregateType() || node.type_node()->type.is_class();
    if (!node.init_expr || node.lent_to_its_initializer || (node.binds_unwrapped && releases)) {
        _ctx.lvalues->gen_zero(LValue{ alloca, node.type_node()->type });
    }

    return alloca;
}

void StmtCodegen::gen_var_decl(AST::VarDeclNode &node)
{
    // gen_scope seated this already for a declaration that is a scope's child, which is all of them a
    // program writes. asked again rather than assumed, because a temporary is *not* a scope's child -
    // gen_temporary_bind visits its declarations directly - and one owner of the slot is what keeps the
    // two paths from disagreeing about whether it has been created
    llvm::Value *slot = ensure_var_slot(node);

    if (!slot) {
        return;
    }

    // the initializer stays at the declaration's position and is *not* hoisted with the slot: it is a
    // statement, and statements run in the order they were written. for a class constructor's `$this`
    // that is load-bearing rather than tidy - AST::declare_constructor_this puts the heap allocation in
    // this initializer, so the declaration still has to precede every field write that stores through it
    if (node.init_expr) {
        CodegenValue init_value = _ctx.gen_value(*node.init_expr);

        // the same conversion every assignment and member write uses. this path used to handle
        // only float/double, so an initializer that widened an integer stored the narrow value
        // straight into the wide slot and read back whatever else was in those bytes
        _ctx.lvalues->gen_store(
            LValue{ slot, node.type_node()->type },
            _ctx.types->coerce_value(
                init_value,
                node.init_expr->result_type(),
                node.type_node()->type,
                *_ctx.current_cmp_unit
            )
        );
    }
}

void StmtCodegen::gen_function_decl(AST::FunctionDeclNode &node)
{
    // nothing to emit unless this compiler owns the body, which AST::function_emission_kind is the one
    // owner of. A template has no concrete signature; a builtin is answered at each call site and an
    // interface requirement dispatches through a vtable, so neither has a symbol at all; an extern and an
    // intrinsic have one somebody else supplies
    const AST::FunctionEmission emission = AST::function_emission_kind(&node);

    if (!AST::emission_has_body(emission)) {
        return;
    }

    // and a kind that claims a body and then has none is a compiler bug rather than a source error - the
    // source case is `AST::declaration_owes_a_body`'s, reported located by the type checker, which gates
    // compilation long before this: the
    // symbol was declared on the strength of the same answer, so returning quietly here would link
    // against something nobody defines. That is exactly what the bare `if (!is_generic()) return;` this
    // replaces used to swallow - a member whose body error recovery skipped past reached codegen, got a
    // `declare`, and produced an undefined symbol with nothing pointing at the declaration
    if (!node.body) {
        throw _ctx.error(fmt::format(
            "Function '{}' has no body associated with it.",
            node.func_name()
        ));
    }

    // track the enclosing function so codegen errors can name it. restored before returning
    AST::FunctionDeclNode *prev_function = _ctx.current_function;
    _ctx.current_function = &node;

    // and the file *this declaration* was written in, rather than whichever one the walk happens to be
    // standing in. The body can bake the file name into a constant - an `assert` message carries
    // `<file>:<line>` - so leaving it ambient makes the emitted bytes depend on the walk, which is not
    // allowed for a definition two units may both emit. See CodegenContext::file_of
    AST::File *prev_file = _ctx.current_file;
    _ctx.current_file = _ctx.file_of(&node);

    // dump all function names in map
    auto funcid = _ctx.current_cmp_unit->function_table.get_function_id_by_name(AST::mangle_function_name(&node));
    auto func = _ctx.current_cmp_unit->function_table.get_llvm_function(funcid);

    // the symbol has to have been declared into this unit before a body can be attached to it. Reported
    // rather than dereferenced: a null here used to crash inside BasicBlock::Create with nothing naming
    // the declaration, and the two ways to get one are both compiler bugs - build_function_maps skipped a
    // declaration it should have claimed, or a body is being emitted into a unit that never referenced it
    if (func == nullptr) {
        throw _ctx.error(fmt::format(
            "'{}' has no symbol in module '{}', so its body cannot be emitted there.",
            node.func_name(), _ctx.current_cmp_unit->ast_module->name
        ));
    }

    // already emitted into this unit. An ODR-shared body is reachable twice - once from the drain's queue
    // and once from whatever named it - and BasicBlock::Create below is unconditional, so a second pass
    // would give one llvm::Function two entry blocks
    if (!func->empty()) {
        _ctx.current_function = prev_function;
        _ctx.current_file = prev_file;
        return;
    }

    // keyed by declaration for the whole compile until this. an ODR-shared body emitted into a
    // second unit would otherwise find the first unit's allocas
    _ctx.var_map.clear();

    // a generated definition claims its symbol weakly, because more than one unit may legitimately hold
    // the same one - see AST::FunctionEmission::t_odr_shared. The flip happens here rather than at
    // Function::Create because LLVM's verifier rejects a *bodyless* linkonce_odr function: a unit that
    // only references the symbol must declare it externally, and only the unit that supplies the body
    // may weaken it
    if (emission == AST::FunctionEmission::t_odr_shared) {
        func->setLinkage(llvm::Function::LinkOnceODRLinkage);
    }

    llvm::BasicBlock *entry = llvm::BasicBlock::Create(*_ctx.llvm_context, "entry", func);
    _ctx.set_insert_point(entry);

    // the subprogram, once the body is certain to be emitted here - a declaration may carry no !dbg,
    // so this cannot move up to Function::Create. Same place and same reason as the linkage flip above
    _ctx.debug_info->begin_function(node, func);

    // **the prologue sits at the subprogram's own line**, which is what makes LLVM place `prologue_end`
    // at the first statement of the body rather than on the declaration. The allocas themselves stay
    // unlocated: entry_alloca builds with its own IRBuilder, which starts with no location
    _ctx.debug_info->set_function_scope_location();

    // create the arguments
    // the parameter slots. through entry_alloca like every other slot even though the builder is already
    // standing in the entry block - one owner for "where does a stack slot come from" is worth more than
    // the line it saves here, and it is what keeps this loop from being the counter-example somebody
    // copies into a loop body later
    // **the hidden `sret` argument is not one of the declaration's**, so every index below is shifted past
    // it. TypeLowering::return_abi_of is the one owner of whether there is one, asked here exactly as the
    // signature and each call site ask it
    const ReturnAbi abi = _ctx.types->return_abi_of(&node, *_ctx.current_cmp_unit);

    llvm::Value *prev_sret_pointer = _ctx.sret_pointer;
    llvm::Type *prev_sret_type = _ctx.sret_type;

    llvm::Value *sret_destination = nullptr;

    if (abi.is_indirect() && func->arg_size() > 0) {
        sret_destination = func->getArg(0);
        sret_destination->setName("sret");
    }

    _ctx.sret_pointer = sret_destination;
    _ctx.sret_type = abi.indirect_type;

    // a value-type constructor's `$this` *is* the sret slot. the return already moves that local, so
    // seating it here deletes the load of the whole aggregate and the fieldwise store into sret.
    // a class constructor's `$this` is a handle, which is not an aggregate, so this does not fire
    if (node.is_constructor() && sret_destination != nullptr && node.body != nullptr) {
        for (auto &child : node.body->children) {
            if (!child.has_type<AST::VarDeclNode>()) {
                continue;
            }

            AST::VarDeclNode *this_decl = child.get_ptr<AST::VarDeclNode>();

            if (AST::access_effect_of(*this_decl) != AST::AccessEffect::t_out) {
                continue;
            }

            _ctx.var_map[this_decl] = sret_destination;
            _ctx.lvalues->gen_zero(LValue{ sret_destination, this_decl->type() });
            break;
        }
    }

    const unsigned abi_offset = abi.is_indirect() ? 1 : 0;

    for (auto &arg : func->args()) {
        if (arg.getArgNo() < abi_offset) {
            continue;
        }

        AST::VarDeclNode *declared = node.args[arg.getArgNo() - abi_offset];

        arg.setName(declared->name());
        llvm::AllocaInst *alloca = _ctx.types->incoming_argument(
            arg,
            declared->type(),
            TypeLowering::calling_shape_of(node)
        );
        _ctx.var_map[declared] = alloca;

        // 1-based, which is the whole of what distinguishes a parameter from a local in DWARF
        _ctx.debug_info->declare_local(alloca, *declared, arg.getArgNo() - abi_offset + 1);
    }

    // before the body: t_fn is local 0 on first emission, and later units seal then replay
    _ctx.coverage->instrument_function(*func, node);

    // a synthesized constructor arrives here like any other function - the struct parser builds its
    // body out of the same nodes a user would write, which is what keeps one implementation of the
    // member write and of the pointer re-seat
    //
    // a named map (and closed `from`) is the one body this compiler writes as a table rather than
    // as the match / if-chain the parser planted for the semantic passes. independent of O2
    if (!try_gen_enum_lut(_ctx, node)) {
        node.body->accept(*_ctx.visitor);
    }

    // the synthesized terminator belongs to the function rather than to any statement, so it takes the
    // subprogram's line - left where the last statement stood, an epilogue reports a line control
    // already left
    _ctx.debug_info->set_function_scope_location();

    // add a terminator if the block doesn't already have one
    if (!_ctx.block_is_terminated()) {
        llvm::BasicBlock *end = _ctx.builder->GetInsertBlock();

        // asked of the declaration: a large value is answered through a pointer, and that signature is void
        if (node.get_return_type().is_void()) {
            _ctx.builder->CreateRetVoid();
        } else if (!end->isEntryBlock() && llvm::pred_empty(end)) {
            _ctx.builder->CreateUnreachable();
        } else {
            _ctx.abort->gen_abort(
                "fatal error",
                fmt::format("the end of '{}' was reached without a return", node.is_closure ? "a closure" : node.func_name()),
                node.declaration_site_token()
            );
        }
    }

    _ctx.profile->instrument_copy_function(*func, node);
    _ctx.profile->instrument_body(*func, node);

    _ctx.debug_info->end_function();

    _ctx.sret_pointer = prev_sret_pointer;
    _ctx.sret_type = prev_sret_type;

    _ctx.current_function = prev_function;
    _ctx.current_file = prev_file;
}

void StmtCodegen::gen_return(AST::ReturnNode &node)
{
    // the drops this return owes, run *after* the returned value is computed - see ReturnNode::unwind.
    // one helper rather than three copies, because every exit below has to run them
    auto emit_unwind = [&]() {
        for (auto &drop : node.unwind) {
            if (drop.has()) {
                drop.node()->accept(*_ctx.visitor);
            }
        }
    };

    const AST::ValueType destination = _ctx.current_function != nullptr
        ? _ctx.current_function->get_return_type()
        : AST::entry_return_type();

    // a `: void` function really does return nothing. a written file-scope
    // `return;` was planted as `return 0` at parse, so it takes the valued path
    // below. this is the empty stack after a void-like expression, and the 0
    // that falls off `i32 main` when nothing was computed
    auto emit_empty = [&]() {
        emit_unwind();
        if (destination.is_void()) {
            _ctx.builder->CreateRetVoid();
            return;
        }
        _ctx.builder->CreateRet(_ctx.builder->getInt32(0));
    };

    if (node.expr == nullptr) {
        emit_empty();
        return;
    }

    const std::optional<CodegenValue> answered = _ctx.try_gen_value(*node.expr);

    if (!answered.has_value()) {
        emit_empty();
        return;
    }

    // a return fits its value to the declared return type through the same conversion table a
    // declaration, an assignment and a member write use - signedness lives on the ValueType and
    // not on the lowered llvm type, so `i8 -> i32` is a sign extend for int8 and a zero extend
    // for uint8. without it `return 0` in a `: float64` function reached CreateRet as an i32,
    // because a literal is typed where it is written and nothing there knows the return type
    //
    // result_type() may answer unknown (a binary expression whose operands differ does), which
    // coerce_value takes as "read the signedness off the value itself". a `: void` function
    // still `CreateRetVoid`. a file-scope return answers AST::entry_return_type()
    if (destination.is_void()) {
        emit_unwind();
        _ctx.builder->CreateRetVoid();
        return;
    }

    const CodegenValue ret = _ctx.types->coerce_value(
        *answered,
        node.expr->result_type(),
        destination,
        *_ctx.current_cmp_unit
    );

    // after the value is computed and coerced, before the ret. this ordering is the point of
    // ReturnNode::unwind: `return $c->x` over an owning `$c` reads the block and then gives it back
    emit_unwind();

    _ctx.types->emit_returned_value(ret);
}

void StmtCodegen::gen_guard(AST::GuardNode &node)
{
    llvm::Function *function = _ctx.builder->GetInsertBlock()->getParent();

    auto *bound_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "guard.bound", function);
    auto *else_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "guard.else", function);

    // the slot before the branch, like every other local: ensure_var_slot allocates in the function's
    // entry block, so where the declaration sits among its siblings decides nothing. the statement
    // form has no binding and so no slot
    llvm::Value *slot = node.decl != nullptr ? ensure_var_slot(*node.decl) : nullptr;

    // **`presence_test` is what decides which of the two shapes this is**, and it is the whole of what
    // this function knows about which protocol answered. with one set it is the value evaluated before
    // the branch and `init_expr` is evaluated inside the bound block; with none, `tested()` is the
    // tested optional and is evaluated before the branch, once, for both. that is GuardNode's stated
    // invariant. the statement form on the T? path still evaluates `tested()` for the condition and
    // stores nothing
    llvm::Value *condition = nullptr;

    // the tested optional, on the builtin path only. the protocol path leaves both unset - there is no
    // optional there at all - so the unwrap arm below never reads them
    CodegenValue optional_value;
    AST::ValueType optional_type;

    if (node.presence_test != nullptr) {
        // **the type answered the presence question**, through `contract::unwrappable<V>::has_value()`.
        // there is no optional here to unwrap: AST::GuardLowering hoisted the subject into an ordinary
        // declaration ahead of this statement and wrote the protocol's `deref(unwrap())` onto
        // `init_expr` when there is a binding, which the bound block below evaluates like any other
        // initializer
        condition = _ctx.types->coerce_value(
            _ctx.gen_value(*node.presence_test),
            node.presence_test->result_type(),
            AST::ValueType(AST::ValueTypePrimitive::t_bool),
            *_ctx.current_cmp_unit
        ).scalar();
    }
    else {
        // **evaluated exactly once.** the same value is tested and then stored, which is what makes
        // `$n = guard $cache->lookup($k) else {...}` call `lookup` once rather than once per path
        //
        // AST::OwnershipPass made it a value nobody else owns, so the bound path takes the payload as it is
        AST::ExprNode *tested = node.tested();
        optional_value = _ctx.gen_value(*tested);
        optional_type = tested->result_type();

        condition = _ctx.types->gen_has_value(optional_value, optional_type);
    }

    _ctx.builder->CreateCondBr(condition, bound_block, else_block);

    // the bound path: unwrap and store, or just continue when nothing was bound. `coerce_value` is
    // still asked when there is a slot, because the declared type may be a widening of the payload -
    // `guard int64 $v = lookup($k)` over an `int32?`
    _ctx.set_insert_point(bound_block);

    if (node.decl != nullptr) {
        CodegenValue bound;
        AST::ValueType bound_type;

        if (node.presence_test != nullptr) {
            // **the protocol's unwrap, evaluated here and not before the branch** - `has_value()` gates it,
            // which is the whole of what `contract::unwrappable<V>` promises, so calling `unwrap()` on the
            // absent path would be reading a value the type just said it is not holding.
            //
            // an ordinary initializer at this point: AST::OwnershipPass walked this edge like any other
            // declaration's, so whatever copy an owning payload owes is already in it
            bound = _ctx.gen_value(*node.decl->init_expr);
            bound_type = node.decl->init_expr->result_type();
        }
        else {
            bound = _ctx.types->gen_unwrapped(optional_value, optional_type);
            bound_type = AST::unwrapped_type_of(optional_type);
        }

        // one store for both, because only the value and the type it comes from differ: what a guard's binding
        // is *given* is the arm's question, how it is seated is the statement's
        _ctx.lvalues->gen_store(
            LValue{ slot, node.decl->type() },
            _ctx.types->coerce_value(bound, bound_type, node.decl->type(), *_ctx.current_cmp_unit)
        );
    }

    // and control falls out of the *bound* block into whatever follows the guard, which is the whole
    // shape of the statement: the binding is in scope from here, unconditionally - or, with none, the
    // rest of the scope simply runs
    auto *continue_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "guard.continue", function);
    _ctx.builder->CreateBr(continue_block);

    // the absent path. it never rejoins - AST::scope_always_exits refused an else arm that could fall
    // through - but the branch is emitted defensively rather than assumed: an unterminated block is an
    // llvm verifier failure with no source location, and this is cheap insurance against one
    _ctx.set_insert_point(else_block);
    _ctx.coverage->instrument_branch(node, "else");
    node.else_scope->accept(*_ctx.visitor);

    if (!_ctx.block_is_terminated()) {
        _ctx.builder->CreateBr(continue_block);
    }

    _ctx.set_insert_point(continue_block);
}

void StmtCodegen::gen_if_statement(AST::IfStatementNode &node)
{
    llvm::BasicBlock *if_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "if", _ctx.builder->GetInsertBlock()->getParent());
    llvm::BasicBlock *merge_block = nullptr;

    // condition
    llvm::Value *condition = _ctx.gen_scalar(*node.condition);

    if (!node.else_scope) {
        llvm::Function *function = _ctx.builder->GetInsertBlock()->getParent();
        merge_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "merge", function);
        llvm::BasicBlock *false_dest = _ctx.coverage->false_edge(merge_block, node, "else");
        _ctx.builder->CreateCondBr(condition, if_block, false_dest);

        _ctx.set_insert_point(if_block);
        _ctx.coverage->instrument_branch(node, "then");
        node.if_scope->accept(*_ctx.visitor);

        if (!_ctx.block_is_terminated()) {
            _ctx.builder->CreateBr(merge_block);
        }
    } else {
        llvm::BasicBlock *else_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "else", _ctx.builder->GetInsertBlock()->getParent());

        _ctx.builder->CreateCondBr(condition, if_block, else_block);

        // if block
        _ctx.set_insert_point(if_block);
        _ctx.coverage->instrument_branch(node, "then");
        node.if_scope->accept(*_ctx.visitor);
        // _ctx.builder->CreateBr(merge_block);

        if (!_ctx.block_is_terminated()) {
            merge_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "merge", _ctx.builder->GetInsertBlock()->getParent());
            _ctx.builder->CreateBr(merge_block);
        }

        // else block
        _ctx.set_insert_point(else_block);
        _ctx.coverage->instrument_branch(node, "else");
        node.else_scope->accept(*_ctx.visitor);
        // _ctx.builder->CreateBr(merge_block);

        if (!_ctx.block_is_terminated()) {
            if (!merge_block) {
                merge_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "merge", _ctx.builder->GetInsertBlock()->getParent());
            }
            _ctx.builder->CreateBr(merge_block);
        }
    }

    if (merge_block) {
        _ctx.set_insert_point(merge_block);
    }
}

void StmtCodegen::gen_while_statement(AST::WhileStatementNode &node)
{
    // no step: for a `while` the condition *is* the step, which is also why the `foreach` this lowers
    // from needs no step block - its advance lives in the condition by design
    gen_loop(*node.condition, nullptr, *node.loop_scope);
}

void StmtCodegen::gen_for_statement(AST::ForStatementNode &node)
{
    gen_loop(*node.condition, node.step, *node.loop_scope);
}

void StmtCodegen::gen_loop(AST::ExprNode &condition, AST::ScopeNode *step, AST::ScopeNode &body)
{
    llvm::Function *function = _ctx.builder->GetInsertBlock()->getParent();

    llvm::BasicBlock *loop_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "loop", function);
    llvm::BasicBlock *body_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "body", function);
    llvm::BasicBlock *step_block = step != nullptr
        ? llvm::BasicBlock::Create(*_ctx.llvm_context, "step", function)
        : nullptr;
    llvm::BasicBlock *merge_block = llvm::BasicBlock::Create(*_ctx.llvm_context, "merge", function);

    // where the body falls out to and where a `continue` goes - the same block, always, which is what
    // makes `continue` and the natural back edge indistinguishable to everything below
    llvm::BasicBlock *next_block = step_block != nullptr ? step_block : loop_block;

    _ctx.builder->CreateBr(loop_block);

    // loop block
    _ctx.set_insert_point(loop_block);
    llvm::Value *condition_value = _ctx.gen_scalar(condition);

    // **a condition that is always true has no way out but `break`**, so there is no false edge to
    // branch on or to count: `while (true)` with a `return` inside left a "skip" coverage edge no run
    // could ever take, and a merge block that looked reachable to everything after it
    auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition_value);
    if (constant != nullptr && constant->isOne()) {
        _ctx.builder->CreateBr(body_block);
    }
    else {
        llvm::BasicBlock *false_dest = _ctx.coverage->false_edge(merge_block, body, "skip");
        _ctx.builder->CreateCondBr(condition_value, body_block, false_dest);
    }

    // body block. the back edge is only emitted when the body can actually fall out of its end -
    // a body whose every path returns already terminated its block, and a second terminator there
    // fails the verifier
    _ctx.set_insert_point(body_block);
    {
        // **the body only.** the condition above and the step below are outside the guard: a `break`
        // written in either belongs to an enclosing loop, and neither is a place a loop exit can be
        // written anyway
        LoopTargetScope loop(_ctx, merge_block, next_block);

        _ctx.coverage->instrument_branch(body, "body");
        body.accept(*_ctx.visitor);
    }
    if (!_ctx.block_is_terminated()) {
        _ctx.builder->CreateBr(next_block);
    }

    // step block, and the back edge out of it. terminated even where nothing can reach it - a body whose
    // every path returns and holds no `continue` leaves this block unreachable, and an unreachable block
    // still owes the verifier a terminator. guarded exactly as the body's edge is, and for the same
    // reason rather than for a case a step can reach today: the guard says "unless the step already
    // ended it", which is what keeps the answer the step's own rather than this function's
    if (step_block != nullptr) {
        _ctx.set_insert_point(step_block);
        step->accept(*_ctx.visitor);

        if (!_ctx.block_is_terminated()) {
            _ctx.builder->CreateBr(loop_block);
        }
    }

    // merge block
    _ctx.set_insert_point(merge_block);
}

void StmtCodegen::gen_loop_control(AST::LoopControlNode &node)
{
    if (_ctx.loop_targets.empty()) {
        // Parser::parse_loop_control refuses one outside a loop and builds no node for it, so this is a
        // compiler bug rather than a program error - and the alternative is a branch to a null block,
        // which llvm reports nowhere near here
        throw _ctx.error(fmt::format("a '{}' reached codegen with no enclosing loop {}", node.keyword(), _ctx.function_context()));
    }

    // a copy: the unwind may hold a loop of its own, which moves the vector
    const CodegenContext::LoopTarget target = _ctx.loop_targets.back();

    // **the drops first, then the branch.** the same ordering gen_return uses before CreateRet, and for
    // the same reason: a terminator ends the block, so anything emitted after it is either dropped on the
    // floor or a second terminator the verifier rejects
    //
    // these are void calls and releases, so none of them pushes onto the value stack - which is what lets
    // gen_scope's per-statement depth assertion hold across an exit
    for (auto &drop : node.unwind) {
        if (drop.has()) {
            drop.node()->accept(*_ctx.visitor);
        }
    }

    _ctx.builder->CreateBr(
        node.kind == AST::LoopControlKind::t_break ? target.break_block : target.continue_block
    );
}

void StmtCodegen::gen_assign(AST::AssignNode &node)
{
    // **the right-hand side first, always.** it may read the very value this assignment is about to
    // tear down - `$a = $a` through a copy constructor, `$a = replace($a)` through a borrow - so
    // nothing below may be hoisted above this line. it is also where a class's retain sits, as a node
    // inside value_expr, which is what makes the release further down safe
    CodegenValue new_value = _ctx.gen_value(*node.value_expr);

    // the target's address, bound once - see AssignNode::target_bind. **after** the right-hand side and
    // never before it: the right-hand side may mutate the container, and an address taken ahead of it
    // would dangle. gen_lvalue below then addresses the local, not the element
    if (node.target_bind != nullptr) {
        node.target_bind->accept(*_ctx.visitor);
    }

    // one path for every left hand side shape, addressing exactly what the target names - and
    // addressing it once, which is why a class's release is not a node with a place of its own
    // write-through is not decided here: `$p = 20` arrives as a deref of $p and lands on the
    // pointee, `$p:$ = &$b` arrives as $p itself and lands on the slot, re-seating it
    auto place = _ctx.lvalues->gen_lvalue(*node.target);

    if (node.ends_what_was_written != nullptr) {
        _ctx.statics->gen_end_of_written(static_cast<AST::StaticPropertyExprNode &>(*node.target), *node.ends_what_was_written);
    }

    // the reference being overwritten, read before the store destroys it and released after it. see
    // AssignNode::teardown_old for why a class's teardown is a bool here and a struct's is a tree
    llvm::Value *old_handle = nullptr;
    if (node.releases_old) {
        old_handle = _ctx.lvalues->gen_load(place, "old").scalar();
    }

    // one whose end runs written code moves out of the way and ends last, as the class handle does
    if (node.replaced != nullptr) {
        llvm::Type *type = _ctx.types->get_llvm_type(node.replaced->type(), *_ctx.current_cmp_unit);
        LValue slot { _ctx.entry_alloca(type, node.replaced->name()), node.replaced->type() };

        _ctx.var_map[node.replaced] = slot.address;
        _ctx.lvalues->gen_store(slot, _ctx.lvalues->gen_load(place, "old"));
    }

    // an owning struct is destroyed *in place*, so its teardown sits between the right-hand side and
    // the store that overwrites those bytes. ordinary void destructor calls, exactly as at a scope end
    if (node.teardown_old != nullptr && node.replaced == nullptr) {
        node.teardown_old->accept(*_ctx.visitor);
    }

    // through the seam and not a bare CreateStore: the place carries the provenance that decides
    // whether this write may be tagged, and it is the one store in the compiler that a user program's
    // `=` reaches
    _ctx.lvalues->gen_store(
        place,
        _ctx.types->coerce_value(
            new_value,
            node.value_expr->result_type(),
            place.storage_type,
            *_ctx.current_cmp_unit
        )
    );

    if (old_handle != nullptr) {
        _ctx.classes->gen_release_value(old_handle, place.storage_type);
    }

    if (node.teardown_old != nullptr && node.replaced != nullptr) {
        node.teardown_old->accept(*_ctx.visitor);
    }
}
};
