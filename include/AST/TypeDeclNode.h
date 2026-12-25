#ifndef TYPEDECLNODE_H
#define TYPEDECLNODE_H

#pragma once

#include "AST/ASTNode.h"
#include "AST/ASTNamespace.h"
#include "Token.h"
#include "AST/ASTValueType.h"
#include "AST/ASTVisibility.h"
#include "AST/AttributeNode.h"

namespace AST
{
    class TypeDeclNode : public Node
    {
    public:
        ECO_AST_NODE_TYPE(n_type_decl);

        Namespace *ast_namespace = nullptr;

        std::optional<TokenReference> name_token;

        // the attributes written ahead of this declaration, the same list a function carries. `core` is
        // the only one read today
        AttributeList attributes;

        // the `/** ... */` immediately preceding this declaration, original text, or empty
        std::string doc_comment;

        // `unsafe law <law> '<reason>';`: an inherited law this conformer accepts without a proof
        struct LawWaiver
        {
            TokenReference token;
            std::string law;
            std::string reason;
        };

        std::vector<LawWaiver> law_waivers;

        // `axiom <type> : law::<model>;`: what a law reads this type as. read through AST::ContainerModels
        struct LawModel
        {
            TokenReference token;
            ValueType interface;
        };

        std::optional<LawModel> law_model;

        // who may name this type lives on the **layout**, not here - see ComplexType::visibility. an
        // instantiation has a layout and no declaration node, and a constructor call names a type without
        // spelling it in type position, so both of those questions have to be answerable without this node

        TypeDeclNode(TokenReference name_token, ComplexTypeKind kind = ComplexTypeKind::t_struct) :
            name_token(name_token)
        {
            _complex_type = ComplexType(name_token.value());
            _complex_type.kind = kind;
            _complex_type.declaration = this;
        };

        ~TypeDeclNode() {};

        // assigns the declaring namespace. the complex type has to learn it too, so its mangled
        // name and description can be fully qualified - always set it through here
        void set_namespace(Namespace *ns) {
            ast_namespace = ns;
            _complex_type.ast_namespace = ns;
        }

        // the token this struct is declared at. every parse pass walks identical token indices, so the
        // position a declaration is *written* at identifies it - which the name cannot, because the
        // name is exactly what two declarations of the same struct share. the same identity
        // FunctionRegistry keys a function's declaration site on
        const TokenReference &declaration_site_token() const {
            return name_token.value();
        }

        bool is_declared_at(const TokenReference &token) const {
            return name_token.has_value()
                && token.belongs_to(name_token->get_collection_ref())
                && token.get_handle() == name_token->get_handle();
        }

        const std::string type_name() const;

        const std::string namespaced_type_name() const;

        const std::string node_description() override;

        // computed rather than stored. a stored ValueType would have to point at the embedded
        // _complex_type, and CloneContext::shallow copy-constructs this node - so the copy's stored
        // type would point at the *original's* layout until something rebuilt it by hand, which is
        // the hazard this avoids. there is nothing to keep in sync if there is nothing stored
        ValueType value_type() const {
            return ValueType::make_complex(const_cast<ComplexType *>(&_complex_type));
        }

        ComplexTypeKind kind() const {
            return _complex_type.kind;
        }

        bool is_class() const {
            return _complex_type.is_class_kind();
        }

        // the embedded complex type, which owns this struct's generic type parameters (the T, U
        // in `struct Foo<T, U>`). exposed so the parser's declaring step can install them
        ComplexType &complex_type() {
            return _complex_type;
        }

        // the read-only half, for a consumer that only wants to *ask* the layout something - codegen
        // naming the typeinfo global from mangled_token() is the caller. it goes through here rather
        // than through value_type().get_complex_type(), which const_casts to hand back a mutable
        // pointer and so says the opposite of what such a caller means
        const ComplexType &complex_type() const {
            return _complex_type;
        }

        const std::vector<TypeParamDecl *> &type_parameters() const {
            return _complex_type.type_parameters;
        }

        bool is_generic() const {
            return _complex_type.is_generic();
        }

        void accept(Visitor &visitor) override {
            visitor.visit_type_decl(*this);
        }

        Node *clone(CloneContext &cc) const override;

        // one slot per name. a second append overwrites ComplexType's map and leaves this list
        // holding both, so seating (linear) and codegen (map) would name different fields
        void add_property(VarDeclNode *property);

        VarDeclNode *property_named(const std::string &name) const;

        const std::vector<VarDeclNode *> &properties() const {
            return _properties;
        }

        // the member functions declared in this struct's body. unlike properties, which this node
        // keeps as VarDeclNodes alongside the ComplexType's flattened layout, a method is the same
        // pointer in both places - so it is stored once, on the type. the type is what a receiver
        // names, and an instantiation has a ComplexType but no TypeDeclNode of its own
        // FunctionRegistry::register_member_function is what appends
        const std::vector<FunctionDeclNode *> &methods() const {
            return _complex_type.methods();
        }

        // the constructors the user wrote, in declaration order. a constructor is a free function
        // named after the struct rather than a member, so it is not in _complex_type - but the
        // struct still has to know its own, because that is what the synthesized constructor's
        // suppression rule compares against. never cleared between parse passes: the passes
        // reconcile on the declaration site, so a second pass finds the same node
        void add_constructor(FunctionDeclNode *constructor) {
            _constructors.push_back(constructor);
        }

        const std::vector<FunctionDeclNode *> &constructors() const {
            return _constructors;
        }

        // the synthesized constructor, or null until it is built. kept apart from the user's own so
        // the suppression rule cannot compare it against itself. memberwise, or absent when a
        // constructor was written - see AST::synthesized_constructor_kind
        void set_synthesized_constructor(FunctionDeclNode *constructor) {
            _synthesized_constructor = constructor;
        }

        FunctionDeclNode *synthesized_constructor() const {
            return _synthesized_constructor;
        }

        FunctionDeclNode *type_init() const {
            return _complex_type.type_init();
        }

        // prepend_property_defaults sets this when it actually seats a clone, and synthesize_constructor
        // sets it when a memberwise parameter shared a field default. consume_property_defaults
        // reads it and nothing else - a constructor existing is not the same question (a bodyless
        // user ctor never cloned, a copy-only type never cloned)
        bool defaults_cloned() const {
            return _defaults_cloned;
        }

        void note_defaults_cloned() {
            _defaults_cloned = true;
        }

        // whether some pass has already taken this struct's properties. the body is walked in both
        // parse passes with the same code - so the two cannot disagree about where a property ends,
        // and a generic application in a property type is re-interned once every template layout is
        // complete - but only the first walk may *keep* what it parsed, or the layout is doubled
        //
        // a flag on the node rather than a check on the pass, so that a struct the declaration pass
        // never reached (error recovery skipped past it) is still collected by the body pass instead
        // of ending up with an empty layout
        bool members_collected() const {
            return _members_collected;
        }

        void mark_members_collected() {
            _members_collected = true;
        }

    private:
        ComplexType _complex_type;
        std::vector<VarDeclNode *> _properties;
        std::vector<FunctionDeclNode *> _constructors;
        FunctionDeclNode *_synthesized_constructor = nullptr;
        bool _defaults_cloned = false;
        bool _members_collected = false;
    };
};

#endif
