#include "Parser/EnumDeclParser.h"

#include "AST/ASTConstructor.h"
#include "AST/ASTCoreTypes.h"
#include "AST/ASTDeclarationOrigin.h"
#include "AST/ASTFunctionRegistry.h"
#include "AST/ASTLiteralTyping.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTNullability.h"
#include "AST/ASTOps.h"
#include "AST/ASTStringLiteral.h"
#include "AST/AssignNode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/IfStatementNode.h"
#include "AST/LiteralValueNode.h"
#include "AST/MatchExprNode.h"
#include "AST/NullNode.h"
#include "AST/OperatorNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeCastNode.h"
#include "AST/TypeNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarNode.h"
#include "AST/VarRefNode.h"
#include "Parser/ExprParser.h"
#include "Parser/FuncDeclParser.h"
#include "Parser/TypeParser.h"

#include <fmt/core.h>

#include <cassert>
#include <map>
#include <vector>

namespace
{
// the widest discriminant a plain enum carries. `uint8` rather than a width chosen from the case
// count, because `__tag` is appended before the body is read - see declare_enum_tag - and because an
// enum wanting more than this has a spelling for it already
constexpr size_t k_max_plain_enum_cases = 256;

// **a slot of an enum's layout, as a declaration** - both of the two the compiler mints, `__tag` and
// one per payload field.
//
// a VarDeclNode rather than a bare ComplexType property, because TypeDeclNode::add_property writes
// both stores and TypeLowering::create_llvm_struct_decl reads the *declaration* list. a property
// appended to the layout alone would be invisible to codegen, which is a struct whose LLVM type has
// fewer fields than its members - a GEP past the end, silently
//
// **not private, and that is the tagged optional's decision read again.** `__has` and `__value` are
// deliberately public for one reason: AST::OwnershipPass and AST::MatchResolution mint reads of them
// into the body of whatever function needed one, where AST::enclosing_type_of answers nothing - so a
// private slot refuses the compiler's own access, against a line nobody wrote.
//
// what the modifier would have bought is bought elsewhere anyway: parse_typedecl refuses an enum a
// field-wise constructor outright rather than relying on the private-property rule, and the names are
// unspellable in the sense that matters - nothing in the grammar produces them, and reading one by
// hand is the same reach into an implementation `$opt->__has` already is
AST::VarDeclNode *declare_enum_property(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const std::string &name,
    const AST::ValueType &type,
    const TokenReference &at
)
{
    // **spelled with the `$`**, because a t_varname token is what a property is declared from and
    // VarDeclNode strips the sigil to get the name. without it the property lands under `_c1_after`
    // and every member access the case constructor mints misses by one character
    //
    // a virtual token because `__c1_after` is a spelling no source holds, positioned at `at` - the
    // field's own token where there is one, so a diagnostic about the slot points at what the author
    // wrote rather than at the enum's name
    auto property_token = payload.context.make_virtual_token(
        "$" + name,
        Token::Type::t_varname,
        at
    );

    // a type node of its own rather than the parameter's: PointerAdjuster and the type checker rewrite
    // edges in place, so one node under two parents is one rewrite per parent
    auto *property_type = payload.context.emplace_nodep<AST::TypeNode>(type);
    auto *property = payload.context.emplace_nodep<AST::VarDeclNode>(property_token, property_type);

    enum_node->add_property(property);

    return property;
}

// the layout half of a case: one slot per field the case carries
AST::VarDeclNode *declare_payload_property(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    size_t case_ordinal,
    const AST::VarDeclNode *field
)
{
    return declare_enum_property(
        payload,
        enum_node,
        AST::enum_payload_property_name(case_ordinal, field->name()),
        field->type_node()->type,
        field->token_varname
    );
}

void read_case_value(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    AST::ComplexType::EnumCase &entry,
    const TokenReference &value_token
)
{
    const AST::ComplexType &owner = enum_node->complex_type();

    if (!owner.enum_backing.has_value()) {
        if (owner.enum_backing_refused) {
            return;
        }

        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(value_token),
            fmt::format(
                "'{}' has no backing type, so a case cannot carry a value - write `enum {} : int32` "
                "or `enum {} : string`.",
                enum_node->type_name(), enum_node->type_name(), enum_node->type_name()
            )
        );
        return;
    }

    const AST::ValueType &backing = owner.enum_backing.value();

    if (value_token.type() == Token::Type::t_string_literal) {
        if (!payload.collector.core_types.is_string(backing)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(value_token),
                fmt::format(
                    "'{}' is backed by '{}', so a case's value has to be an integer literal.",
                    enum_node->type_name(), backing.get_type_desciption()
                )
            );
            return;
        }

        // **decoded here, where the collector is**, exactly as Parser::parse_operand decodes the
        // literal it builds - a token's value is what was written, quotes and escapes included, and
        // what a case *is* backed by is the bytes. reported here too, a bad escape needing a
        // collector that a ComplexType has no access to
        std::string decoded;

        if (auto error = AST::decode_string_literal(value_token.value(), decoded)) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(value_token),
                error->message
            );
        }

        entry.backing_string = decoded;
        return;
    }

    if (!backing.is_integer_type()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(value_token),
            fmt::format(
                "'{}' is backed by '{}', so a case's value has to be a string literal.",
                enum_node->type_name(), backing.get_type_desciption()
            )
        );
        return;
    }

    AST::LiteralIntExprNode *literal = Parser::make_integer_literal(payload, value_token);

    if (literal == nullptr) {
        return;
    }

    const AST::NodeReference typed = Parser::apply_literal_typing(payload, literal, backing);

    if (!typed.has_type<AST::LiteralIntExprNode>()) {
        return;
    }

    const AST::LiteralIntExprNode &value = typed.get<AST::LiteralIntExprNode>();

    entry.discriminant = backing.is_unsigned_integer()
        ? static_cast<int64_t>(value.uint64_value())
        : value.int64_value();
}

AST::FunctionDeclNode &ensure_enum_indirect_alloc(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type,
    const TokenReference &at
)
{
    AST::ComplexType &owner = enum_node->complex_type();

    for (AST::FunctionDeclNode *method : owner.methods()) {
        if (method->builtin == "enum_indirect_alloc") {
            return *method;
        }
    }

    auto name = payload.context.make_virtual_token(
        "$enum_indirect_alloc",
        Token::Type::t_identifier,
        at
    );
    AST::FunctionDeclNode &decl = Parser::begin_synthesized_enum_function(
        payload,
        owner,
        name,
        AST::MemberKind::t_method,
        AST::ValueType::make_void()
    );
    decl.builtin = "enum_indirect_alloc";

    auto &self_type = payload.context.emplace_node<AST::TypeNode>(
        AST::ValueType::make_pointer(self_value_type, false)
    );
    auto &param = payload.context.emplace_node<AST::VarDeclNode>(
        payload.context.make_virtual_token("$this", Token::Type::t_varname, at),
        &self_type
    );
    decl.args.push_back(&param);
    owner.add_method(&decl);
    return decl;
}

// **the body of a case constructor, which is a constructor body in every respect but its name.**
//
// so it is built out of AST::declare_constructor_this and AST::close_constructor_body rather than out
// of a local and a `return` written here - those two are documented as the two things every
// constructor body is made of, whoever writes it, and a case is the fourth producer. what they buy is
// the one rule this site would otherwise have had to rediscover: the local is of **value** type, which
// is what makes AST::OwnershipPass move it out on the return instead of copying it and then dropping
// the original at the end of the very function that built it
void build_enum_case_body(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    AST::FunctionDeclNode &constructor,
    AST::ScopeNode &body,
    const AST::ComplexType::EnumCase &entry,
    const AST::ValueType &self_value_type
)
{
    const TokenReference at = constructor.declaration_site_token();

    constructor.body = &body;

    AST::VarDeclNode &value = AST::declare_constructor_this(
        payload.context.module,
        *constructor.return_type,
        at
    );
    value.declaring_function = &constructor;
    body.add_vardecl(value);

    // the discriminant, written first so a reader of `-p ast-resolved` sees the case being chosen
    // before its payload is seated. a `uint8` tag takes a literal typed to it rather than a plain
    // int32 one, or the store is a truncation the type checker would refuse
    auto tag_token = payload.context.make_virtual_token(
        std::to_string(entry.discriminant),
        Token::Type::t_integer_literal,
        at
    );

    const AST::ValueType tag_type = enum_node->complex_type().get_property_type(AST::k_enum_tag_index);

    auto *tag_literal = payload.context.emplace_nodep<AST::LiteralIntExprNode>(
        tag_token,
        tag_type.get_primitive_type()
    );

    auto *tag_write = payload.context.emplace_nodep<AST::AssignNode>(
        AST::make_member_place(payload.context.module, value, AST::k_enum_tag_name, at),
        tag_literal,
        at
    );

    // fresh storage: the local was declared one statement ago and holds nothing owed an end
    tag_write->is_initialization = true;
    body.children.push_back(AST::make_ref(*tag_write));

    if (AST::enum_payload_is_heap(entry)) {
        AST::FunctionDeclNode &alloc = ensure_enum_indirect_alloc(
            payload,
            enum_node,
            self_value_type,
            at
        );
        body.children.push_back(AST::make_ref(
            AST::make_resolved_member_call(
                payload.context.module,
                &alloc,
                at,
                &AST::local_place(payload.context.module, value)
            )
        ));
    }

    // and the payload, through the same AST::seat_property_from_parameter the field-wise constructor
    // seats a struct's properties with - the pointer binding, the initialization and the hand-over are
    // one rule, and a case is the fourth body built out of it
    for (size_t i = 0; i < entry.payload_field_count; i++) {
        body.children.push_back(AST::make_ref(
            AST::seat_property_from_parameter(
                payload.context.module,
                value,
                *enum_node->properties()[entry.first_payload_property + i],
                constructor.args[i],
                at
            )
        ));
    }

    AST::close_constructor_body(payload.context.module, constructor, value);
}
}

AST::FunctionDeclNode &Parser::begin_synthesized_enum_function(
    Payload &payload,
    AST::ComplexType &owner,
    const TokenReference &name_token,
    AST::MemberKind kind,
    const AST::ValueType &return_type
)
{
    auto &decl = payload.context.emplace_node<AST::FunctionDeclNode>(name_token);
    decl.member_kind = kind;
    decl.owner_type = &owner;
    decl.ast_namespace = payload.context.current_namespace;
    decl.is_implicitly_generated = true;
    decl.declared_in = AST::origin_at(payload.context);

    Parser::declare_type_parameters(payload, decl, {}, owner.type_parameters);

    auto &return_node = payload.context.emplace_node<AST::TypeNode>(return_type);
    decl.return_type = &return_node;

    auto &body = payload.context.emplace_node<AST::ScopeNode>();
    decl.body = &body;

    return decl;
}

void Parser::push_enum_const_receiver(
    Payload &payload,
    AST::FunctionDeclNode &decl,
    const AST::ValueType &self_value_type,
    const TokenReference &at
)
{
    auto &self_type = payload.context.emplace_node<AST::TypeNode>(
        AST::ValueType::make_pointer(AST::ValueType::make_const(self_value_type), false)
    );

    std::vector<AST::VarDeclNode *> rebuilt;
    Parser::push_receiver_param(payload, rebuilt, *decl.body, &self_type, at);
    decl.replace_args(std::move(rebuilt));
}

void Parser::push_enum_raw_param(
    Payload &payload,
    AST::FunctionDeclNode &decl,
    const AST::ValueType &backing,
    const TokenReference &at
)
{
    auto &raw_type = payload.context.emplace_node<AST::TypeNode>(backing);
    std::vector<AST::VarDeclNode *> rebuilt;
    Parser::push_implicit_param(payload, rebuilt, *decl.body, "$raw", &raw_type, at);
    decl.replace_args(std::move(rebuilt));
}

void Parser::plant_enum_from_equality_arm(
    Payload &payload,
    AST::FunctionDeclNode &decl,
    AST::FunctionDeclNode *constructor,
    const AST::ValueType &self_value_type,
    const AST::ValueType &optional,
    AST::ExprNode *rhs,
    const TokenReference &at
)
{
    const AST::Operator *equals = payload.collector.operators.get_operator("==");
    assert(equals != nullptr && "the '==' operator is always predefined");

    auto *raw_var = payload.context.emplace_nodep<AST::VarNode>(decl.args[0]);
    auto *raw_read = payload.context.emplace_nodep<AST::VarRefNode>(raw_var);

    auto &op_node = payload.context.emplace_node<AST::OperatorNode>(
        payload.context.make_virtual_token("==", Token::Type::t_unknown, at),
        equals
    );

    auto *condition = payload.context.emplace_nodep<AST::BinaryExprNode>(&op_node, raw_read, rhs);

    auto &call = payload.context.emplace_node<AST::FunctionCallExprNode>(
        constructor->name_token.value_or(at),
        std::vector<AST::ExprNode *>{}
    );

    call.decl = constructor;
    call.settlement = AST::CallSettlement::t_uncoerced;
    call.static_owner = self_value_type;

    auto *wrapped = payload.context.emplace_nodep<AST::TypeCastNode>(optional, &call, true);

    auto &then_scope = payload.context.emplace_node<AST::ScopeNode>();
    then_scope.children.push_back(AST::make_ref(
        payload.context.emplace_node<AST::ReturnNode>(wrapped, at)
    ));

    auto *branch = payload.context.emplace_nodep<AST::IfStatementNode>(condition, &then_scope, nullptr);
    decl.body->children.push_back(AST::make_ref(*branch));
}

void Parser::plant_enum_from_null_return(
    Payload &payload,
    AST::FunctionDeclNode &decl,
    const AST::ValueType &optional,
    const TokenReference &at
)
{
    auto *null_node = payload.context.emplace_nodep<AST::NullNode>(
        payload.context.make_virtual_token("null", Token::Type::t_null, at)
    );
    AST::bind_null_to(null_node, optional);

    decl.body->children.push_back(AST::make_ref(
        payload.context.emplace_node<AST::ReturnNode>(null_node, at)
    ));
}

std::string Parser::enum_backing_refusal(const AST::ValueType &backing, const AST::CoreTypes &core)
{
    // the closed vocabulary, and the reason it is closed: a discriminant has to be an integer, and
    // `string` is the one other spelling worth having because it is what a name round-trips through.
    // anything else would be storage per value or a second mechanism, and a case is neither
    if (backing.is_integer_type() || core.is_string(backing)) {
        return "";
    }

    return fmt::format(
        "'{}' cannot back an enum - a case's value has to be an integer type or `string`.",
        backing.get_type_desciption()
    );
}

void Parser::declare_enum_tag(Parser::Payload &payload, AST::TypeDeclNode *enum_node)
{
    AST::ComplexType &owner = enum_node->complex_type();

    // the backing type where there is one: an integer-backed enum stores the *written* value, so
    // `case not_found = 404` is a `__tag` of 404 and `->value()` is the discriminant read back. a
    // string backing does not reach here - a string cannot be a discriminant, so those cases number
    // from zero like a plain enum's and the spelling is recovered by the synthesized accessor
    AST::ValueType tag_type = AST::ValueType(AST::ValueTypePrimitive::t_uint8);

    if (owner.enum_backing.has_value() && owner.enum_backing->is_integer_type()) {
        tag_type = owner.enum_backing.value();
    }

    declare_enum_property(
        payload,
        enum_node,
        AST::k_enum_tag_name,
        tag_type,
        enum_node->name_token.value()
    );
}

void Parser::parse_enum_case(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type,
    bool collect_members
)
{
    auto &cursor = payload.cursor;
    AST::ComplexType &owner = enum_node->complex_type();

    bool is_indirect = false;

    if (cursor.is_type(Token::Type::t_identifier) && cursor.current().value() == "indirect") {
        cursor.skip();
        is_indirect = true;
    }

    cursor.skip(); // `case`

    if (!payload.expect_token(Token::Type::t_identifier)) {
        cursor.try_skip_to_next_statement();
        return;
    }

    const TokenReference name_token = cursor.current();
    cursor.skip();

    // a payload is a parameter list, so Parser::parse_parameter_list reads it - the same decision
    // `constructor(...)` made. a payload-free case, `case other;` or `case other();`, does not mint
    // a FunctionDeclNode: finalize_enum has to see the whole list before it knows whether this name
    // is a constructor or the remainder, and a leftover must not become a static
    AST::FunctionDeclNode *constructor = nullptr;

    if (cursor.is_type(Token::Type::t_open_paren)) {
        if (cursor.peek_is_type(1, Token::Type::t_close_paren)) {
            cursor.skip();
            cursor.skip();
        }
        else {
            constructor = &Parser::begin_synthesized_enum_function(
                payload,
                owner,
                name_token,
                AST::MemberKind::t_static_method,
                self_value_type
            );

            cursor.skip();

            // argument scope, not the body: parameters in the emitted body were locals whose
            // default init overwrote the incoming argument, so `.unique('k')` with
            // `case unique(string $key = '')` seated `''`
            auto &arg_scope = payload.context.emplace_node<AST::ScopeNode>();
            std::vector<AST::VarDeclNode *> rebuilt;
            // a case is collected by the first walk, so a later walk's parse is the discarded one
            if (!Parser::parse_parameter_list(
                payload,
                rebuilt,
                arg_scope,
                name_token,
                Parser::ParameterListOptions { .kept = collect_members }
            )) {
                constructor->replace_args(std::move(rebuilt));
                return;
            }

            // a payload nothing could be read of holds no field. it is reported already
            std::erase(rebuilt, nullptr);
            constructor->replace_args(std::move(rebuilt));
        }
    }

    // `case meter = "m";` / `case not_found = 404;` - the backing value, read as a literal rather than
    // as an expression. a constant here would be an expression the constant expander has to reach
    // before the fixpoint, over a declaration that is not in a body; a literal is what the grammar
    // actually needs and what the accessor can fold
    std::optional<TokenReference> value_token;

    if (cursor.is_type(Token::Type::t_assign)) {
        const TokenReference assign_token = cursor.current();
        cursor.skip();

        if (AST::token_is_integer_literal(cursor.current().type())
            || cursor.is_type(Token::Type::t_string_literal)) {
            // emplace rather than assign: a TokenReference holds its collection by reference and so
            // has no copy assignment
            value_token.emplace(cursor.current());
            cursor.skip();
        }
        else {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(assign_token),
                "A case's value has to be an integer or string literal written here."
            );
            cursor.skip_until({ Token::Type::t_semicolon, Token::Type::t_close_brace });
        }
    }

    if (payload.expect_token(Token::Type::t_semicolon)) {
        cursor.skip();
    }

    if (!collect_members) {
        return;
    }

    if (owner.find_enum_case(name_token.value()) != nullptr) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(name_token),
            fmt::format(
                "'{}' already declares a case named '{}'.",
                enum_node->type_name(), name_token.value()
            )
        );
        return;
    }

    const size_t ordinal = owner.enum_cases().size();

    if (ordinal >= k_max_plain_enum_cases && !owner.enum_backing.has_value()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(name_token),
            fmt::format(
                "'{}' has more than {} cases, which is more than its discriminant can hold. "
                "Write `enum {} : int32` to widen it.",
                enum_node->type_name(), k_max_plain_enum_cases, enum_node->type_name()
            )
        );
        return;
    }

    AST::ComplexType::EnumCase entry;
    entry.ordinal = ordinal;
    entry.name = name_token.value();
    entry.name_span = TokenSpan::of(name_token);
    entry.discriminant = static_cast<int64_t>(ordinal);
    entry.first_payload_property = enum_node->properties().size();
    entry.payload_field_count = constructor != nullptr ? constructor->args.size() : 0;
    entry.has_explicit_discriminant = value_token.has_value();
    entry.is_indirect = is_indirect;

    if (constructor != nullptr) {
        for (const AST::VarDeclNode *field : constructor->args) {
            entry.payload_field_names.push_back(field->name());
            declare_payload_property(payload, enum_node, ordinal, field);
        }
    }

    if (value_token.has_value()) {
        read_case_value(payload, enum_node, entry, value_token.value());
    }

    if (entry.has_payload() && entry.has_explicit_discriminant) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(name_token),
            "A case cannot carry a payload and a backing value."
        );
    }

    if (is_indirect && !entry.has_payload()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(name_token),
            fmt::format(
                "'{}' has no payload, so it cannot be indirect - only a case that carries values "
                "has a cell to place on the heap.",
                name_token.value()
            )
        );
        entry.is_indirect = false;
    }

    owner.add_enum_case(entry);

    // a payload case is never the leftover - a leftover cannot carry a payload - so its constructor
    // can be registered now
    if (constructor != nullptr) {
        payload.collector.functions.register_static_function(
            payload.collector,
            payload.context.code_ref(name_token),
            constructor,
            owner
        );

        build_enum_case_body(
            payload,
            enum_node,
            *constructor,
            *constructor->body,
            owner.enum_cases().back(),
            self_value_type
        );
    }
}

namespace
{
TokenReference token_for_case(
    const AST::ComplexType::EnumCase &entry,
    AST::TypeDeclNode *enum_node
)
{
    if (entry.name_span.is_valid()) {
        return entry.name_span.first();
    }

    return enum_node->name_token.value();
}

void classify_enum_remainder(Parser::Payload &payload, AST::TypeDeclNode *enum_node)
{
    AST::ComplexType &owner = enum_node->complex_type();
    if (!owner.enum_backing.has_value()) {
        return;
    }

    std::vector<size_t> implicit;
    for (const AST::ComplexType::EnumCase &entry : owner.enum_cases()) {
        if (!entry.has_explicit_discriminant) {
            implicit.push_back(entry.ordinal);
        }
    }

    const size_t n_explicit = owner.enum_cases().size() - implicit.size();
    if (implicit.empty() || n_explicit == 0) {
        return;
    }

    const bool integer = owner.enum_backing->is_integer_type();

    if (!integer) {
        for (size_t ordinal : implicit) {
            const AST::ComplexType::EnumCase &entry = owner.enum_cases()[ordinal];
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(token_for_case(entry, enum_node)),
                fmt::format(
                    "A leftover case is an integer-backed enum's - '{}' is backed by `string`, which "
                    "cannot hold an unknown spelling.",
                    enum_node->type_name()
                )
            );
        }
        return;
    }

    if (implicit.size() > 1) {
        const AST::ComplexType::EnumCase &first = owner.enum_cases()[implicit[0]];
        for (size_t i = 1; i < implicit.size(); i++) {
            const AST::ComplexType::EnumCase &entry = owner.enum_cases()[implicit[i]];
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(token_for_case(entry, enum_node)),
                fmt::format(
                    "'{}' already has a leftover case '{}' - an open integer enum has one, and it is "
                    "the case with no value.",
                    enum_node->type_name(), first.name
                )
            );
        }
        return;
    }

    const AST::ComplexType::EnumCase &entry = owner.enum_cases()[implicit[0]];
    if (entry.has_payload()) {
        payload.collector.collect_issue<AST::Issue::GenericError>(
            payload.context.code_ref(token_for_case(entry, enum_node)),
            fmt::format(
                "The leftover case '{}' cannot carry a payload - the leftover is the integer itself, "
                "read with value().",
                entry.name
            )
        );
        return;
    }

    owner.mark_open_remainder(entry.ordinal);
}

void refuse_duplicate_discriminants(Parser::Payload &payload, AST::TypeDeclNode *enum_node)
{
    AST::ComplexType &owner = enum_node->complex_type();
    if (!owner.enum_backing.has_value() || !owner.enum_backing->is_integer_type()) {
        return;
    }

    std::map<int64_t, std::string> seen;
    for (const AST::ComplexType::EnumCase &entry : owner.enum_cases()) {
        if (entry.is_open_remainder || !entry.has_explicit_discriminant) {
            continue;
        }

        auto existing = seen.find(entry.discriminant);
        if (existing != seen.end()) {
            payload.collector.collect_issue<AST::Issue::GenericError>(
                payload.context.code_ref(token_for_case(entry, enum_node)),
                fmt::format(
                    "'{}' and '{}' are both {} - an enum's cases need distinct values.",
                    existing->second, entry.name, entry.discriminant
                )
            );
            continue;
        }

        seen.emplace(entry.discriminant, entry.name);
    }
}

void complete_payload_free_constructors(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type
)
{
    AST::ComplexType &owner = enum_node->complex_type();

    for (const AST::ComplexType::EnumCase &entry : owner.enum_cases()) {
        if (entry.has_payload() || entry.is_open_remainder || !entry.name_span.is_valid()) {
            continue;
        }

        auto &decl = Parser::begin_synthesized_enum_function(
            payload,
            owner,
            entry.name_span.first(),
            AST::MemberKind::t_static_method,
            self_value_type
        );

        payload.collector.functions.register_static_function(
            payload.collector,
            payload.context.code_ref(entry.name_span.first()),
            &decl,
            owner
        );

        build_enum_case_body(payload, enum_node, decl, *decl.body, entry, self_value_type);
    }
}

void synthesize_integer_value(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type,
    const AST::ValueType &backing
)
{
    AST::ComplexType &owner = enum_node->complex_type();
    const TokenReference at = enum_node->name_token.value();
    auto name_token = payload.context.make_virtual_token("value", Token::Type::t_identifier, at);

    auto &decl = Parser::begin_synthesized_enum_function(
        payload,
        owner,
        name_token,
        AST::MemberKind::t_method,
        backing
    );

    Parser::push_enum_const_receiver(payload, decl, self_value_type, at);

    // the integer *is* the discriminant, leftover included. a match that rebuilt the literals could
    // not answer an unknown tag, and for a closed enum it was the same load
    AST::ExprNode *tag = AST::make_member_place(
        payload.context.module,
        *decl.args[0],
        AST::k_enum_tag_name,
        at
    );

    decl.body->children.push_back(AST::make_ref(
        payload.context.emplace_node<AST::ReturnNode>(tag, at)
    ));

    payload.collector.functions.register_member_function(
        payload.collector,
        payload.context.code_ref(name_token),
        &decl,
        owner
    );
}

void synthesize_string_value(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type,
    const AST::ValueType &backing
)
{
    AST::ComplexType &owner = enum_node->complex_type();
    const TokenReference at = enum_node->name_token.value();
    auto name_token = payload.context.make_virtual_token("value", Token::Type::t_identifier, at);

    auto &decl = Parser::begin_synthesized_enum_function(
        payload,
        owner,
        name_token,
        AST::MemberKind::t_method,
        backing
    );

    Parser::push_enum_const_receiver(payload, decl, self_value_type, at);

    auto subject_token = payload.context.make_virtual_token("$__match", Token::Type::t_varname, at);

    auto *this_var = payload.context.emplace_nodep<AST::VarNode>(decl.args[0]);
    auto *this_read = payload.context.emplace_nodep<AST::VarRefNode>(this_var);

    auto &subject_type = payload.context.emplace_node<AST::TypeNode>(AST::ValueType::make_unknown());
    auto &subject = payload.context.emplace_node<AST::VarDeclNode>(subject_token, &subject_type);
    subject.init_expr = this_read;

    auto &match = payload.context.emplace_node<AST::MatchExprNode>(&subject, at);

    for (const AST::ComplexType::EnumCase &entry : owner.enum_cases()) {
        AST::MatchExprNode::Arm arm { at };
        arm.case_name = entry.name;
        arm.case_ordinal = entry.ordinal;
        arm.scope = &payload.context.emplace_node<AST::ScopeNode>();

        auto value_token = payload.context.make_virtual_token(
            entry.backing_string.value_or(""),
            Token::Type::t_string_literal,
            at
        );

        auto *literal = payload.context.emplace_nodep<AST::LiteralStringExprNode>(value_token);
        literal->decoded_value = entry.backing_string.value_or("");

        if (payload.collector.core_types.has(AST::CoreTypeKind::t_string)) {
            literal->core_string_type = payload.collector.core_types.string_type();
        }

        arm.value = literal;
        match.arms.push_back(arm);
    }

    match.result = backing;
    match.patterns_decided = true;

    decl.body->children.push_back(AST::make_ref(
        payload.context.emplace_node<AST::ReturnNode>(&match, at)
    ));

    payload.collector.functions.register_member_function(
        payload.collector,
        payload.context.code_ref(name_token),
        &decl,
        owner
    );
}

void synthesize_backing_accessor(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type
)
{
    AST::ComplexType &owner = enum_node->complex_type();

    if (!owner.enum_backing.has_value() || owner.enum_cases().empty()) {
        return;
    }

    if (!AST::find_member_functions(&owner, "value").empty()) {
        return;
    }

    const AST::ValueType backing = owner.enum_backing.value();
    if (backing.is_integer_type()) {
        synthesize_integer_value(payload, enum_node, self_value_type, backing);
    }
    else {
        synthesize_string_value(payload, enum_node, self_value_type, backing);
    }
}

void synthesize_open_from(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type,
    const AST::ValueType &backing
)
{
    AST::ComplexType &owner = enum_node->complex_type();
    const TokenReference at = enum_node->name_token.value();
    auto name_token = payload.context.make_virtual_token("from", Token::Type::t_identifier, at);

    auto &decl = Parser::begin_synthesized_enum_function(
        payload,
        owner,
        name_token,
        AST::MemberKind::t_static_method,
        self_value_type
    );

    Parser::push_enum_raw_param(payload, decl, backing, at);

    AST::VarDeclNode &value = AST::declare_constructor_this(
        payload.context.module,
        *decl.return_type,
        at
    );
    value.declaring_function = &decl;
    decl.body->add_vardecl(value);

    decl.body->children.push_back(AST::make_ref(
        AST::seat_property_from_parameter(
            payload.context.module,
            value,
            *enum_node->properties()[AST::k_enum_tag_index],
            decl.args[0],
            at
        )
    ));

    AST::close_constructor_body(payload.context.module, decl, value);

    payload.collector.functions.register_static_function(
        payload.collector,
        payload.context.code_ref(name_token),
        &decl,
        owner
    );
}

void synthesize_closed_from(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type,
    const AST::ValueType &backing
)
{
    AST::ComplexType &owner = enum_node->complex_type();
    const TokenReference at = enum_node->name_token.value();
    auto name_token = payload.context.make_virtual_token("from", Token::Type::t_identifier, at);

    const AST::ValueType optional = payload.collector.type_registry.get_or_create_optional(self_value_type);

    auto &decl = Parser::begin_synthesized_enum_function(
        payload,
        owner,
        name_token,
        AST::MemberKind::t_static_method,
        optional
    );

    Parser::push_enum_raw_param(payload, decl, backing, at);

    for (const AST::ComplexType::EnumCase &entry : owner.enum_cases()) {
        if (entry.is_open_remainder) {
            continue;
        }

        auto constructors = AST::find_static_functions(&owner, entry.name);
        if (constructors.empty()) {
            continue;
        }

        auto literal_token = payload.context.make_virtual_token(
            std::to_string(entry.discriminant),
            Token::Type::t_integer_literal,
            at
        );

        auto *literal = payload.context.emplace_nodep<AST::LiteralIntExprNode>(
            literal_token,
            backing.get_primitive_type()
        );

        Parser::plant_enum_from_equality_arm(
            payload,
            decl,
            constructors[0],
            self_value_type,
            optional,
            literal,
            at
        );
    }

    Parser::plant_enum_from_null_return(payload, decl, optional, at);

    payload.collector.functions.register_static_function(
        payload.collector,
        payload.context.code_ref(name_token),
        &decl,
        owner
    );

    owner.enum_closed_from = &decl;
}

void synthesize_from(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type
)
{
    AST::ComplexType &owner = enum_node->complex_type();

    if (!owner.enum_backing.has_value()
        || !owner.enum_backing->is_integer_type()
        || owner.enum_cases().empty()) {
        return;
    }

    if (!AST::find_static_functions(&owner, "from").empty()) {
        return;
    }

    const AST::ValueType backing = owner.enum_backing.value();
    if (owner.is_open_enum()) {
        synthesize_open_from(payload, enum_node, self_value_type, backing);
    }
    else {
        synthesize_closed_from(payload, enum_node, self_value_type, backing);
    }
}

}

void Parser::finalize_enum(
    Parser::Payload &payload,
    AST::TypeDeclNode *enum_node,
    const AST::ValueType &self_value_type
)
{
    classify_enum_remainder(payload, enum_node);
    refuse_duplicate_discriminants(payload, enum_node);
    complete_payload_free_constructors(payload, enum_node, self_value_type);
    synthesize_backing_accessor(payload, enum_node, self_value_type);
    synthesize_from(payload, enum_node, self_value_type);
}
