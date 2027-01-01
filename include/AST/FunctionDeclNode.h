#ifndef FUNCTIONDECLNODE_H
#define FUNCTIONDECLNODE_H

#pragma once

#include "AST/ASTFrameworkVersion.h"
#include "AST/ASTNode.h"
#include "AST/ASTRegion.h"
#include "AST/ASTValueType.h"
#include "AST/ASTVisibility.h"

#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/AttributeNode.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace AST
{
    class Namespace;
    class AttributeNode;

    // which of the five species a declaration is. spelled out rather than inferred because each is
    // a different shape: a method's `$this` is a borrow parameter, a constructor's is a body-local
    // of value type and its name is the struct's, a destructor takes nothing and returns nothing,
    // an operator's name is a decorated spelling of a symbol nobody can write. it is not
    // readable off the tokens alone: a constructor is not the only thing whose name token
    // differs from its declaration token
    enum class MemberKind
    {
        t_free,
        t_method,
        t_constructor,
        t_destructor,

        // declared `init { }` in a type body. a method with receiver `T&`, no extra parameters, **not**
        // in any overload set and not in `_methods` - `$p->init()` looks up a method named `init` and
        // does not find this. reached by planting a call before every constructor `return`, including
        // the implicit `return $this`. the name token is the unspellable `$init` so a user method
        // named `init` mangles apart
        t_init,

        // declared `operator (Point $a) + (Point $b) : Point`. a *free* function in every structural
        // sense - null owner_type, registered through FunctionRegistry like a constructor - and this
        // tag is what the two readers that must know it apart read: the mangler, whose name has to
        // survive being a symbol, and the diagnostics, which say "operator" rather than "function"
        t_operator,

        // declared `test my_cool_test { ... }`. a free function of no arguments returning `void`, and
        // structurally nothing else - which is what lets it inherit every semantic pass and every codegen
        // arm without one of them growing a case for it.
        //
        // what the tag is for is that it is **not in any overload set**: unlike an operator, a test is not
        // registered with FunctionRegistry at all, so no call can ever resolve to one and nothing needs a
        // rule saying so.
        //
        // **deliberately not how a test is discovered** - that is AST::Module::tests, a flat list the
        // parser fills, which is why Compiler::TestCase holds no pointer into the tree. So this tag is
        // what a pass reads to tell one apart when it already has the declaration in hand, and the
        // switches it makes total are the reason a pass cannot meet one without having said so
        t_test,

        // declared `static function make(int32 $v) : Box`. a function its type owns and that takes no
        // receiver - so it is the one kind for which `owner_type` is set and `args[0]` is *not* `$this`.
        // read has_receiver(), never is_member(), anywhere that offset matters.
        //
        // **this is why it does not follow the constructor's null owner_type**, which is the other
        // "owned by a type, no $this" shape:
        //
        //  - a constructor is in FunctionRegistry::_by_name under its struct's name. a static is in no
        //    namespace overload set at all, so owner_type is the *only* thing separating `result::ok`
        //    from `option::ok` in AST::mangle_function_name
        //  - AST::enclosing_type_of recovers a constructor's owner from its return type. a static's
        //    return type is not its owner - `result<T, E>::describe() : string` - so without the field
        //    a static could not reach its own type's private members
        //
        // the owner is also what a *call* to one has to carry, and for a reason a method never has:
        // AST::can_instantiate binds an owner's type parameters by unifying `args[0]` against the
        // receiver, and `result<T, E>::ok(T $v)` mentions E nowhere. See FunctionCallExprNode::static_owner
        t_static_method,

        // declared `law name(...) : claim;`. returns `bool`, body is the planted `return <claim>;`, never emitted
        t_law,

        // the `{ ... }` behind a law's claim: a second function over the same parameters, in no overload set
        t_proof,
    };

    class FunctionDeclNode : public Node
    {
    public:
        ECO_AST_NODE_TYPE(n_func_decl);

        std::optional<TokenReference> name_token;

        // where this declaration is *written*, which is what a module's parse passes reconcile on
        // (AST::DeclarationSite). unset for everything the user spelled with a
        // name, where the name token already is that position
        //
        // a constructor needs the two apart: it is named after its struct, so `name_token` is the
        // struct's name token and every constructor of one struct shares it, while each is declared
        // at its own `constructor` keyword. both are real tokens at a fixed index, so the passes
        // agree without anybody appending a throwaway token to the module to obtain an identity
        std::optional<TokenReference> declaration_token;

        std::vector<VarDeclNode*> args;

        // replace the parameter list as a unit. an empty `next` leaves a previous non-empty list
        // in place, so a failed rebuild does not expose `has_receiver() && args.empty()` to ranking
        void replace_args(std::vector<VarDeclNode *> next);

        // this function's own generic type parameters (the T, U in `function name<T, U>(...)`),
        // owned by the collector's TypeParamRegistry. a method of a generic struct shares the
        // struct's declarations rather than copying them, so a substitution built from either
        // list binds the same parameters. cleared on a clone, which is concrete by definition
        std::vector<TypeParamDecl *> type_parameters;

        // one `where` clause: a constraint on a parameter already in scope, judged at the call
        // once that parameter is bound. stored here rather than on the TypeParamDecl, because a
        // method's `T` belongs to the owner and a constraint on `sort` must not become a
        // constraint on every use of the owner
        struct WhereClause
        {
            const TypeParamDecl *param = nullptr;

            // index into this function's type_parameters. the parser stores a clause only
            // when the name is in that list, so the checker does not search and a name that
            // merely happens to be in scope (an associated type, an outer parameter) is
            // refused at the declaration rather than dropped at the call
            size_t index = 0;

            std::vector<ValueType> atoms;
            std::string spelling;
        };

        std::vector<WhereClause> where_clauses;

        // set when this declaration is a *member* function: the type it was declared inside. a
        // method is an ordinary function whose first parameter is `$this`, so this pointer is the
        // only thing that tells the three consumers that need to know:
        //
        //  - the mangler, which appends an owner segment. without it a method `Foo::get()` and a
        //    free `get(Foo& $f)` mangle identically, and since a method is deliberately absent
        //    from the (namespace, name) overload sets, DuplicateFunctionSignature cannot catch it
        //  - diagnostics, which must not count or render the implicit receiver
        //  - the type parameter prefix, paired with inherited_type_param_count below
        //
        // kept on a clone: an instance is still a member of its owner
        ComplexType *owner_type = nullptr;

        // which species this declaration is. kept on a clone: an instance of a destructor is still
        // a destructor. note it is *not* redundant with owner_type - a constructor is a member of
        // its struct in every sense a reader means, but deliberately has a null owner_type because
        // it resolves through the namespace overload set as a free function named after the struct
        MemberKind member_kind = MemberKind::t_free;

        inline bool is_constructor() const {
            return member_kind == MemberKind::t_constructor;
        }

        inline bool is_destructor() const {
            return member_kind == MemberKind::t_destructor;
        }

        inline bool is_init() const {
            return member_kind == MemberKind::t_init;
        }

        inline bool is_operator() const {
            return member_kind == MemberKind::t_operator;
        }

        inline bool is_test() const {
            return member_kind == MemberKind::t_test;
        }

        inline bool is_static_method() const {
            return member_kind == MemberKind::t_static_method;
        }

        inline bool is_law() const {
            return member_kind == MemberKind::t_law;
        }

        inline bool is_proof() const {
            return member_kind == MemberKind::t_proof;
        }

        // checked like any function, and no part of the emitted program
        inline bool is_law_or_proof() const {
            return is_law() || is_proof();
        }

        // a test, law or proof: named by a minted `test$` / `law$` / `proof$` token nobody can write
        inline bool has_unspellable_name() const {
            return is_test() || is_law_or_proof();
        }

        // **the symbol an operator declaration was written with**, recovered from its decorated name.
        //
        // an operator's name token holds `AST::operator_function_name`'s answer - "operator +",
        // "operator prefix !!", "operator []" - because the fixity has to be *in* the name for the
        // overload set to tell a prefix from a suffix. a diagnostic wants the symbol back out of it, and
        // this is the one place that reverses the decoration rather than each message slicing the string
        // its own way
        //
        // the empty string for anything that is not an operator, so a caller that forgot to ask
        // is_operator() first gets nothing to print rather than a misleading fragment
        std::string operator_spelling() const {
            if (!is_operator()) {
                return "";
            }

            const std::string decorated = func_name();
            const size_t last_space = decorated.rfind(' ');

            if (last_space == std::string::npos) {
                return decorated;
            }

            return decorated.substr(last_space + 1);
        }

        inline bool is_member() const {
            return owner_type != nullptr;
        }

        // **is `args[0]` a receiver?** - which is a different question from is_member() ever since a
        // static method existed, and the one every offset must be taken against.
        //
        // is_member() answers "does a type own this declaration", which is what the mangler and the
        // owner's type-parameter prefix want. this answers "did the caller not write args[0]", which is
        // what an argument index, a const-receiver rule and a drop want. they were the same predicate
        // while every owned declaration had a `$this`, and the five sites that read it for the second
        // meaning are the ones a static silently breaks: an off-by-one there is a lost drop, a skipped
        // implicit cast, or a `const function` in a golden nobody wrote
        //
        // deliberately not folded into implicit_arg_count(), which counts a closure's environment too -
        // see the note at AST::access_effect_of, whose receiver rule must not fire for one
        inline bool has_receiver() const {
            // an operator requirement lives on its interface, so it has an owner, and its left
            // operand is still a parameter the author wrote. a receiver is the parameter the
            // caller did not write. reading args[0] as one made `const T&` look like a const
            // method and no file-scope operator could answer it
            return owner_type != nullptr
                && member_kind != MemberKind::t_static_method
                && member_kind != MemberKind::t_operator;
        }

        // **who may call this**, and where it was written to answer that against.
        //
        // one field rather than one per axis, because a declaration only ever sits on one of them and the
        // parser is what knows which: a `private` on a method is `t_owner` and a `private` on a free
        // function is `t_file`. holding both would be two fields that must agree about a declaration that
        // is only one thing
        //
        // there is no carrier for this on the *layout*, the way ComplexType::Property::visibility is the
        // layout-side copy of a property's. There does not have to be: AST::find_member_functions redirects
        // an instantiation through `template_ref`, so what a call site finds for `Box<int32>::hidden()` is
        // the declaration `Box<T>` wrote, flag and all
        Visibility visibility = Visibility::t_public;

        DeclarationOrigin declared_in;

        // the type an `extension` block named, for every member it declares - a free function and an
        // operator included, which have no owner_type. AST::Reach lets an instance see the member
        // wherever that type's module is seen; enclosing_type_of skips an owned one, so its body
        // cannot reach private members
        const ComplexType *extension_of = nullptr;

        // a method declared in an `interface` body: a **requirement**, not an implementation. it is an
        // ordinary member declaration in every other respect - registered through
        // register_member_function, found by find_member_functions, and so callable through a receiver
        // of the interface - but it has no body and no symbol of its own, so nothing may emit or
        // declare one. the three readers are the two loops in TypeLowering::build_function_maps and
        // StmtCodegen::gen_function_decl, exactly the set is_builtin() is skipped in and for the same
        // reason: a `declare` nobody defines fails at link time rather than at the mistake
        //
        // derived from the owner rather than stored as a sixth MemberKind, because a requirement *is*
        // a method - the kind it needs is t_free's method shape, and a second tag would let the two
        // disagree about what the receiver is. defined out of line, ComplexType being incomplete here
        bool is_interface_requirement() const;

        // a requirement with a body: the slot points at its default, the default back at the slot
        FunctionDeclNode *default_decl = nullptr;
        FunctionDeclNode *defaulted_requirement = nullptr;

        bool is_default() const {
            return defaulted_requirement != nullptr;
        }

        // a law written with a body: the law points at its proof, the proof back at the law
        FunctionDeclNode *proof_decl = nullptr;
        FunctionDeclNode *proven_law = nullptr;

        // the interface a law is declared in, the struct whose invariant it is, or the type a conformer
        // wrote this proof in
        ComplexType *law_owner = nullptr;

        // a law the prover mints for a type's invariant: the invariant it is owed for, and the function
        // that owes it, null for the zero value a declaration with no initializer holds
        FunctionDeclNode *owed_invariant = nullptr;
        FunctionDeclNode *invariant_producer = nullptr;

        // a law the prover mints for a type a generic law is read at: this answer of its has a value
        // wherever it is handed one, as the carrier's answer the generic law read does
        FunctionDeclNode *owed_total = nullptr;

        // a law's `verifies` clause, as written: the functions whose bodies it verifies. everything
        // else it reaches is its specification. AST::resolve_law_targets is the reader
        struct LawTarget
        {
            TokenReference token;
            std::vector<std::string> path;
        };

        std::vector<LawTarget> law_targets;

        // a default's hidden `Self`, the last inherited type parameter
        TypeParamDecl *default_self_param() const {
            if (!is_default() || inherited_type_param_count == 0
                || inherited_type_param_count > type_parameters.size()) {
                return nullptr;
            }

            return type_parameters[inherited_type_param_count - 1];
        }

        // the body of a `function(...) { ... }` written as an expression. it is an ordinary declaration
        // in every other respect - hoisted to the file root, mangled, emitted - but it is in no overload
        // set, no name reaches it, and its `args[0]` is the environment its captures live in
        bool is_closure = false;

        // the function this closure literal was written in. AST::enclosing_type_of walks
        // it for the type whose privates (and `self::`) the body may name. not `owner_type`:
        // a closure is not a method. null for a named function, and for a closure at file scope
        FunctionDeclNode *enclosing_function = nullptr;

        // written_implicit_arg_count() plus the hidden `$__caller` slot when `tracks_caller`
        inline size_t implicit_arg_count() const {
            return written_implicit_arg_count() + (tracks_caller ? 1 : 0);
        }

        // the prefix the parser actually prepended: a receiver or a closure environment.
        // `#[caller]`'s `$__caller` is implicit too, but it is not in the written argument
        // list, so bind_arguments copies this many slots from `call.arguments`
        inline size_t written_implicit_arg_count() const {
            return (has_receiver() || is_closure) ? 1 : 0;
        }

        // `$__caller`'s index when `tracks_caller`. equal to written_implicit_arg_count()
        inline size_t caller_arg_index() const {
            return written_implicit_arg_count();
        }

        // the callable type a value of this function has. the environment parameter is *not* part of it:
        // it is how a closure reaches its captures, not something a caller passes or a signature
        // promises, exactly as a method's receiver is absent from `signature_description`
        ValueType callable_type() const {
            return ValueType::make_callable(get_return_type(), written_parameter_types());
        }

        // the C function-pointer type of the same written parameters. `&f` produces this, not a
        // callable: the calling shape is the kind, and the parameters a caller writes stay in one
        // place
        ValueType c_function_type() const {
            return ValueType::make_c_function(get_return_type(), written_parameter_types());
        }

        // the 1-based position a reader would count `args[index]` at. the implicit receiver is not
        // something they wrote, so `argument 1` of a method is its first *written* parameter. one
        // accessor rather than `index + 1 - implicit_arg_count()` at each diagnostic, so a second
        // implicit parameter cannot leave some of them off by one
        inline size_t user_arg_number(size_t index) const {
            return index + 1 - implicit_arg_count();
        }

        // how many leading `type_parameters` entries belong to the *owner* rather than to this
        // function. a method of `Box<T>` written `function map<U>(...)` carries [T, U], because
        // one substitution has to bind both - the owner's T from the receiver argument, its own U
        // from the rest - and TypeSubstitution::positional is positional over this whole list.
        //
        // the split matters in two places: an explicit `$b->map<float64>()` spells only the *own*
        // parameters, and signature_description must not render the owner's. cleared on a clone,
        // which is concrete and carries no parameters at all
        size_t inherited_type_param_count = 0;

        inline size_t own_type_param_count() const {
            return type_parameters.size() - inherited_type_param_count;
        }

        // the mirror of ComplexType::template_ref / instantiation_args, for functions: on an
        // instance created by the monomorphizer these name the template it came from and the
        // concrete types it was instantiated with, in declaration order. empty on a template and
        // on a plain non-generic function
        //
        // load-bearing for the mangled name. `decorated_func_name` mangles the argument types
        // only, so a generic whose parameter appears solely in the *return* type - which is
        // exactly `mem::alloc<T>(usize) : ptr<T>` - produced one symbol for every instantiation.
        // two bodies then landed in one llvm::Function. under opaque pointers every ptr<T>
        // lowers to the same llvm type, so the IR verifier could not even see it
        std::vector<ValueType> instantiation_args;
        FunctionDeclNode *template_ref = nullptr;

        inline bool is_instantiated() const {
            return template_ref != nullptr;
        }

        // an instance's template, anything else itself, as ComplexType::template_or_self
        const FunctionDeclNode *template_or_self() const {
            return template_ref != nullptr ? template_ref : this;
        }

        // interned instances of this template, filled by Monomorphizer::get_or_create_function_instance.
        // a vtable slot is not a call site, so AST::interface_implementations looks the instance up
        // here rather than waiting for a call to mint it. empty on an instance - clone clears it,
        // the same standing instantiation_args and template_ref have
        std::vector<FunctionDeclNode *> instances;

        FunctionDeclNode *instance_for(const std::vector<ValueType> &args) const {
            for (FunctionDeclNode *inst : instances) {
                if (inst != nullptr && inst->instantiation_args == args) {
                    return inst;
                }
            }

            return nullptr;
        }

        // nobody wrote this declaration: the compiler built it from a type's shape. Three producers -
        // the field-wise constructor registered in the declaration pass, and the class deinit and copy
        // constructor synthesized by AST::OwnershipPass.
        //
        // it is the *other* half of what AST::function_emission_kind calls generated, beside
        // `is_instantiated()`. Both mean the same thing where it matters: the definition is a pure
        // function of inputs every build shares, so two units may legitimately both need the symbol and
        // it cannot carry external linkage. Two flags rather than one because they are produced in
        // different phases and answer different questions elsewhere - an instance also has a template to
        // point back at, and this has none
        bool is_implicitly_generated = false;

        // `$copy_inline_array`, set in ensure_inline_array_copy. AST::is_copy_function reads it
        bool is_inline_array_copy = false;

        // author wrote the declaration, compiler wrote the body
        bool body_is_synthesized = false;

        bool has_synthesized_body() const {
            return is_implicitly_generated || body_is_synthesized;
        }

        // `#[inline]`: emit this body into every unit that calls it, rather than once in the unit that
        // declares it. The request is "copy me to the call site's compilation unit", and that is exactly
        // AST::FunctionEmission::t_odr_shared - the same treatment a generic instantiation gets.
        //
        // **it is what keeps cross-module inlining possible without a whole-program merge.** The optimizer
        // can only inline a body it can see; today every unit is linked into one module before the O3
        // pipeline runs, so it sees everything. A build that emits per-module objects instead - which is
        // what an object cache is - hands the optimizer one unit at a time, and then a callee in another
        // module is just a `declare`. Marking it copies the body across, so the inliner has something to
        // work with either way.
        //
        // the ODR obligation that comes with t_odr_shared applies: two copies of this body must be
        // identical, so nothing about it may depend on which unit it was emitted into.
        //
        // deliberately *not* a promise the optimizer has to keep. It is a placement instruction, not
        // `always_inline` - naming it after the outcome rather than the mechanism is what lets the
        // attribute stay honest when the inliner declines.
        bool is_inline = false;

        // `#[caller]`: die/assert/`std::src::caller()` name the call site, and nested `#[caller]`
        // calls forward it. a real implicit `const std::src::location& $__caller` sits after
        // `$this` / `$__env`
        bool tracks_caller = false;

        // `#[echoc::cold]`: never inlined, laid out away from hot code. see AST::compiler_attribute::cold
        bool is_cold = false;

        // `unsafe function`: its caller promises something the compiler cannot check, so a call and a `&name`
        // sit in `unsafe`. says nothing of the body, and is no part of the signature
        bool is_unsafe = false;

        // a law written `axiom`, accepted without proof: AST::law_is_axiom
        bool is_axiom = false;

        // `#[echoc::element]`: answers a borrow into a container's own block. see AST::compiler_attribute::element.
        // never read on its own: AST::hands_out_element is the question
        bool is_marked_element = false;

        // what AST::hands_out_element read off the settled body, or none yet. read from several threads at a time
        // (`Compiler::check_dangling_views`), which can only ever write the same answer. no copy takes it along
        struct ElementAnswer
        {
            ElementAnswer() {};
            ElementAnswer(const ElementAnswer &) {};
            ElementAnswer &operator=(const ElementAnswer &) {
                _kept.store(k_none, std::memory_order_relaxed);
                return *this;
            }

            std::optional<bool> get() const {
                const uint8_t kept = _kept.load(std::memory_order_relaxed);
                return kept == k_none ? std::nullopt : std::optional<bool>(kept == k_yes);
            }

            void keep(bool answer) { _kept.store(answer ? k_yes : k_no, std::memory_order_relaxed); }

        private:
            static constexpr uint8_t k_none = 0;
            static constexpr uint8_t k_no = 1;
            static constexpr uint8_t k_yes = 2;

            std::atomic<uint8_t> _kept = k_none;
        };

        // kept because codegen asks per access
        mutable ElementAnswer element_answer;

        // `law function`: written for laws, never emitted. only a law, a proof, another one or a `law::` step calls it
        bool is_specification = false;

        // a law carrier's answer to one requirement of its parameter's constraint: no body, so a law reads
        // it as a function it knows only through the constraint's laws. AST::law_carrier_of mints it
        bool answers_for_carrier = false;

        // the requirement such an answer stands for, whose interface may say where it is answered
        const FunctionDeclNode *answered_requirement = nullptr;

        // `#[deprecated]` / `#[deprecated: "std::fs::readfile"]`. TypeChecker warns at each call.
        // engaged empty is the bare form; a non-empty string is the replacement. stored rather than
        // re-read off the attribute so an instance still warns
        std::optional<std::string> deprecated_replacement;

        // `#[available: "0.4"]`: the version that added this function. a program supporting an older
        // framework imports it weakly and may call it only where `available()` said so. empty is always there
        FrameworkVersion available_since;

        // `#[spi]`: the framework's system interface (ComplexType::is_spi)
        bool is_spi = false;

        TypeNode *return_type = nullptr;
        Namespace *ast_namespace = nullptr;
        ScopeNode *body = nullptr;

        // how far this body has got. a template stays t_open - nothing runs there. an instance
        // starts t_open; ownership writes t_ready before the walk (so a re-entry does not walk
        // twice) then t_owned after. a lowering that mints into t_owned is an assert. AST::RegionState
        RegionState region_state = RegionState::t_open;

        // last pending walk of this body said no. T& callers skip the re-walk; t_owned already
        // skips. a clone resets it with region_state
        bool body_concrete = false;

        // **no semantic pass walks this body this build** - AST::body_is_dormant. written once, before
        // the passes, by AST::mark_dormant_bodies; a clone resets it
        bool body_dormant = false;

        // the image of a framework no law of this run may look into defines it. AST::UnseenCode is the one
        // writer, and took `body` away with it
        bool body_unseen = false;

        // `$this` paths this method moved and did not fill. empty after t_owned is a getter.
        // a clone resets it with region_state. BodyPending waits on t_owned for a method body
        std::vector<std::vector<std::string>> receiver_consumed_paths;

        // bind/settle still walk a t_owned body: ownership mints drop calls then marks t_owned, and
        // the next round instantiates them. once a live_calls walk of a t_owned body finds no
        // generic-decl and no non-terminal call, later rounds skip it. a clone resets this
        // with region_state
        bool live_calls_pending = true;

        // settled, and the rewriter changed nothing last round: later rounds skip it
        bool operators_quiet = false;

        // settled, and literal typing changed nothing last round: later rounds skip it
        bool literals_quiet = false;

        // settled, and the last cast walk left no written cast undecided: later rounds skip it
        bool casts_quiet = false;

        // the list of attributes that are attached to this function
        AttributeList attributes;

        // the `/** ... */` immediately preceding this declaration, original text, or empty
        std::string doc_comment;

        // A function can be marked as intrinsic, meaning it is implemented in the compiler
        // the string represents the name of the intrinsic function to be called
        // those function must be mapped by the compiler, unknown intrinsic functions will
        // result in a compile error
        std::optional<std::string> intrinsic;

        // declared inside an `extern { }` block: the function lives in another object file and
        // this is the raw symbol to link against. it bypasses name mangling entirely - the whole
        // point is that `malloc` is spelled `malloc` in the symbol table - so an extern
        // declaration is necessarily non-generic and bodyless, both of which the parser enforces
        std::optional<std::string> extern_symbol;

        inline bool is_extern() const {
            return extern_symbol.has_value();
        }

        // dlsym name of an extern-interface requirement. default is the Echo
        // name; `function sqlite3_open as open(...)` stores the C symbol here.
        // not `extern_symbol`: that field makes function_emission_kind
        // t_extern_symbol and drops the forwarder body. absent means not a requirement
        std::optional<std::string> abi_link_name;

        const std::string &requirement_link_name() const {
            assert(abi_link_name.has_value() && "a requirement's link name is set when it is parsed");
            return *abi_link_name;
        }

        // `#[export]` / `#[export: "name"]`: this function's symbol is the raw unmangled name
        // (default: its own unqualified name), C ABI. on a wasm row it is also in the module's
        // export section
        std::optional<std::string> export_name;

        // marked `#[echoc::builtin: size_of]`: the compiler answers a call to this function directly
        // instead of emitting one. distinct from `intrinsic`, which names an *LLVM* intrinsic and
        // therefore still produces an llvm::Function - a builtin has no symbol at all, and its
        // call sites fold to a constant. the type it is asking about arrives in instantiation_args
        std::optional<std::string> builtin;

        inline bool is_builtin() const {
            return builtin.has_value();
        }

        FunctionDeclNode() {};
        FunctionDeclNode(TokenReference name_token) :
            name_token(name_token)
        {};

        // for a declaration whose name is written somewhere other than where it is declared - a
        // constructor, which is named after its struct. TokenReference holds a reference, so the
        // members are not assignable after the fact
        FunctionDeclNode(TokenReference name_token, TokenReference declaration_token) :
            name_token(name_token),
            declaration_token(declaration_token)
        {};

        ~FunctionDeclNode() {};

        inline bool is_anonymous() const {
            return !name_token.has_value();
        }

        // the token that identifies this declaration: where it is written, which is its own
        // `declaration_token` when it has one and its name token otherwise. only valid when the
        // declaration is not anonymous
        inline const TokenReference &declaration_site_token() const {
            return declaration_token.has_value() ? declaration_token.value() : name_token.value();
        }

        inline bool is_generic() const {
            return !type_parameters.empty();
        }

        inline size_t type_parameter_count() const {
            return type_parameters.size();
        }

        const std::string func_name() const {
            if (name_token.has_value()) {
                return name_token.value().value();
            }

            return "[anonymous]";
        }

        // the declared parameter types, in order - the half of the signature overload resolution
        // keys on. a parameter with no resolved type contributes an unknown, which the matcher
        // reads as "says nothing" rather than as a mismatch
        // the declared type of one parameter, unknown when it has none yet. the single spelling of
        // "what type does this parameter have", so a caller comparing one parameter does not have
        // to materialize the whole vector to get the same answer
        inline ValueType parameter_type(size_t index) const {
            if (index >= args.size() || args[index] == nullptr) {
                return ValueType::make_unknown();
            }
            return args[index]->has_type() ? args[index]->type() : ValueType::make_unknown();
        }

        inline std::vector<ValueType> parameter_types() const {
            std::vector<ValueType> types;
            types.reserve(args.size());
            for (size_t i = 0; i < args.size(); i++) {
                types.push_back(parameter_type(i));
            }
            return types;
        }

        // the signature as a reader wrote it - `a::foo(int32, float64)`. for diagnostics only;
        // the symbol-table identity is decorated_func_name()
        const std::string signature_description() const;

        // one fragment per written parameter, `"?"` for a hole `parse_parameter_list` left so
        // arity survived recovery. signature_description joins these. LSP signature help starts
        // from the same fragments and adds an unlabelled `$name` - that is the editor naming the
        // argument the cursor is in, not a second spelling of the type
        std::vector<std::string> written_parameter_spellings() const;

        // returns the decorated function name as it would appear in the symbol table
        // this is the name that is used to uniquely identify the function aka the mangled name
        const std::string decorated_func_name() const;

        const std::string namespaced_func_name() const;

        const std::string get_return_type_description() {
            if (return_type) {
                return return_type->node_description();
            }

            return "void";
        }

        const ValueType get_return_type() const {
            if (return_type) {
                return return_type->type;
            }

            return ValueType::void_type();
        }

        const std::string node_description() override;

        void accept(Visitor &visitor) override {
            visitor.visitFunctionDecl(*this);
        }

        Node *clone(CloneContext &cc) const override;

    private:
        // which parameters a caller writes, folded once so callable_type and c_function_type
        // cannot drift about the implicit prefix
        std::vector<ValueType> written_parameter_types() const {
            std::vector<ValueType> params;
            for (size_t i = implicit_arg_count(); i < args.size(); i++) {
                params.push_back(parameter_type(i));
            }
            return params;
        }

    };
};

#endif
