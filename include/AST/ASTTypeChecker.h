#ifndef ASTTYPECHECKER_H
#define ASTTYPECHECKER_H

#pragma once

#include "AST/ASTVisibility.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTBundle.h"
#include "AST/ASTCodeRef.h"
#include "AST/ASTLawModel.h"
#include "AST/ASTNullability.h"
#include "AST/ASTPlaceExpr.h"
#include "Compiler/CompilerOptions.h"

#include <unordered_set>

namespace AST
{
    class Module;
    class File;
    class BinaryExprNode;
    class ExprNode;
    class FunctionCallExprNode;
    class TypeNode;
    class VarRefNode;

    // a semantic-analysis pass that runs after monomorphization and before codegen. it walks the
    // concrete AST resolving member accesses and call arguments, and records located issues on the
    // collector (never throws, so main() keeps gating on has_critical_issues()). this moves the
    // "missing member / wrong argument" diagnostics off the lazy codegen throw sites, where the
    // error surfaced maximally far from its cause, to a point that still has full source context
    //
    // generic function templates are skipped: their bodies mention the template's type parameters
    // and are only meaningful once the monomorphizer has cloned them into concrete instances (which
    // this pass does check)
    class TypeChecker : public RecursiveVisitor
    {
    public:
        // the options come in because one diagnostic depends on them: `mem::live_allocations()` reads a
        // counter only --track-allocations maintains, and a builtin that answers 0 where nothing counted
        // is the one wrong answer a caller cannot tell from the right one. it is refused here rather than
        // in codegen because codegen has only InternalCompilerException, which carries no source location
        //
        // defaulted, so a test or a tool that only wants the type checking need not have an opinion
        explicit TypeChecker(Bundle &bundle, Compiler::CompilerOptions options = {});

        void run();

        // **the declaration checks alone**, for an invocation answered from the declarations
        // (`-p decls`) that stops after AST::ConstantExpander. every signature, property type and
        // conformance, and the bundle-wide export and enum-map checks: the same methods run() asks,
        // reached by a walk that enters no body. a default or an initializer is an expression, so it
        // waits on the passes this run skips, and so does construction, which reads constructor bodies
        void run_declarations();

        void visitFunctionDecl(FunctionDeclNode &node) override;
        void visitScope(ScopeNode &node) override;

        // refuses a raw-to-borrow promotion written outside an `unsafe` block. shared by the explicit
        // cast and by every implicit borrow, which all arrive as an address-of
        void check_unsafe_promotion(const ValueType &to, ExprNode *operand, const TokenReference &at);

        // the issue for a raw-to-borrow promotion outside `unsafe`. the gate is in_unsafe()
        void report_unsafe_promotion(const ValueType &to, const TokenReference &at);

        // refuses a write into a field of a type with an invariant from anywhere but `$this` of one
        // of the type's own members: AST::invariant_write_refusal
        void check_invariant_write(ExprNode *place, const TokenReference &at, const FunctionDeclNode *lent_to = nullptr);

        // `$c[$i]` of a standard library container, as the call it became, or null
        FunctionCallExprNode *element_read_of(const IndexExprNode &expr) const;

        // a place about to be written keeps each element it goes through from counting as a read
        void note_written_elements(ExprNode *place);

        std::unordered_set<const FunctionCallExprNode *> _written_elements;

        // what each `?->` being checked was opened on
        ChainBases _chains;

        // the places lent mutably only for an element read as a value, or to a parameter that only reads
        std::unordered_set<const ExprNode *> _read_lends;
        void note_read_lend(ExprNode *place);

        // a field of a modelled container written outside the standard library and `unsafe`, unless the
        // borrow is lent to one of that container's own operations
        void check_container_field_write(ExprNode *place, const TokenReference &at, const FunctionDeclNode *lent_to = nullptr);
        void check_const_type_argument(FunctionCallExprNode &node);
        void check_extern_pointer_argument(FunctionCallExprNode &node);
        void check_unsafe_call(const FunctionDeclNode &decl, const TokenReference &at, bool is_reference);
        void check_plain_arguments(FunctionCallExprNode &node);
        void check_container_construction(FunctionCallExprNode &node);

        // is `node` the program's own rather than the standard library's or the compiler's
        bool written_outside_the_standard_library(const Node &node) const;

        // the issue for ptr<T> <-> extern function<...> outside `unsafe`. the same gate; a
        // different issue because the promise is a typed callable, not a T&
        void report_unsafe_function_pointer(const ValueType &from, const ValueType &to, const TokenReference &at);

        // refuses a read of a property this site is not allowed to name. takes the property the
        // caller already resolved, so the name is looked up once per member access. `t_owner` is
        // AST::can_reach_private_member; `t_module` is AST::visible_from against the type's origin
        void check_member_visibility(MemberAccessNode &node, const ComplexType &complex, const ComplexType::Property &property);

        // **refuses a call to something this site is not allowed to name.** asked of a *settled* call, so
        // an invisible declaration still took part in overload resolution and the program is refused by
        // name rather than silently binding a different overload than the one written.
        //
        // one check for all three axes, because one field carries them: a `private` method is the owner
        // axis and defers to AST::can_reach_private_member, and a `private` or `internal` free function is
        // the file or module axis and defers to AST::visible_from. this also covers a private
        // *constructor* with no arm of its own - AST::enclosing_type_of answers for both member shapes
        void check_call_visibility(FunctionCallExprNode &node);

        // the file, module and owner axes of the same question, asked of a bound declaration
        // rather than of a call. AST::TypeChecker::visit_function_ref_expr is the other reader -
        // a call and an address-of of one name have to agree
        void check_named_function_visibility(const FunctionDeclNode &decl, const TokenReference &at);

        // `#[deprecated: "replacement"]` on the callee. warning, so the program still compiles.
        // a call and an address-of of one name have to agree, same split as visibility
        void check_deprecated_use(const FunctionDeclNode &decl, const TokenReference &at);

        // **where the site being walked was written.** off the enclosing declaration rather than off the
        // walk, and that is the whole of why this is a function: the monomorphizer appends an instance to
        // `files().first()` of its template's module, so `_current_file` names a file the instantiated body
        // was never written in - while the clone's own stamp is its template's, which is the answer wanted
        //
        // `at` is the name being asked about. one an author wrote says itself where that was
        DeclarationOrigin current_origin(const TokenReference &at) const;

        // **the module whose source wrote the site being checked**, or an unknown origin when the site
        // is not plainly written code. a closure walks to its enclosing ordinary function; an instance
        // or a minted name in a minted body has no answer. the one origin nameable_from is asked with here
        DeclarationOrigin written_origin(const TokenReference &at) const;

        // and the *owner* axis's half of the same question: the type whose body is being walked, null at
        // file scope. through AST::enclosing_type_of rather than `owner_type`, a constructor carrying a
        // null owner - see AST::can_reach_private_member, which is what this is asked for
        const ComplexType *enclosing_type() const;

        void visit_type_decl(TypeDeclNode &node) override;
        void visitType(TypeNode &node) override;
        void visit_match(MatchExprNode &node) override;
        void visitMemberAccess(MemberAccessNode &node) override;
        void visit_instanceof_expr(InstanceOfExprNode &node) override;
        void visit_strong_expr(StrongExprNode &node) override;

        // the three nullability forms, re-asked here for the reason every type question in this
        // compiler is asked here: inside a template the operand is a bare `T`, which
        // AST::is_certainly_present deliberately answers "later" for, and the parser is the only place
        // that ever asked
        void visit_guard(GuardNode &node) override;
        void visit_null_coalesce(NullCoalesceExprNode &node) override;
        void visit_optional_chain(OptionalChainExprNode &node) override;

        void visitFunctionCallExpr(FunctionCallExprNode &node) override;
        void visit_indirect_call_expr(IndirectCallExprNode &node) override;
        void visitVarDecl(VarDeclNode &node) override;
        void visit_assign(AssignNode &node) override;
        void visitTypeCast(TypeCastNode &node) override;
        void visitBinaryExpr(BinaryExprNode &node) override;
        void visitUnaryExpr(UnaryExprNode &node) override;
        void visit_index_expr(IndexExprNode &node) override;
        void visit_deref_expr(DerefExprNode &node) override;
        void visit_addr_of_expr(AddrOfExprNode &node) override;
        void visit_function_ref_expr(FunctionRefExprNode &node) override;
        void visitReturn(ReturnNode &node) override;
        void visitIfStatement(IfStatementNode &node) override;
        void visitWhileStatement(WhileStatementNode &node) override;
        void visit_for_statement(ForStatementNode &node) override;
        void visit_temporary_bind(TemporaryBindExprNode &node) override;

        // **the consumption seam.** a settled void call is refused here, once, rather than from a
        // list of visit methods that forget a wrapper. TemporaryBind's body, an optional-chain
        // continuation and an explicit `as` operand skip this on purpose — see those visits
        ExprNode *rewrite_value_edge(ExprNode *expr) override;

    private:
        Bundle &_bundle;
        Collector &_collector;
        const ContainerModels _models;

        // what the invocation asked for, read through its predicates rather than compared - the same
        // rule every other reader of it follows
        Compiler::CompilerOptions _options;

        // set by run_declarations: the walk stops at each declaration's signature and type
        bool _declarations_only = false;

        // the checks run() and run_declarations() both open with: wasm surface, extern interfaces,
        // ABI tables and exports, each a walk over declarations rather than over the tree
        void check_bundle_declarations();

        // the function whose body is being walked, so a return knows what it has to fit and
        // which variables are the caller's. null at file scope
        FunctionDeclNode *_current_function = nullptr;

        // the `law::` steps a loop body leads with, where they may stand
        std::unordered_set<const FunctionCallExprNode *> _loop_steps;

        // how many `law::invariant`, `law::shows` and `law::decreases` arguments the walk is inside
        size_t _law_step_depth = 0;

        // the argument of the `law::defined` being walked, which may answer nothing
        const ExprNode *_asked_defined = nullptr;

        // types check_c_function_type already found free of an illegal C function pointer
        std::unordered_set<const ComplexType *> _c_clean_types;

        // the same for `AST::oversized_array_in`
        std::unordered_set<const ComplexType *> _measured_types;

        // true while visitFunctionDecl is walking the parameter list. a parameter default is an
        // argument expression, ranked by argument_fit; visitVarDecl's declaration destination
        // does not admit borrow-of-temporary
        bool _in_parameter = false;
        bool _in_type_properties = false;

        // how many `unsafe { }` blocks enclose the statement being checked. a *depth* and not a flag,
        // because blocks nest and an inner ordinary block inside an unsafe one is still unsafe -
        // which is right: the promise is about a region of source, and a `{ }` written inside it is
        // part of that region
        //
        // **saved and cleared across a function boundary** by visitFunctionDecl, so a body declared
        // inside an unsafe block does not silently inherit the promise. an author looking at that
        // body sees no `unsafe` anywhere in it
        size_t _unsafe_depth = 0;

        // behind a statement that always leaves, which AST::OwnershipPass does not walk
        bool _is_unreached = false;

        // the module/file currently being walked, used to build located code references
        Module *_current_module = nullptr;
        File *_current_file = nullptr;

        // the token of the statement currently being walked (call name, declared variable, ...),
        // used to locate diagnostics for nodes that carry no token of their own (e.g. the implicit
        // casts the parser/monomorphizer inserts around mismatched arguments)
        const TokenReference *_context_token = nullptr;

        // the declaration that token belongs to, when it is a call's. set beside `_context_token` and for
        // one reason: an **operator** whose argument would not convert must be reported in the operator's
        // own words, naming the operand types the author wrote rather than the parameter type of whichever
        // overload happened to be in the root namespace.
        //
        // without it, one `operator ==` declared anywhere in the program degrades `==` everywhere: a
        // struct with no equality of its own is told it "cannot implicitly convert 'P' to 'const string&'",
        // naming a type nobody wrote and no file mentions. That is the general shape, narrowed to the one
        // case a standard library makes unavoidable - operators all share the root namespace, so every
        // program has every operator's overload set whether it uses the type or not
        const FunctionDeclNode *_context_callee = nullptr;

        // the call `_context_callee` belongs to, so a refused operator conversion can leave
        // that call with no usable type. echo then skips it as undetermined
        FunctionCallExprNode *_context_call = nullptr;

        // **and whether AST::binary_operand_refusal already had something to say about that call's
        // operands**, decided once where the callee is and read wherever a refusal is about to be written.
        // its sentence is the better one in every case where it answers at all - "cannot compare 'P'
        // against null - it is always there" rather than a remark about the operand nobody could convert -
        // so `_context_callee` above becomes the fallback for the refusals that really are about a
        // parameter, and these two readers stay silent while this is set.
        //
        // a *bool* and not the sentence: the wording is reported by the one site that computes it, and what
        // travels down the walk is only "has this call already been explained". carrying the string instead
        // invited a second, vaguer report of it from one of the readers, which is the double-reporting this
        // exists to prevent
        bool _context_operands_refused = false;

        // **the `unsafe` gate, said once.** UnsafePromotion and UnsafeFunctionPointerCast both
        // ask this rather than comparing `_unsafe_depth` themselves
        bool in_unsafe() const {
            return _unsafe_depth > 0;
        }

        CodeRef code_ref_for(const TokenReference &token);

        // validates every `: SomeInterface` this declaration wrote, reporting the first requirement each
        // one leaves unanswered. **called ahead of the generic early-return** in visit_type_decl, since a
        // generic implementor is checked on its template - see the note there
        void check_conformances(TypeDeclNode &node);

        // does `node` answer every requirement of `interface`, as `claim`, written `at`, says it does. `claim`
        // is worded with the type and the interface, and only for a report
        void check_answers_interface(
            TypeDeclNode &node,
            const ValueType &interface,
            const TokenReference &at,
            const char *claim
        );

        // two conformances offering a default of one name the type does not declare
        void check_default_ambiguity(TypeDeclNode &node);

        // reports a declaration that has no body and no marker saying where its implementation comes
        // from. **called ahead of the generic early-return** in visitFunctionDecl, since a bodyless
        // template is exactly one of the cases - see the note there
        void check_has_implementation(FunctionDeclNode &node);

        // a parameter default is cloned into the call, so it is ranked as an argument.
        // visitVarDecl skips the declaration-destination check while `_in_parameter`
        void check_parameter_defaults(FunctionDeclNode &node);

        // where a `#[echoc::core: variadic_args]` may be written, asked of the declaration as a whole -
        // see AST::variadic_args_refusal for why it is one question rather than four
        void check_variadic_args_position(FunctionDeclNode &node);

        // where `construct` may sit, asked of the declaration as a whole -
        // see AST::construct_refusal
        void check_construct_position(FunctionDeclNode &node);

        // a law's premises and claim are `bool`, exactly
        void check_law_statement(FunctionDeclNode &node);

        // `law::same` in a law or proof, `law::invariant` / `law::decreases` where they may stand
        void check_law_builtin_position(FunctionCallExprNode &node);

        // a call to a `law function` from code that runs. AST::specification_call_refusal is the sentence
        void check_specification_call(const FunctionDeclNode &callee, const TokenReference &at);

        // the `law::` steps a loop body leads with, into `_loop_steps`
        void note_loop_steps(const ScopeNode &body);

        // every `extern function<R(P...)>` that appears on a declaration, through the one
        // walk in AST::c_function_type_refusal
        void check_c_function_type(const ValueType &type, const TokenReference &at);

        // every declaration whose type is an incomplete value, a borrow of one, or an array of
        // one - AST::incomplete_use_refusal is the sentence
        void check_incomplete_use(const ValueType &type, const TokenReference &at);

        // each TypeDeclNode property whose type's layout contains itself - AST::layout_cycle_refusal.
        // a struct field is stored inline, so `Node?` on `struct Node` has no size
        void check_layout_cycle(const ValueType &type, const TokenReference &at);

        // each enum of which no value can be made - AST::no_value_refusal
        void check_has_a_value(const ValueType &type, const TokenReference &at);

        // every declaration whose type is void used as a value - AST::void_as_value_refusal.
        // function returns ask nested_void_as_value_refusal so `: void` stays legal
        void check_void_as_value(const ValueType &type, const TokenReference &at);
        void check_void_nested(const ValueType &type, const TokenReference &at);

        // every declaration whose type is a generic template used as a value -
        // AST::bare_generic_type_refusal. a return of the template is refused too
        // (`: void` is not this)
        void check_bare_generic_type(const ValueType &type, const TokenReference &at);

        // every TypeNode the author wrote whose identifier never resolved -
        // AST::unresolved_type_name_refusal. asked from visitType, which RecursiveVisitor
        // reaches through type_edge. the parser is silent; this is the sentence
        void check_unresolved_type_name(const TypeNode *node);

        // an interned application whose arguments the declaration pass could not yet
        // judge (`Hasher` above `Sha256State : Compressor`). parse deferred; this is
        // the sentence, the same wording type_arguments_fit uses
        void check_instantiation_constraints(const TypeNode &node);

        // every declaration that carries a `simd<T, N>` - AST::simd_shape_refusal.
        // pending (unbound N or T) is silence; refused is a sentence
        void check_simd_shape(const ValueType &type, const TokenReference &at);

        // once a type: where it is first declared, made or answered outside the standard library
        void check_array_length(const ValueType &type, const TokenReference &at);

        // an `extern { }` signature that names a vector by value - AST::simd_crosses_c_refusal
        void check_simd_crosses_c(const ValueType &type, const TokenReference &at);

        // bound type arguments on a call's instance. parse already refused a written `f<void>()`;
        // this is the inferred leftover, and the same sentence. asked of every instantiation arg
        // so a `dprint` of void is not a second rule
        void check_void_type_args(FunctionCallExprNode &node);

        // `size_of` / `align_of` over an incomplete type. the type argument is the subject,
        // same shape as check_atomic_operand. typed `mem::alloc<T>` reports through the
        // size_of call its body makes once T is bound
        void check_layout_query(FunctionCallExprNode &node);

        // what may arrive at one: a list written right here, holding primitives and addresses
        void check_variadic_argument(FunctionCallExprNode &node);

        // does this value conform but still fail to be *storable* as `to`? reports and answers true when
        // so. see the implementation for why it runs ahead of the ordinary conversion check
        bool check_interface_erasure(const ValueType &to, const ExprNode &value, const TokenReference &at);

        // the destinations that a value can be written into. only the phrasing of the diagnostic
        // differs between them - the rule that decides whether the value fits does not
        enum class Destination
        {
            t_declaration,
            t_assignment,
            t_return,
        };

        // the single "does this value fit this destination" rule, shared by a declaration's
        // initializer, an assignment target and a return. a copy gated on "a pointer is involved"
        // would never check a struct return at all
        void check_destination_fits(Destination dest, const ValueType &to, const ExprNode &value, const TokenReference &at);

        // the single "does this argument reach this parameter" rule, shared by a direct call - which
        // takes its parameters off `decl->args` - and an indirect one, which takes them off the callee's
        // signature. only the three things a declaration would have supplied are passed in: the number
        // a reader counts to, the name to blame, and where to point
        //
        // both halves matter and neither is derivable from the other: a `null` written into a
        // non-nullable parameter is refused before the fit is scored, because the promise the
        // declaration site makes only holds if the call site keeps it - and reading through it was a
        // segfault, not a mismatch
        // the callee itself rather than a name and a flag off it: an operator phrases its refusals in
        // terms of the *operand* the author wrote rather than the parameter type of whichever overload
        // lost - because every operator shares the root namespace, so a program has every operator's set
        // whether it uses those types or not (see TypeChecker::_context_callee for the same rule at the
        // conversion site) - and both the wording and the name it blames come off one declaration, so
        // they cannot be passed disagreeing. nullptr for an indirect call through a callable value, whose
        // `indirect_name` is then all there is to blame
        void check_call_argument(
            ExprNode *argument,
            const ValueType &param_type,
            size_t arg_number,
            const FunctionDeclNode *callee,
            const std::string &indirect_name,
            const TokenReference &at
        );

        // `assert`'s message has to be a string literal: the whole call is compiled out in release,
        // and a runtime string that vanished with it is the side-effect trap in a new costume.
        // `die` accepts any `string` - its location is still folded, the text is not. a no-op for
        // every other call
        void check_abort_message(FunctionCallExprNode &node);
        void check_embed_argument(FunctionCallExprNode &node);
        // `available('widgets', '0.4')`: both arguments written out, the version reads as one, and
        // the framework is one this program compiles in or links (AST::framework_availability_asked)
        void check_framework_available(FunctionCallExprNode &node);
        void check_attr_of_call(FunctionCallExprNode &node);
        void check_ref_count_argument(FunctionCallExprNode &node);
        void check_unsafe_builtin(FunctionCallExprNode &node);
        void check_abi_slot_symbol(FunctionCallExprNode &node);

        // echo, or a settled `: void` call, where a value is consumed. asked from rewrite_value_edge,
        // so every value and place edge is covered and a TemporaryBind around a void method is not a
        // hole. AST::expression_produces_no_value is the question; `die(...)` is exempt because a
        // never-returning arm is a legal value
        void check_value_is_produced(ExprNode *expr);

        // `mem::take<T>` ends its source's claim on a value without writing anything back and
        // `mem::init<T>` starts one without ending what was there, so both are only sound over storage
        // nothing else accounts for - AST::is_unaccounted_storage, asked once for the two of them.
        // refused here, where the call has a token to point at
        void check_raw_storage_argument(FunctionCallExprNode &node);

        // `mem::atomic::` admits a word and nothing else. AST::atomic_operand_refusal is the
        // sentence; this is the one site that asks it, of the bound `T`, located at the call
        void check_atomic_operand(FunctionCallExprNode &node);

        // `simd::` admits a legal vector and nothing else. AST::simd_operand_refusal is the
        // sentence; this is the one site that asks it, of the bound `T` and `N`
        void check_simd_operand(FunctionCallExprNode &node);

        // the one builtin whose *availability* is a question rather than its arguments: without
        // --track-allocations there is no counter for `mem::live_allocations()` to read
        void check_allocation_tracking(FunctionCallExprNode &node);

        // the shared half of the three arms above: refuse an operand that can never be absent, worded
        // by AST::certainly_present_refusal. the three differ only in which expression they hand it
        // and where they point, so the rule is written once
        void check_optional_operand(
            OptionalForm form,
            const ExprNode *operand,
            const TokenReference &at
        );

        // an `if` / `while` / `for` condition has to be a bool. CreateCondBr of a T? or a ptr
        // is a failed IR verification, and an integer is the truthiness the language does not have.
        // `kind` is the keyword, so the sentence names the statement that asked
        void check_bool_condition(ExprNode *condition, const char *kind, const TokenReference &at);

        // rejects an assignment that reaches const storage. split out of visit_assign because it
        // asks a different question than the conversion check next to it: not "does the value
        // fit" but "may this storage be written at all"
        void check_const_target(AssignNode &node);

        // rejects a call whose receiver is const and whose callee is not, worded by
        // AST::const_receiver_refusal. **true when it reported**, so the argument loop drops argument 0
        // rather than adding a second, vaguer message about the same value - the contract
        // check_interface_erasure already has, and for the same reason: the reader needs the method's
        // name and the `const function` spelling, not the name of a conversion
        bool check_receiver_const(FunctionCallExprNode &node);
    };
};

#endif
