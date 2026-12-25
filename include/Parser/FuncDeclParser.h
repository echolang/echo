#ifndef FUNCDECLPARSER_H
#define FUNCDECLPARSER_H

#pragma once

#include "AST/ASTAttributes.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/ASTContext.h"
#include "AST/FunctionDeclNode.h"
#include "Parser/ParserPayload.h"
#include "Parser/VisibilityParser.h"
#include "Token.h"

#include <optional>
#include <vector>

namespace AST
{
    class ClosureExprNode;
    class TypeDeclNode;
    class TypeNode;
};

namespace Parser
{
    // move staged attributes onto `into`, checking they may sit on `site`
    void drain_attributes(Payload &payload, AST::AttributeList &into, AST::AttributeSite site);

    // drain without attaching, so they do not land on the next declaration
    void discard_attributes(Payload &payload);

    void check_attribute_site(Payload &payload, const AST::AttributeNode &attribute, AST::AttributeSite site);

    // if a `/** ... */` sits immediately before the current token, copy its text onto
    // `payload.pending_doc`. a second call while one is already pending is a no-op, which is
    // what lets an attribute then a function share one block
    void take_leading_doc(Payload &payload);

    // take_leading_doc, then hand the pending text to the caller and clear it
    std::string take_pending_doc(Payload &payload);

    // publishes every marker a member declaration's attributes state about it, or reports why the
    // declaration cannot carry one.
    //
    // the one list of "what does an attribute publish about a member", so a second marker - whatever
    // default arguments will bring - is added here and reaches the method, constructor and destructor sites at
    // once instead of being remembered at three. the drain stays at each site, because a declaration
    // reads `#[intrinsic]`/`#[builtin]` off its own list before it gets here
    void publish_declaration_markers(
        Payload &payload,
        AST::FunctionDeclNode *funcdecl,
        AST::TypeDeclNode *owner_struct,
        const TokenReference &nametoken
    );

    // publishes `#[implicit]` on `owner_struct`, or reports why the declaration cannot carry it.
    //
    // two shapes, one slot: a parameterless method is outbound (this type becomes the return type);
    // a static of one by-value parameter is inbound (the parameter becomes this type). the one owner of the
    // marker: what it means, which shapes are refused, and how each refusal reads. every declaration
    // that can be written with one reaches it through publish_declaration_markers - a free function
    // and a constructor or destructor only so that they can be told they cannot be one, which is a
    // diagnostic no method-only helper could ever report
    //
    // a second fact about an *already-registered* declaration, so it is called after registration and
    // deliberately not on FunctionRegistry: all three registrars return early on the body pass, and a
    // fourth would publish in whichever pass happened to claim the declaration site first
    void publish_implicit_conversion(
        Payload &payload,
        AST::FunctionDeclNode *funcdecl,
        AST::TypeDeclNode *owner_struct,
        const TokenReference &nametoken
    );

    // which grammar a `function` declaration is being read under. an extern declaration accepts
    // the `function <c_symbol> as <echo_name>(...)` renaming spelling and must be bodyless;
    // everything else about the signature is parsed by the same code, so the two forms cannot
    // drift apart
    enum class FuncDeclKind
    {
        t_normal,
        t_extern,
        // an extern-interface requirement: accepts `function <symbol> as <name>(...)`
        // like t_extern, stores the C name on abi_link_name, and still takes a
        // planted body later
        t_requirement,
    };

    // whether the body is parsed or left for the body pass is read off `payload.pass`.
    //
    // `visibility` is what the dispatch that reached this declaration already consumed - see
    // MemberModifiers on why that one modifier arrives from outside while `const` does not. **required**,
    // and deliberately: VisibilityPrefix's own default is `t_public`, which is the position's answer for a
    // member and the opposite of it for a top-level declaration - so a caller that omitted one would
    // silently export what its author scoped to a module
    AST::FunctionDeclNode *parse_funcdecl(
        Payload &payload,
        FuncDeclKind kind,
        VisibilityPrefix visibility,
        const std::vector<AST::AttributeNode *> *block_attributes = nullptr
    );

    // consumes a declaration's body from its first token: either a braced body or the bare `;` of a
    // declaration that has none. the one place that knows how a declaration body is skipped, shared by
    // the pass that does not read member bodies and by the recovery for a refused `function`
    //
    // brace-depth aware rather than token-by-token, because a body's closing brace would otherwise read
    // as the end of the enclosing scope - silently truncating a struct and losing every member written
    // after it, or resuming *inside* a body full of semicolons and reporting a cascade of nonsense
    void skip_declaration_body(Payload &payload);

    // recovery for a `function` this parser has decided not to read: past its signature and its whole
    // body. **the recovery every declaration-level refusal owes**, because Cursor::try_skip_to_next_statement
    // stops at the first `;` or `}` and a body is full of both - so it resumes *inside* the body it meant
    // to skip, and leaves that body's closing brace to be reported against whatever comes next
    //
    // named here rather than kept private to FuncDeclParser.cpp because a refused closure is the same
    // shape and the same problem, and a second copy of the skip is a second answer to where a body ends
    void skip_refused_function(Payload &payload);

    // does a `function` *declaration* start here? the keyword alone no longer answers it: `function`
    // introduces three different things, told apart by the one token after it -
    //
    //   function <ident> (...)   a declaration
    //   function <word>  (...)   a declaration whose name is reserved - parse_funcdecl refuses it
    //   function < ... >         the callable type `function<R(P...)>`
    //   function ( ... ) { }     a closure literal, an expression
    //
    // the sole owner of that question, so the statement dispatch, the declaration-surface walk and the
    // struct member walk cannot come to three different answers. a reserved word has to count as a
    // declaration so the member walk does not recover as if `function` had not been seen
    bool starts_funcdecl(Parser::Cursor &cursor);

    // the two members that are contextual words. `init` is one only ahead of a body or a misspelled signature
    bool starts_constructor(const Parser::Cursor &cursor);
    bool starts_init(const Parser::Cursor &cursor);

    // how many tokens stand ahead of `function` here: a contextual `law`, then `static`, `const` and `unsafe` in any order
    size_t function_modifier_length(const Parser::Cursor &cursor);

    // does a closure literal start here? `function (` or `function [` - the third of the three things
    // the keyword introduces, and the only one that is an expression. `[` is the optional capture
    // list (`function[mv $x]()` / `function[$x]()` / `function[]()`), unambiguous against
    // `function<...>` and `function ident`
    bool starts_closure_literal(Parser::Cursor &cursor);

    // `function(int32 $a) : int32 { ... }` in a value position, optionally with a capture list
    // between the keyword and the parameter list: `function[mv $buf]()` / `function[$n]()` /
    // `function[]()`. Parser::parse_capture_list owns the list; Parser::capture_variable owns
    // what a body read of an enclosing local becomes
    //
    // the same machinery a declaration uses - one parameter list parser, one body parser - over an
    // *anonymous* declaration that is hoisted to the file root and entered in no overload set. its
    // `args[0]` is the environment its captures will live in, exactly the way a method's is its receiver
    AST::ClosureExprNode *parse_closure_literal(Payload &payload);

    // **does `(params) => expr` start here?** the shorthand closure, a planted return of one
    // expression. snapshot/restore, same idiom as starts_vardecl: grouping `(1 + 2)` and
    // `($x)` fail the scan, and a `$name` without a type still matches so `($a) =>` is a
    // closure that then reports ParameterNeedsType rather than grouping plus unexpected `=>`
    //
    // two predicates, two first tokens: starts_closure_literal is `function (` / `function [`.
    // asked before the grouping arm in parse_prefix_unary, which otherwise consumes `(`
    bool starts_arrow_closure(Parser::Cursor &cursor);

    // `(int32 $a) => $a + 1`. no capture list: `[` at expression start is a collection
    // literal, so `function[mv $x]()` stays the closed / mv form. implicit copy capture
    // still works. `expected_type` dest-types the return when it is a callable
    AST::ClosureExprNode *parse_arrow_closure(Payload &payload, AST::TypeNode *expected_type = nullptr);

    // parses a function's body into `decl->body`. `scope` is the parameter frame the body is
    // pushed under, so a parameter resolves through it
    //
    // shared by parse_funcdecl, parse_closure_literal and parse_arrow_closure. a closure hands
    // itself in, so a read of an enclosing local in the body is a capture rather than an error.
    // `arrow` is the `=>` of a shorthand: one planted return of parse_expr, no braces. everything
    // else - the function-boundary marker, the return-type and body frames - is one body of code
    //
    // answers false when a brace is missing, having reported it and recovered
    bool parse_function_body(
        Payload &payload,
        AST::FunctionDeclNode &decl,
        AST::ScopeNode &scope,
        AST::ClosureExprNode *closure = nullptr,
        std::optional<TokenReference> arrow = std::nullopt
    );

    // **does an access effect start here, and which one?** `read` / `inout` / `out` at the head of a
    // parameter, answered in two tokens.
    //
    // these are *contextual* - matched as identifiers, with no entry in the lexer - and that is the
    // whole of why they cost nothing. an Echo keyword is global and word-boundary checked, so a real
    // `t_read` would make `$file->read()` unspellable in every program ever written, to buy a
    // distinction only a parameter list has ever needed.
    //
    // the second token is what disambiguates: a parameter is `<type> $name`, so an identifier
    // followed by a `$name` is the *type* of that parameter and never an effect. `read $x` therefore
    // stays a parameter of type `read`, and `read slice<T> $src` is a read access over a slice
    //
    // `mv` is deliberately not here: it is a real keyword already, it is read one line away, and
    // giving it a second reader would be two answers to which token said `take`
    bool starts_access_effect(Parser::Cursor &cursor, AST::AccessEffect &effect);

    // **does `construct` start here?** same contextual rule as an access effect: an identifier
    // followed by `$name` is the type `construct`, and `construct M $value` is the parameter mode.
    // not a keyword - `construct` as a function or type name stays legal
    bool starts_construct_param(Parser::Cursor &cursor);

    // what kind of parameter list this is. a constructor is the one that may promote a
    // visibility word into a field; every other list consumes a written modifier and refuses it
    // so the two passes stay on the same tokens
    enum class ParameterListKind
    {
        t_ordinary,
        t_constructor,
    };

    // `closing` is what encloses the list, and the only caller that does not want a parenthesis is
    // an index operator's `[usize $i]` - a parameter list in every other respect, so it is this
    // function with one token changed rather than a second walk that would drift the way the two
    // copies did
    struct ParameterListOptions
    {
        Token::Type closing = Token::Type::t_close_paren;
        ParameterListKind kind = ParameterListKind::t_ordinary;
        // whether the caller keeps this parse. unset is a declaration reconciled by its site, which
        // keeps the body pass's list. a discarded parse keeps its defaults' closures off the file
        // root and out of the arena
        std::optional<bool> kept;
    };

    // reads a parameter list up to and *including* its closing token, appending each parameter to
    // `args` and declaring it in `into`. the cursor must already be past the opening one
    //
    // writes the destination vector, never `decl.args` - the live declaration is only replaced once
    // the rebuilt list is complete, so ranking never sees `has_receiver() && args.empty()`
    //
    // shared with the struct parser's `constructor(...)`, which is an ordinary declaration in every
    // respect the signature is concerned with. a copy in each parser would drift in how they recover
    //
    // answers false when the list runs off the end of the file, having reported that at `report_at`
    // and recovered: there is no partial parameter list worth carrying on with, because the arity is
    // what a call resolves against
    bool parse_parameter_list(
        Payload &payload,
        std::vector<AST::VarDeclNode *> &args,
        AST::ScopeNode &into,
        const TokenReference &report_at,
        ParameterListOptions options = {}
    );

    // prepends an implicit parameter - one the caller never writes - to `args`, named `name` and typed
    // `type_node`, and declares it in `into` so it resolves exactly as any other parameter does
    //
    // a *parameter* rather than something codegen conjures, which is what makes a method and a closure
    // ordinary functions: mangling, cloning, the pointer adjuster and codegen all handle them with no
    // special case. the two kinds - a receiver and an environment - sit in the same slot and are counted
    // back out by the same `implicit_arg_count()`, so they are pushed by the same code
    void push_implicit_param(
        Payload &payload,
        std::vector<AST::VarDeclNode *> &args,
        AST::ScopeNode &into,
        const std::string &name,
        AST::TypeNode *type_node,
        const TokenReference &at
    );

    // **the modifiers written ahead of `function`.** one bundle, so a modifier is a field added here rather
    // than a second parameter threaded through parse_funcdecl and everything it hands the declaration to.
    //
    // the two are read at two moments, and that split is deliberate rather than an inconsistency. `const`
    // is read *here*, by parse_funcdecl's own scan, because it belongs to the `function` grammar - only a
    // function has a receiver to make const. Visibility is read by Parser::parse_visibility_prefix
    // *before* the dispatch that decided this was a function at all, because `public const int32 $x;`,
    // `public const MAX = 5;` and `public const function f()` are three different declarations and the four
    // predicates that tell them apart all scan from the head of the statement
    struct MemberModifiers
    {
        // who may name it, already narrowed to Visibility::t_owner if this is a member - the position that
        // decided it is a place this parser no longer knows it was in
        VisibilityPrefix visibility;

        // where the `const` was written, so a refusal points at the modifier rather than at the name.
        // present *is* the modifier - a separate bool beside it would be a second carrier of one fact,
        // and the site that words the refusal reads the token through a `.value()` the bool does not
        // guard
        std::optional<TokenReference> const_token;

        // where the `static` was written, on the same "present *is* the modifier" terms as `const`
        // above. the two are mutually exclusive and parse_funcdecl refuses the pair: `const` says what
        // the receiver may do and a static has none, so `const static function` asks a question about
        // a parameter that is not there
        std::optional<TokenReference> static_token;

        // where the `law` was written: only a law calls the function, and no program holds it
        std::optional<TokenReference> law_token;

        // where the `unsafe` was written: FunctionDeclNode::is_unsafe
        std::optional<TokenReference> unsafe_token;

        // `const function get() : int32` - the method only reads, so its `$this` is `const Foo&`.
        // it goes no further than picking that TypeNode: from there the receiver's *type* is the
        // whole of the feature (AST::receiver_is_const), and nothing downstream carries a flag
        bool is_const() const { return const_token.has_value(); }

        // `static function make(int32 $v) : Box` - the function is owned by the type and takes no
        // receiver. unlike `const` this one does not pick a TypeNode, it suppresses one: the whole of
        // what it does is skip push_receiver_param and set MemberKind::t_static_method
        bool is_static() const { return static_token.has_value(); }
    };

    // `unsafe` ahead of a declaration that cannot take it - a constructor, a destructor, an `init`, an
    // operator, a `law function`. reported and skipped, so the declaration behind it still parses. asked by
    // each walk right after its visibility prefix
    void refuse_misplaced_unsafe(Payload &payload);

    // `const`/`static`/`unsafe` then `function`. cursor on the name that follows, which may be a namespace
    // path an extension still has to consume. nullopt when the keyword was missing
    std::optional<MemberModifiers> take_funcdecl_keyword(Payload &payload, VisibilityPrefix visibility);

    // the rest of a function declaration, cursor on the name. parse_funcdecl and an extension's
    // `function hash::of` both land here after consuming `function` (and a namespace path)
    AST::FunctionDeclNode *parse_funcdecl_at_name(
        Payload &payload,
        FuncDeclKind kind,
        MemberModifiers modifiers,
        const std::vector<AST::AttributeNode *> *block_attributes = nullptr
    );

    // the implicit `$this` receiver, typed `self_type` - the non-nullable borrow `Foo&` (or `Foo<T>&`),
    // or `const Foo&` for a method declared `const`. which one is Context::receiver_type's answer, and
    // this takes the node rather than the flag so there is exactly one place that picks
    //
    // shared by the method and destructor arms so the two receivers cannot drift - they are the same
    // thing, and a destructor that borrowed differently would mutate a copy and free nothing
    inline void push_receiver_param(
        Payload &payload,
        std::vector<AST::VarDeclNode *> &args,
        AST::ScopeNode &into,
        AST::TypeNode *self_type,
        const TokenReference &at
    )
    {
        push_implicit_param(payload, args, into, "$this", self_type, at);
    }
};


#endif
