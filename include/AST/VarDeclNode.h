#ifndef VARDECLNODE_H
#define VARDECLNODE_H

#pragma once

#include "AST/ASTAccess.h"
#include "AST/ASTNode.h"
#include "AST/ASTValueType.h"
#include "AST/AttributeNode.h"
#include "Lexer.h"
#include "AST/TypeNode.h"

namespace AST
{
    class ExprNode;
    class FunctionDeclNode;

    class VarDeclNode : public Node
    {
        // node that declared the type of this variable
        TypeNode *_type_node;

        VarDeclNode *points_to = nullptr;

    public:

        TokenReference token_varname;


        // the expression that initializes this variable
        ExprNode *init_expr = nullptr;

        // the name of variable without the $ prefix
        std::string symbol_name;

        // written `mv Buffer $items`: this *parameter* takes ownership of its argument, so a caller
        // handing it a place has to say `mv` at the call site. always false for a local, which owns
        // whatever it is initialised with either way
        //
        // deliberately here and not on the ValueType. that struct is the interning identity for
        // TypeRegistry and for the monomorphizer's instance cache, so a flag on it would fork every
        // owning type in two and make `Buffer` and `mv Buffer` distinct types. the consequence is
        // that `consume(mv Buffer)` and `consume(Buffer)` mangle identically and collide as a
        // DuplicateFunctionSignature - which is correct: `mv` is a contract about the argument, not
        // a distinction a call can be resolved on
        bool takes_ownership = false;

        // written `read slice<T> $src`, `inout array<T>& $dst`, `out T& $slot`: what this *parameter*
        // does to the storage its argument names, for the duration of the call.
        //
        // an ordinary local leaves it `t_none` - it accesses its own storage and has nothing to
        // promise anyone about it. the one local that does not is a constructor's `$this`, which
        // arrives holding nothing and owes the body an initialized value: `t_out` said about a
        // declaration rather than about an argument, because a constructor has no receiver parameter
        //
        // here rather than on the ValueType for takes_ownership's reason above, and read through
        // AST::access_effect_of rather than directly - a receiver's effect is not written on it, so
        // the field alone is only half the answer
        AccessEffect access_effect = AccessEffect::t_none;

        // written `private ptr<T> $data;` or `internal int32 $kind;` on a struct property. `t_owner`
        // is the declaring type, `t_module` is this module and no further, `t_public` is the default.
        //
        // **it is not decoration and not a style rule - it is what makes an invariant an invariant.**
        // `mem::buffer<T>` claims that exactly one value names its allocation, and until this existed
        // that claim was a convention: `$b->data:$ = $a->data;` built a second owner by hand, so
        // "two live buffers are two allocations" was something the standard library kept rather than
        // something the compiler knew.
        //
        // only ever meaningful on a *property*. a local has no outside to be hidden from
        Visibility visibility = Visibility::t_public;

        bool is_private() const {
            return visibility == Visibility::t_owner;
        }

        // written `constructor(public int32 $x)`: this *parameter* also declares a property.
        // the token rather than a bool, so a refusal points at the modifier. empty on a
        // minted field, a body-declared field, a local, and an ordinary parameter
        std::optional<TokenReference> visibility_token;

        bool promotes_property() const {
            return visibility_token.has_value();
        }

        // the property node AST::publish_promoted_property minted from a constructor
        // parameter. a later constructor may promote the same name if type and visibility
        // match; a body-declared field of that name is a duplicate even when they do
        bool from_constructor_promotion = false;

        // where the `static` was written, on the same "present *is* the modifier" terms as a function's.
        // the token rather than a bool, so a refusal points at the modifier rather than at the name
        //
        // **this declares storage the type owns rather than storage each value carries**, so a static
        // property is not in ComplexType's layout at all - it has no offset, no index, and no part in a
        // field-wise constructor or a copy. what it has is one global per (type, property), which is
        // Compiler::LLVM::StaticStorageCodegen's business
        //
        // only ever true of a *property*: a local's storage is its frame's, which is the one thing
        // `static` would be saying otherwise, and Parser::parse_scope refuses one
        std::optional<TokenReference> static_token;

        bool is_static() const { return static_token.has_value(); }

        // written `guard T $x = <nullable> else {...}`: this declaration's initializer is one level more
        // *nullable* than the declaration is, because the statement around it tests the value and only
        // binds on the path where it was there
        //
        // so the ordinary "does the initializer fit the declared type" rule does not apply, and the one
        // check that has to know is AST::TypeChecker's - which would otherwise report exactly the
        // conversion the guard exists to perform. everything else about the declaration is ordinary: it is
        // a local in the enclosing scope, the ownership pass makes it an owner, and it is dropped at the
        // scope's end like any other. that is the whole reason this is one bit rather than a second kind
        // of declaration
        //
        // here rather than on the ValueType for takes_ownership's reason above: it is a fact about *this
        // declaration*, not a distinction two types could be told apart by
        bool binds_unwrapped = false;

        // a collection-literal hoist `$__litN`. last mention is a handover even off `return`:
        // the temp dies with the statement, so a by-value argument takes it rather than a copy
        bool statement_temp = false;

        // how many of the statements after this one write the elements of the `T[N]` literal it was
        // declared with. 0 for every other declaration
        size_t literal_fills = 0;

        // it was written with an initializer that did not parse, which has a diagnostic of its own
        bool initializer_refused = false;

        // `Node $n = Node(&$n);`: the initializer is handed the storage it fills, so that is zeroed first
        bool lent_to_its_initializer = false;

        // a law's `given` premise, planted as a local ahead of the claim. AST::law_statement_of reads it
        bool law_premise = false;

        // the function whose body declared this local. null at file scope, and on a property.
        // parameters point at the function too; `is_function_local` still excludes them via args.
        // rebound on clone, same as FunctionDeclNode::enclosing_function
        FunctionDeclNode *declaring_function = nullptr;

        // a `match` subject standing where the statement may not reach it: the `bool` local that is true
        // once this one was made, and that its teardown asks. written by AST::OwnershipPass
        VarDeclNode *made_flag = nullptr;

        // written `forEvent: string $name`: the call site must use `forEvent:`, not `$name:` and not
        // a positional. empty means the parameter may be positional or `$name:`.
        //
        // a label is part of the callee's external shape - it participates in overload identity and
        // in the mangled name - where the `$name` does not, except as an optional named-arg filter
        std::optional<TokenReference> label_token;

        // written `construct M $value`: the arguments at the call construct `M`, and this parameter
        // receives the value. here rather than on the ValueType for takes_ownership's reason: the
        // ABI is still `M`, so `meta(construct M)` and `meta(M)` collide as DuplicateFunctionSignature.
        // a label on this parameter opens the gather (`once: construct T`) rather than filling one slot
        bool constructs_in_place = false;

        // the attributes written ahead of this property. empty on a local: only a type body
        // drains onto a VarDeclNode
        AttributeList attributes;

        // the `/** ... */` immediately preceding this declaration, original text, or empty
        std::string doc_comment;

        bool has_label() const {
            return label_token.has_value();
        }

        const std::string label() const {
            return label_token.has_value() ? label_token->value() : "";
        }

        VarDeclNode(TokenReference token_varname, TypeNode *type) :
            _type_node(type), token_varname(token_varname)
        {
            symbol_name = token_varname.value().substr(1);
        };

        ~VarDeclNode() {};

        ECO_AST_NODE_TYPE(n_vardecl);

        const std::string &name_full() const {
            return token_varname.value();
        }

        const std::string &name() const {
            return symbol_name;
        }

        inline TypeNode *type_node() const {
            assert(_type_node != nullptr && "type node is null");
            return _type_node;
        }

        // same as type_node but can won't assert if the type is not set
        inline TypeNode *optional_type_node() const {
            return _type_node;
        }

        inline ValueType type() const {
            return _type_node->type;
        }

        inline bool has_type() const {
            return _type_node != nullptr;
        }

        void set_type_node(TypeNode *type) {
            _type_node = type;
        }

        const std::string node_description() override;

        void accept(Visitor &visitor) override {
            visitor.visitVarDecl(*this);
        }

        Node *clone(CloneContext &cc) const override;

    private:

    };
};

#endif
