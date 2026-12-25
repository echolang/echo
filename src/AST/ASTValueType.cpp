#include "AST/ASTValueType.h"
#include "AST/ASTEnumMapType.h"

#include "eco.h"

#include "AST/ASTCFunction.h"
#include "AST/ASTExternInterface.h"
#include "AST/ASTNamespace.h"
#include "AST/ASTTypeParam.h"
#include "AST/VarDeclNode.h"
#include "External/infint.h"

#include <fmt/core.h>

#include <algorithm>
#include <cassert>

namespace
{
    thread_local unsigned t_pointer_size = ECO_TARGET_POINTER_SIZE;
};

unsigned AST::target_pointer_size()
{
    return t_pointer_size;
}

AST::PointerSizeScope::PointerSizeScope(unsigned bytes)
    : _previous(t_pointer_size)
{
    assert((bytes == 4 || bytes == 8) && "pointer width is 4 or 8");
    t_pointer_size = bytes;
}

AST::PointerSizeScope::~PointerSizeScope()
{
    t_pointer_size = _previous;
}

std::string AST::get_primitive_name(ValueTypePrimitive primitive)
{
    switch (primitive) {
        case ValueTypePrimitive::t_complex: return "complex";
        case ValueTypePrimitive::t_int8: return "int8";
        case ValueTypePrimitive::t_int16: return "int16";
        case ValueTypePrimitive::t_int32: return "int32";
        case ValueTypePrimitive::t_int64: return "int64";
        case ValueTypePrimitive::t_uint8: return "uint8";
        case ValueTypePrimitive::t_uint16: return "uint16";
        case ValueTypePrimitive::t_uint32: return "uint32";
        case ValueTypePrimitive::t_uint64: return "uint64";
        case ValueTypePrimitive::t_usize: return "usize";
        case ValueTypePrimitive::t_isize: return "isize";
        case ValueTypePrimitive::t_float32: return "float32";
        case ValueTypePrimitive::t_float64: return "float64";
        case ValueTypePrimitive::t_bool: return "bool";
        case ValueTypePrimitive::t_void: return "void";

        default: return "";
    };
}

uint8_t AST::get_primitive_size(ValueTypePrimitive primitive)
{
    switch (primitive) {
        case ValueTypePrimitive::t_int8: return 1;
        case ValueTypePrimitive::t_int16: return 2;
        case ValueTypePrimitive::t_int32: return 4;
        case ValueTypePrimitive::t_int64: return 8;
        case ValueTypePrimitive::t_uint8: return 1;
        case ValueTypePrimitive::t_uint16: return 2;
        case ValueTypePrimitive::t_uint32: return 4;
        case ValueTypePrimitive::t_uint64: return 8;
        // pointer-width, from the invocation's emit row
        case ValueTypePrimitive::t_usize: return static_cast<uint8_t>(target_pointer_size());
        case ValueTypePrimitive::t_isize: return static_cast<uint8_t>(target_pointer_size());
        case ValueTypePrimitive::t_float32: return 4;
        case ValueTypePrimitive::t_float64: return 8;
        case ValueTypePrimitive::t_bool: return 1;

        default: return 0;
    };
}

// the character a primitive contributes to a mangled symbol name. every value must be distinct:
// this reaches the LLVM symbol table through decorated_func_name, so two primitives sharing a
// char means two functions sharing a symbol
//
// deliberately exhaustive with no `default`. a default answering 'u' - the same char as
// t_complex - would make a newly added primitive silently collide instead of failing the build
// 'y' and 'z' are chosen because the surrounding grammar already reserves a lot: 'T' prefixes a
// type parameter, 'C'/'M' mark const/mutable, 'L'/'R' mark leaf/ref, 'N'/'B' mark
// nullable/borrow, 'G' marks a type argument, and decorated_func_name uses 'Z' as its separator
char AST::get_primitive_id_char(ValueTypePrimitive primitive)
{
    switch (primitive) {
        case ValueTypePrimitive::t_complex: return 'u';
        case ValueTypePrimitive::t_int8: return 'c';
        case ValueTypePrimitive::t_int16: return 's';
        case ValueTypePrimitive::t_int32: return 'i';
        case ValueTypePrimitive::t_int64: return 'l';
        case ValueTypePrimitive::t_uint8: return 'C';
        case ValueTypePrimitive::t_uint16: return 'S';
        case ValueTypePrimitive::t_uint32: return 'I';
        case ValueTypePrimitive::t_uint64: return 'L';
        case ValueTypePrimitive::t_usize: return 'y';
        case ValueTypePrimitive::t_isize: return 'z';
        case ValueTypePrimitive::t_float32: return 'f';
        case ValueTypePrimitive::t_float64: return 'd';
        case ValueTypePrimitive::t_bool: return 'b';
        case ValueTypePrimitive::t_void: return 'v';
    };

    assert(false && "unhandled primitive in get_primitive_id_char - every primitive needs a distinct mangling char");
    return 'u';
}

AST::IntegerSize AST::get_integer_size(ValueTypePrimitive primitive)
{
    const uint8_t size = get_primitive_size(primitive);

    switch (primitive) {
        case ValueTypePrimitive::t_int8: return AST::IntegerSize(size, true);
        case ValueTypePrimitive::t_int16: return AST::IntegerSize(size, true);
        case ValueTypePrimitive::t_int32: return AST::IntegerSize(size, true);
        case ValueTypePrimitive::t_int64: return AST::IntegerSize(size, true);
        case ValueTypePrimitive::t_uint8: return AST::IntegerSize(size, false);
        case ValueTypePrimitive::t_uint16: return AST::IntegerSize(size, false);
        case ValueTypePrimitive::t_uint32: return AST::IntegerSize(size, false);
        case ValueTypePrimitive::t_uint64: return AST::IntegerSize(size, false);
        case ValueTypePrimitive::t_usize: return AST::IntegerSize(size, false);
        case ValueTypePrimitive::t_isize: return AST::IntegerSize(size, true);

        default:
            assert(false && "Invalid integer type");
            return AST::IntegerSize(0, false);
    };
}

// the one factory. the kind comes off the ComplexType, so a t_class ValueType can only ever name a
// layout that was declared as a class - which is what lets everything downstream trust the tag on
// either the type or its layout and get the same answer
AST::ValueType AST::ValueType::make_complex(ComplexType *complex_type, const std::vector<ValueType> &args, TypeRegistry *registry)
{
    if (!args.empty()) {
        assert(complex_type->is_generic());
        if (registry) {
            complex_type = registry->get_or_create_instantiation(complex_type, args);
        }
    }

    assert(complex_type != nullptr);

    // a switch rather than a chain of ternaries, so a ComplexTypeKind added without an arm here is a
    // compile error instead of quietly becoming a struct
    ValueTypeKind value_kind = ValueTypeKind::t_struct;
    switch (complex_type->kind) {
    case ComplexTypeKind::t_struct:
        value_kind = ValueTypeKind::t_struct;
        break;
    case ComplexTypeKind::t_class:
        value_kind = ValueTypeKind::t_class;
        break;
    case ComplexTypeKind::t_interface:
        value_kind = ValueTypeKind::t_interface;
        break;
    case ComplexTypeKind::t_enum:
        value_kind = ValueTypeKind::t_enum;
        break;
    case ComplexTypeKind::t_opaque:
        value_kind = ValueTypeKind::t_opaque;
        break;
    case ComplexTypeKind::t_extern_interface:
        // values are structs: layout, copy, teardown, TBAA, DWARF, `T?`
        // keep their struct arms. the kind is how a declaration is told apart
        value_kind = ValueTypeKind::t_struct;
        break;
    }

    return ValueType(value_kind, complex_type);
}

AST::ValueType AST::ValueType::make_struct(ComplexType *complex_type, const std::vector<ValueType> &args, TypeRegistry *registry)
{
    ValueType type = make_complex(complex_type, args, registry);
    assert(type.is_struct() && "make_struct over a class layout - use make_complex");
    return type;
}

AST::ValueType AST::ValueType::make_class(ComplexType *complex_type, const std::vector<ValueType> &args, TypeRegistry *registry)
{
    ValueType type = make_complex(complex_type, args, registry);
    assert(type.is_class() && "make_class over a struct layout - use make_complex");
    return type;
}

bool AST::ValueType::will_fit_into(ValueType other) const
{
    if (!(is_primitive() && other.is_primitive())) {
        return false;
    }

    // for floating types we can just check if the size is smaller
    if (is_floating_type() && other.is_floating_type()) {
        return get_primitive_size(primitive) <= get_primitive_size(other.primitive);
    }

    // for integers we need to check if the size is smaller and if the sign is compatible
    else if (is_numeric_type() && other.is_numeric_type()) {
        if (is_signed_integer() && !other.is_signed_integer()) {
            return false;
        }

        return get_primitive_size(primitive) <= get_primitive_size(other.primitive);
    }

    // bool will fit into all numeric types
    else if (primitive == ValueTypePrimitive::t_bool) {
        return other.is_numeric_type();
    }

    return false;
}

bool AST::ValueType::is_same_size(ValueType other) const
{
    if (!(is_primitive() && other.is_primitive())) {
        return false;
    }

    return get_primitive_size(primitive) == get_primitive_size(other.primitive);
}

std::string AST::ComplexType::namespaced_name() const
{
    std::string type_name = name.value_or("[anonymous]");

    // a nested type is reached through its owner and never through a namespace path, so the owner is
    // what a reader has to be given to find it - it already carries the namespace prefix itself
    if (owner_type != nullptr) {
        return owner_type->namespaced_name() + ECO_NAMESPACE_SEPARATOR + type_name;
    }

    if (ast_namespace) {
        std::string ns = ast_namespace->full_name();
        if (!ns.empty()) {
            return ns + ECO_NAMESPACE_SEPARATOR + type_name;
        }
    }

    return type_name;
}

// length prefixed token, so concatenated parts can never be read back ambiguously
// ("a" + "Foo" and "aFoo" both become distinct tokens)
static std::string mangle_length_prefixed(const std::string &part)
{
    return std::to_string(part.size()) + part;
}

std::string AST::ComplexType::mangled_token() const
{
    // a tagged optional's name is a display string too ("string?"), and it instantiates no template to
    // build one from - so it mangles through its payload, which is the only thing that identifies it.
    // `Q` for the same reason ValueType::get_mangled_name uses it, and self-delimiting for free because
    // the payload's own mangling is
    if (is_optional) {
        return "Q" + get_property_type(k_optional_value_index).get_mangled_name();
    }

    // an instantiation's own name is the display string ("Box<int32>"), so the token is built
    // from the template plus the recursively mangled arguments instead
    if (is_instantiated() && template_ref) {
        std::string token = template_ref->mangled_token() + "I";
        for (const auto &arg : instantiation_args) {
            token += arg.get_mangled_name();
        }
        return token + "E";
    }

    if (!name.has_value()) {
        return "0";
    }

    // a nested type's owner is part of its symbol identity, or two structs' `view`s would mangle
    // identically and their methods would collide on one llvm::Function. the owner's token already
    // carries its namespace, and nesting an N...E inside one stays self-delimiting
    if (owner_type != nullptr) {
        return "N" + owner_type->mangled_token() + mangle_length_prefixed(name.value()) + "E";
    }

    // the mangling segments, for the same reason mangle_function_name takes them: this token is a
    // symbol identity, and a lexical namespace's display name is shared by every block of one
    // function. the display path for a ComplexType is namespaced_name(), just above
    std::vector<std::string> segments =
        ast_namespace ? ast_namespace->mangling_segments() : std::vector<std::string>{};

    // unqualified types stay a plain token, the `N...E` wrapper only appears when there
    // actually is a namespace path to separate from the name
    if (segments.empty()) {
        return mangle_length_prefixed(name.value());
    }

    std::string token = "N";
    for (const auto &segment : segments) {
        token += mangle_length_prefixed(segment);
    }
    token += mangle_length_prefixed(name.value());

    return token + "E";
}

std::string AST::ValueType::get_mangled_name() const
{
    std::string mangled_name = "";

    // const or mutable
    if (is_const()) {
        mangled_name += "C"; // const
    } else {
        mangled_name += "M"; // mutable
    }

    // a pointer level recurses; anything else is a leaf. keeping the historical R/L slot and
    // giving R a payload means every pointer-free signature mangles byte for byte as before,
    // so only functions that actually take a pointer get a new symbol
    //
    //   <type> ::= [C|M] [Q] ( 'L' <leaf> | 'R' [N|B] <type> | 'W' <type> )
    //
    // N is a nullable ptr<T>, B a borrow T&. self delimiting and prefix free
    //
    // `Q` marks a nullable **non-pointer** level, `T?`. it is emitted here rather than folded into the
    // R slot because a pointer level already spells the same bit with N/B, and reusing that would make
    // `ptr<T>` and `T?` collide. only levels that can now carry the flag and could not before get a new
    // character, so **no existing symbol changes** - the same property the R slot was introduced with
    if (is_nullable() && !is_pointer()) {
        mangled_name += "Q";
    }

    // **a tagged optional mangles through its payload, not as the named layout it is.** it is a structural
    // type like a pointer or a callable - two `string?`s are one type because they are one shape, not
    // because somebody declared a name - and its layout's name is a *display* string that carries a `?`.
    // Mangling it as `C<name>` would put that `?` in a symbol and change every existing one
    if (is_wrapped_optional()) {
        return mangled_name + optional_payload().get_mangled_name();
    }

    if (is_pointer()) {
        mangled_name += "R";
        mangled_name += is_nullable() ? "N" : "B";
        return mangled_name + pointee().get_mangled_name();
    }

    // its own recursive slot beside R rather than a third letter under it: a weak is not a pointer level,
    // so `weak<Foo>` and `Foo&` have to mangle differently or two overloads taking them would collide
    if (is_weak()) {
        return mangled_name + "W" + weak_target().get_mangled_name();
    }

    mangled_name += "L"; // lvalue

    // one arm per kind, no tail: a kind that fell through here used to share the unknown
    // token `UA`, so two new types produced one LLVM symbol
    switch (kind) {
    case ValueTypeKind::t_primitive:
        mangled_name += "P";
        mangled_name += get_primitive_id_char(primitive);
        break;

    case ValueTypeKind::t_generic:
        // the ordinal, not the declaration's address: this feeds decorated_func_name and so the
        // LLVM symbol table, which has to stay reproducible across runs. only a template mangles
        // a type parameter at all, and a template is never emitted
        mangled_name += "T";
        mangled_name += std::to_string(_type_param->ordinal);
        break;

    case ValueTypeKind::t_struct:
    case ValueTypeKind::t_class:
    case ValueTypeKind::t_interface:
    case ValueTypeKind::t_enum:
    case ValueTypeKind::t_opaque:
        mangled_name += "C";
        mangled_name += get_complex_type()->mangled_token();
        break;

    case ValueTypeKind::t_callable:
        // `F` <return> <param>... `E`, self delimiting the way mangled_token's `I...E` is: each nested
        // type mangles itself and the terminator says where the parameter list ends. without a distinct
        // form here every callable shared the `UA` unknown token, so `function<void()>` and
        // `function<int32(int32)>` produced one symbol
        mangled_name += "F";
        mangled_name += _signature->return_type.get_mangled_name();
        for (const auto &param : _signature->parameter_types) {
            mangled_name += param.get_mangled_name();
        }
        mangled_name += "E";
        break;

    case ValueTypeKind::t_c_function:
        // `K` rather than `F`, so `function<void()>` and `extern function<void()>` cannot share a
        // symbol. same self-delimiting shape, same reason
        mangled_name += "K";
        mangled_name += _signature->return_type.get_mangled_name();
        for (const auto &param : _signature->parameter_types) {
            mangled_name += param.get_mangled_name();
        }
        mangled_name += "E";
        break;

    case ValueTypeKind::t_const_value:
        // `V` <primitive char> <decimal bits> `E`, self-delimiting so two adjacent const
        // arguments cannot be read back as one. the primitive is in the token because
        // `usize 4` and `int32 4` are different identities even when the bits agree
        mangled_name += "V";
        mangled_name += get_primitive_id_char(primitive);
        mangled_name += std::to_string(_const_bits);
        mangled_name += "E";
        break;

    case ValueTypeKind::t_inline_array:
        // `A` <element> <length> `E`. length is itself a ValueType (value param or const
        // value), so the terminator is what keeps `int32[4]` from colliding with a nested
        // application that happens to start the same way
        mangled_name += "A";
        mangled_name += array_element().get_mangled_name();
        mangled_name += array_length().get_mangled_name();
        mangled_name += "E";
        break;

    case ValueTypeKind::t_simd:
        // `S` <element> <length> `E`, beside `A` for `T[N]`. a vector and an array of the
        // same lanes must not share a symbol
        mangled_name += "S";
        mangled_name += simd_element().get_mangled_name();
        mangled_name += simd_length().get_mangled_name();
        mangled_name += "E";
        break;

    case ValueTypeKind::t_unknown:
        mangled_name += "UA";
        break;

    case ValueTypeKind::t_kind_class:
        assert(false && "a class-kind constraint is not a type that mangles");
        mangled_name += "UA";
        break;

    case ValueTypeKind::t_kind_plain:
        assert(false && "a plain-kind constraint is not a type that mangles");
        mangled_name += "UA";
        break;

    case ValueTypeKind::t_kind_extern_interface:
        assert(false && "an extern-interface constraint is not a type that mangles");
        mangled_name += "UA";
        break;

    case ValueTypeKind::t_pointer:
    case ValueTypeKind::t_weak:
        assert(false && "pointer and weak mangle in the prefix, before L");
        mangled_name += "UA";
        break;
    }

    return mangled_name;
}

std::string AST::ValueType::get_type_desciption() const
{
    std::string prefix = is_const() ? "const " : "";

    // `T?`, rendered on the level that carries the flag. a pointer level is excluded because it has its
    // own two spellings for the same bit - `ptr<T>` is nullable and `T&` is not - so appending a `?` there
    // would render `ptr<int32>?`
    //
    // it has to be rendered *somewhere*: while it was not, a diagnostic about a nullable arriving where a
    // non-nullable was wanted read "cannot implicitly convert 'Node' to 'Node'", which names the one thing
    // the reader can already see and hides the only thing that differs
    //
    // a **tagged** optional is excluded for the pointer's reason: the `?` is already in the layout's own
    // name, which is what `string?` is called, so appending a second one renders `string??`. asked once and
    // reused, is_nullable() falling through to the same question
    const bool tagged = is_wrapped_optional();
    const std::string suffix = (!tagged && is_nullable() && !is_pointer()) ? "?" : "";

    // recursive rather than a prefix/suffix accumulator: an accumulator cannot render
    // `const ptr<const int32>`, where two different levels are each const
    if (is_pointer()) {
        if (is_nullable()) {
            return prefix + "ptr<" + pointee().get_type_desciption() + ">";
        }

        // a borrow spells its pointee's const outward - `const int32&` is the read only
        // borrow of the doc's "Const" section. a const borrow *level* has no spelling of
        // its own, so parenthesise it rather than colliding with the pointee-const form
        if (is_const()) {
            return "const (" + pointee().get_type_desciption() + "&)";
        }
        return pointee().get_type_desciption() + "&";
    }

    // recursive for the same reason, and lowercase for the same reason `ptr` is: it is a type
    // constructor the compiler owns, not a library type the user could have written
    if (is_weak()) {
        return prefix + "weak<" + weak_target().get_type_desciption() + ">" + suffix;
    }

    switch (kind) {
    case ValueTypeKind::t_primitive:
        return prefix + get_primitive_name(primitive) + suffix;

    case ValueTypeKind::t_generic:
        // the name the user wrote, unqualified: this feeds the interned name of every generic
        // application, so qualifying it here would render Box<int> as Box<Box::T> in the template.
        // TypeParamDecl::describe() is the qualified form, for diagnostics
        return prefix + _type_param->name + suffix;

    case ValueTypeKind::t_callable:
    case ValueTypeKind::t_c_function: {
        const char *ctor = is_c_function() ? "extern function<" : "function<";
        std::string buffer = prefix + ctor + _signature->return_type.get_type_desciption() + "(";

        for (size_t i = 0; i < _signature->parameter_types.size(); i++) {
            buffer += (i > 0 ? ", " : "") + _signature->parameter_types[i].get_type_desciption();
        }

        return buffer + ")>" + suffix;
    }

    case ValueTypeKind::t_struct:
    case ValueTypeKind::t_class:
    case ValueTypeKind::t_interface:
    case ValueTypeKind::t_enum:
    case ValueTypeKind::t_opaque: {
        ComplexType *ct = get_complex_type();
        if (!ct->name.has_value()) {
            return prefix + "[unknown]" + suffix;
        }

        // if this is an instantiated generic type, the name already includes template args
        // from the TypeRegistry's args_description method. the namespace is prepended here so
        // two same-named types from different namespaces are distinguishable in diagnostics
        return prefix + ct->namespaced_name() + suffix;
    }

    case ValueTypeKind::t_kind_class:
        return prefix + "class" + suffix;

    case ValueTypeKind::t_kind_extern_interface:
        return prefix + "extern interface" + suffix;

    case ValueTypeKind::t_kind_plain:
        return prefix + "plain" + suffix;

    case ValueTypeKind::t_const_value:
        return prefix + std::to_string(_const_bits) + suffix;

    case ValueTypeKind::t_inline_array:
        return prefix + array_element().get_type_desciption() + "["
            + array_length().get_type_desciption() + "]" + suffix;

    case ValueTypeKind::t_simd:
        return prefix + "simd<" + simd_element().get_type_desciption() + ", "
            + simd_length().get_type_desciption() + ">" + suffix;

    case ValueTypeKind::t_unknown:
        return prefix + "[unknown]" + suffix;

    case ValueTypeKind::t_pointer:
    case ValueTypeKind::t_weak:
        assert(false && "pointer and weak render in the prefix");
        return prefix + "[unknown]" + suffix;
    }

    return prefix + "[unknown]" + suffix;
}

AST::ComplexType *AST::TypeRegistry::create_anonymous_type(
    const std::string &name,
    AST::ComplexTypeKind kind,
    AST::Namespace *ns
)
{
    auto owned = std::make_unique<ComplexType>();
    ComplexType *type = owned.get();
    _owned.push_back(std::move(owned));

    type->name = name;
    type->kind = kind;
    type->ast_namespace = ns;

    // a closure environment is a class the compiler minted, and a spawned one is shared by
    // construction. there is no written `#[atomic]` on an anonymous type, so the flag is the
    // mint's. a struct minted here (a tagged optional) has no count
    if (kind == ComplexTypeKind::t_class) {
        type->is_atomic = true;
    }

    // deliberately *not* entered into `_instantiations`: it instantiates no template, so there is no key
    // it could be interned under, and nothing will ever ask for it by (template, args) again. the caller
    // holds the only handle, which is exactly the ownership a closure's environment wants
    return type;
}

AST::ValueType AST::TypeRegistry::get_or_create_optional(const AST::ValueType &payload)
{
    // **the one entry point for "the type `payload?`", and it decides which of the two spellings that is.**
    // three answers, and every caller gets all three by asking here rather than choosing for itself - which
    // is what a `T?` over an outer generic's parameter got wrong while the choice was made at four sites.
    //
    // a payload whose own null value already means absent - a pointer, a class handle, a weak - is the flag
    // spelling and needs no pair: `Foo?` is bit-identical to `Foo`.
    //
    // a **type parameter** is the flag too, and cannot be anything else: a pair over an unsubstituted `T`
    // would be a layout whose payload is a name, and which spelling `T?` finally takes is
    // AST::substitute_type's to decide once `T` is bound.
    //
    // one condition rather than two arms, because it is *literally* ValueType::make_nullable's own assert -
    // the two ends of the split read as one sentence
    if (payload.has_null_representation() || payload.is_type_param()) {
        return ValueType::make_nullable(payload);
    }

    // idempotent, exactly as the flag was: `T??` is `T?`
    if (payload.is_wrapped_optional()) {
        return payload;
    }

    // **a const payload is a const optional, interned once.** a by-value optional *contains* its payload,
    // so nothing can write the one without writing the other - `const T` inside and `const` on the pair
    // are one promise. keyed on the const payload it was a second layout, `const int32?` beside `int32?`,
    // and make_mutable could only ever strip the outer level, so a const field read refused to copy into
    // a plain local while the same read of a `const T` copied fine
    if (payload.is_const()) {
        return ValueType::make_const(get_or_create_optional(ValueType::make_mutable(payload)));
    }

    if (auto it = _optionals.find(payload); it != _optionals.end()) {
        return ValueType::make_complex(it->second);
    }

    // named for the payload's *display*, so a diagnostic reads `string?` rather than a mangled shape.
    // mangled_token() derives the symbol from this, and it has to be stable across compilations for the
    // synthesized teardown and copy to be one ODR symbol - the payload's own name is, by construction
    ComplexType *type = create_anonymous_type(
        payload.get_type_desciption() + "?",
        ComplexTypeKind::t_struct,
        nullptr
    );

    type->is_optional = true;

    // **`__has` first, and it is a `bool` so that false is a zero bit.** the order is the layout: an
    // absent optional is a zeroed value and nothing else, which is what `gen_absent` rests on
    //
    // **and deliberately not `private`, though they should be.** marking them so is one word here and it
    // refuses a real program: `guard string $text = $note` fails with "'$__value' is private to 'string?'",
    // because AST::OwnershipPass mints that payload read into the *enclosing function's* body rather than
    // into one whose `owner_type` is this layout - the very thing
    // AST::OwnershipPass::emit_property_drops exists in build_deinit to avoid. until a guard's payload copy
    // is minted inside a body this type owns, `$maybe->__value` is reachable from a program
    type->add_property(k_optional_has_name, ValueType(ValueTypePrimitive::t_bool));
    type->add_property(k_optional_value_name, payload);

    _optionals[payload] = type;

    return ValueType::make_complex(type);
}

namespace
{
    bool instantiation_layout_is_stale(const AST::ComplexType *ct, const AST::ComplexType *tmpl)
    {
        return ct->property_count() < tmpl->property_count()
            || ct->conformances().size() < tmpl->conformances().size();
    }
}

void AST::TypeRegistry::refresh_stale_instantiations()
{
    std::vector<ComplexType *> interned;

    for (auto &[key, ct] : _instantiations) {
        if (ct == nullptr || !ct->is_instantiated() || ct->template_ref == nullptr) {
            continue;
        }

        interned.push_back(ct);
    }

    for (ComplexType *ct : interned) {
        derive_instantiation(ct, ct->template_ref, ct->instantiation_args);
    }
}

AST::ComplexType *AST::TypeRegistry::get_or_create_instantiation(ComplexType *tmpl, const std::vector<ValueType> &args)
{
    assert(tmpl->is_generic() && tmpl->type_parameters.size() == args.size());

    // a const-generic argument written as a literal is an untyped integer (int32). the
    // parameter says usize. intern on the parameter's primitive so `sized<4>` as a type
    // and `sized<4>()` as a constructor name the same instance rather than two that
    // both print as `sized<4>`
    std::vector<ValueType> normalized = args;
    for (size_t i = 0; i < tmpl->type_parameters.size(); i++) {
        const TypeParamDecl *param = tmpl->type_parameters[i];
        if (param->is_value_param()) {
            normalized[i] = retype_const_generic(*param, normalized[i]);
        }
    }

    auto key = std::make_tuple(tmpl, normalized);
    if (auto it = _instantiations.find(key); it != _instantiations.end()) {
        ComplexType *inst = it->second;

        // flags first, and even when the layout is not stale: a `Box<int32>` in a signature is
        // interned during the declaration pass, before bind_atomic_attribute / bind_unique_attribute
        // run. a property-less class never looks stale, so a later lookup that only refreshed the
        // body would leave the instance unmarked and two threads racing a plain retain
        if (inst != tmpl) {
            inst->is_unique = tmpl->is_unique;
            inst->is_atomic = tmpl->is_atomic;

            if (instantiation_layout_is_stale(inst, tmpl)) {
                derive_instantiation(inst, tmpl, normalized);
            }
        }

        return inst;
    }

    auto owned = std::make_unique<ComplexType>();
    ComplexType *instantiated = owned.get();
    _owned.push_back(std::move(owned));

    if (tmpl->name) {
        instantiated->name = tmpl->name.value() + "<" + args_description(normalized) + ">";
    }
    instantiated->ast_namespace = tmpl->ast_namespace;
    // the storage class is the template's: `Box<int32>` is a class exactly when `Box` is one. without
    // this an instantiation would answer t_struct and lower as a stack aggregate
    instantiated->kind = tmpl->kind;

    // and so is uniqueness: `buffer<int32>` owns an allocation exactly when `buffer` says it does.
    // without this every instantiation of a unique template would be copyable, which is silent - the
    // copy is a byte copy, so two values end up naming one allocation and both free it
    instantiated->is_unique = tmpl->is_unique;

    // and so is the count protocol: `mutex<int32>` is atomic exactly when `mutex` says it is.
    // without this every instantiation of an atomic template would keep today's plain retain,
    // which is silent - two threads sharing `mutex<string>` would race the count
    instantiated->is_atomic = tmpl->is_atomic;

    // and so is visibility: `Hidden<int32>` is as reachable as `Hidden` is, and where it was written is
    // the template's file. without this a private generic type would be private as a template and public
    // for every instance of it - which is the shape a use site actually names
    instantiated->visibility = tmpl->visibility;
    instantiated->declared_in = tmpl->declared_in;

    // and so is the case table: `result<int32, string>` has the cases `result` wrote, at the same
    // ordinals and over the same property range. the payload property *types* substitute below with
    // every other property, so what has to be carried is the table describing them - without it a
    // pattern over an instantiation would find no case and every `match` on a generic enum would read
    // as non-exhaustive against a set of nothing
    instantiated->_enum_cases = tmpl->_enum_cases;
    instantiated->enum_backing = tmpl->enum_backing;
    instantiated->enum_backing_refused = tmpl->enum_backing_refused;
    instantiated->enum_closed_from = tmpl->enum_closed_from;

    instantiated->template_ref = tmpl;
    instantiated->instantiation_args = normalized;

    // insert into the cache BEFORE substituting properties, so a self-referential generic
    // (e.g. a property of type ptr<Self<T>>) resolves back to this in-progress instance
    // instead of recursing forever
    _instantiations[key] = instantiated;

    derive_instantiation(instantiated, tmpl, normalized);

    return instantiated;
}

void AST::TypeRegistry::derive_instantiation(
    ComplexType *inst,
    ComplexType *tmpl,
    const std::vector<ValueType> &args
)
{
    // a self-referential argument comes back through get_or_create_instantiation, finds this instance
    // in the cache mid-build and reads it as stale. without this the pair would recurse until the stack
    // ran out; with it the inner call hands back the in-progress instance and the outer one finishes
    if (_growing.count(tmpl) != 0 || !_deriving.insert(inst).second) {
        return;
    }

    // `G<T>` that holds a `G<G<T>>` asks for the next one while each is made
    const auto open = std::count_if(_deriving.begin(), _deriving.end(), [&](const ComplexType *one) { return one->template_ref == tmpl; });

    if (open > MAX_OPEN_INSTANTIATIONS) {
        _growing.insert(tmpl);
        _deriving.erase(inst);
        return;
    }

    // one substitution for everything derived below: the arguments arrive positionally, matching the
    // template's declared parameter order, and positional() is where that arity is checked
    TypeSubstitution subst = TypeSubstitution::positional(tmpl->type_parameters, args);

    // the same flags get_or_create_instantiation copies on first intern and on a cache hit.
    // here so a stale refresh cannot leave an instance with the template's new properties
    // and the old "not unique / not atomic" defaults
    inst->is_unique = tmpl->is_unique;
    inst->is_atomic = tmpl->is_atomic;

    // the case table grows while a payload type intern is in flight. a cache hit that
    // refreshed properties and left the intern-time snapshot would lay heap fields out
    // as inline overlay
    inst->layout_changes();
    inst->_enum_cases = tmpl->_enum_cases;
    inst->enum_backing = tmpl->enum_backing;
    inst->enum_backing_refused = tmpl->enum_backing_refused;
    inst->enum_closed_from = tmpl->enum_closed_from;

    inst->_properties.clear();
    inst->_property_map.clear();
    for (const auto &prop : tmpl->_properties) {
        // **privacy travels with the property**, for `kind`'s and `is_unique`'s reason: an
        // instantiation has properties and no declaration nodes, so this line is the only thing that
        // can answer for `mem::buffer<int32>` what `mem::buffer<T>` declared. without it privacy held
        // for a template and evaporated for every instance - which is to say, for every value anyone
        // actually builds
        inst->add_property(prop.name, substitute_type(prop.type, subst, *this), prop.visibility);
    }

    // the conformances, at the same moment and through the same substitution as the properties, because
    // they go stale together: `struct Bag<E> : contract::iterable<E>` conforms to `contract::iterable<int32>`
    // once E is bound. done here rather than redirected through template_or_self at read time, which is what
    // lets AST::conforms_to stay a pure membership test - it has no TypeRegistry to re-intern
    // `contract::iterable<int32>` with, and neither has TypeParamDecl::allows(), its caller
    inst->_conformances.clear();
    for (const auto &conformance : tmpl->_conformances) {
        inst->_conformances.push_back(substitute_type(conformance, subst, *this));
    }

    inst->_extern_conformances.clear();
    for (const auto &conformance : tmpl->_extern_conformances) {
        inst->_extern_conformances.push_back(substitute_type(conformance, subst, *this));
    }

    _deriving.erase(inst);
}

std::string AST::TypeRegistry::args_description(const std::vector<ValueType> &args) const
{
    std::string desc;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) desc += ",";
        desc += args[i].get_type_desciption();
    }
    return desc;
}

void AST::ComplexType::add_type_parameter(TypeParamDecl *param)
{
    assert(param);
    assert(param->ordinal == type_parameters.size());
    param->set_owner(this);
    type_parameters.push_back(param);
}

void AST::ComplexType::add_associated_type(TypeParamDecl *decl)
{
    assert(decl);
    assert(find_associated_type(decl->name) == nullptr
        && "an associated type is declared twice - the parser must reuse it across passes");

    decl->is_associated = true;
    decl->set_owner(this);

    // the ordinal continues past the type parameters rather than restarting. hygiene rather than
    // necessity - a requirement is never emitted, so it is never mangled - but get_mangled_name renders
    // a t_generic as `T<ordinal>`, and a collision would make `interface I<V> { type V2 : ...; }`'s two
    // declarations print alike in a `--print-*` dump
    decl->ordinal = type_parameters.size() + _associated_types.size();

    _associated_types.push_back(decl);
}

std::optional<std::pair<size_t, AST::VarDeclNode *>> AST::ComplexType::find_static_property(
    const std::string &name
) const
{
    // a linear walk rather than a name map, as the method lookups beside it are: a type declares a
    // handful of these at most, and the index has to come back with the declaration anyway
    for (size_t i = 0; i < _static_properties.size(); i++) {
        if (_static_properties[i]->name_full() == name) {
            return std::make_pair(i, _static_properties[i]);
        }
    }

    return std::nullopt;
}

const char *AST::type_kind_keyword(AST::ComplexTypeKind kind)
{
    switch (kind) {
        case ComplexTypeKind::t_struct: return "struct";
        case ComplexTypeKind::t_class: return "class";
        case ComplexTypeKind::t_interface: return "interface";
        case ComplexTypeKind::t_enum: return "enum";
        // the keyword the author wrote. diagnostics that need to distinguish say "incomplete type"
        // from is_opaque(), not from a second keyword
        case ComplexTypeKind::t_opaque: return "struct";
        case ComplexTypeKind::t_extern_interface: return "extern interface";
    }

    // no tail: every kind is above, and the switch is what makes a fifth one a compile error here
    // rather than a diagnostic that calls it a struct
    assert(false && "unhandled ComplexTypeKind in type_kind_keyword");
    return "struct";
}

const AST::ComplexType::EnumCase *AST::ComplexType::find_enum_case(const std::string &name) const
{
    // a linear walk, for find_static_property's reason above: a case list is short, and a name map
    // would be a second structure TypeRegistry::get_or_create_instantiation had to carry across
    for (const EnumCase &entry : _enum_cases) {
        if (entry.name == name) {
            return &entry;
        }
    }

    return nullptr;
}

const AST::ComplexType::EnumCase *AST::ComplexType::open_remainder() const
{
    for (const EnumCase &entry : _enum_cases) {
        if (entry.is_open_remainder) {
            return &entry;
        }
    }

    return nullptr;
}

void AST::ComplexType::mark_open_remainder(size_t ordinal)
{
    assert(ordinal < _enum_cases.size());
    _enum_cases[ordinal].is_open_remainder = true;
}

void AST::ComplexType::add_enum_map(EnumMap *map)
{
    if (map != nullptr) {
        _enum_maps.push_back(map);
    }
}

AST::EnumMap *AST::ComplexType::find_enum_map(const std::string &name)
{
    for (EnumMap *map : _enum_maps) {
        if (map != nullptr && map->name == name) {
            return map;
        }
    }

    return nullptr;
}

const AST::EnumMap *AST::ComplexType::find_enum_map(const std::string &name) const
{
    for (const EnumMap *map : _enum_maps) {
        if (map != nullptr && map->name == name) {
            return map;
        }
    }

    return nullptr;
}

bool AST::ComplexType::is_enum_map_function(const FunctionDeclNode *decl) const
{
    if (decl == nullptr) {
        return false;
    }

    for (const EnumMap *map : _enum_maps) {
        if (map != nullptr && (decl == map->forward || decl == map->reverse)) {
            return true;
        }
    }

    return false;
}

std::string AST::enum_case_construction_refusal(const ValueType &owner, const std::string &name)
{
    ValueType peeled = owner.is_pointer() ? owner.pointee() : owner;
    peeled = ValueType::make_mutable(peeled);

    if (!peeled.is_enum()) {
        return "";
    }

    const ComplexType *ct = peeled.get_complex_type();
    if (ct == nullptr) {
        return "";
    }

    const ComplexType::EnumCase *entry = ct->find_enum_case(name);
    if (entry == nullptr || !entry->is_open_remainder) {
        return "";
    }

    return fmt::format(
        "The leftover case of '{}' cannot be built by name - it is whatever integer is not one of "
        "the named cases. Use '{}::from(...)'.",
        peeled.get_type_desciption(), peeled.get_type_desciption()
    );
}

std::string AST::compiler_slot_refusal(const std::string &name)
{
    // `__c0_` and `__s0_`: enum_payload_property_name and extern_slot_property_name
    const size_t digits = name.rfind("__c", 0) == 0 || name.rfind("__s", 0) == 0
        ? name.find_first_not_of("0123456789", 3)
        : std::string::npos;
    const bool numbered = digits != std::string::npos && digits > 3 && name[digits] == '_';

    if (!numbered && name != k_enum_tag_name && name != k_optional_has_name && name != k_optional_value_name
        && name != k_extern_image_property) {
        return "";
    }

    return fmt::format(
        "'{}' is a name the compiler keeps for itself. An enum is read with 'match' or 'value()', and a value "
        "that may be absent with 'guard', '??' or '?->'.",
        name
    );
}

std::string AST::enum_payload_property_name(size_t case_ordinal, const std::string &field_name)
{
    return fmt::format("__c{}_{}", case_ordinal, field_name);
}

const AST::ComplexType::EnumCase *AST::ComplexType::case_owning_property(size_t property_index) const
{
    if (property_index == k_enum_tag_index) {
        return nullptr;
    }

    for (const EnumCase &entry : template_or_self()->enum_cases()) {
        if (property_index >= entry.first_payload_property
            && property_index < entry.first_payload_property + entry.payload_field_count) {
            return &entry;
        }
    }

    return nullptr;
}

AST::TypeParamDecl *AST::ComplexType::find_associated_type(const std::string &name) const
{
    for (TypeParamDecl *decl : _associated_types) {
        if (decl->name == name) {
            return decl;
        }
    }

    return nullptr;
}

bool AST::ComplexType::declares_type_param(const ValueType &type) const
{
    assert(type.is_type_param());

    // pointer membership, which is a stronger check than the bounds test it replaces: a parameter
    // of some *other* generic no longer passes just because the ordinals happen to line up
    const TypeParamDecl *param = type.get_type_param();
    for (const auto *declared : type_parameters) {
        if (declared == param) {
            return true;
        }
    }
    return false;
}

AST::ValueType AST::value_type_of(const ValueType &type)
{
    return type.is_pointer() ? type.pointee() : type;
}

AST::ValueType AST::borrow_target_of(const ValueType &type)
{
    if (type.is_pointer() && !type.is_nullable()) {
        return type.pointee();
    }

    return type;
}

AST::ValueType AST::target_type_of(const ValueType &type)
{
    ValueType target = type;
    while (target.is_pointer()) {
        target = target.pointee();
    }
    return target;
}

bool AST::is_implicitly_convertible(const ValueType &from, const ValueType &to)
{
    ValueType bare_from = ValueType::make_mutable(from);
    ValueType bare_to = ValueType::make_mutable(to);

    if (bare_from == bare_to) {
        return true;
    }

    // two C function pointers that C cannot tell apart. Echo's const on a by-value
    // parameter is not part of that convention
    if (bare_from.is_c_function() && bare_to.is_c_function()) {
        return c_function_signatures_match(bare_from.signature(), bare_to.signature());
    }

    // **a value widens into `T?`, and a `T?` never narrows back.** one direction only, and it is the same
    // asymmetry `T&` -> `ptr<T>` already has one arm down: widening discards a guarantee, which is always
    // safe, while narrowing *asserts* one and needs somewhere to put the failure
    //
    // so `Foo? $x = $foo;` and `f($foo)` against a `Foo?` parameter are free, and `Foo $y = $maybe;` is a
    // located error naming the three ways through - `guard`, `??`, `?->`. that refusal is the entire
    // safety story: a dead weak upgrades to `Foo?`, and there is no step from
    // to a `Foo` anybody can read
    //
    // pointer levels are excluded and keep their own arm below: on one of them this same flag is the
    // `ptr<T>` / `T&` distinction, which already has a rule and a narrowing that emits a runtime trap
    if (!bare_from.is_pointer() && !bare_to.is_pointer()
        && bare_to.is_nullable() && !bare_from.is_nullable()) {
        // **recursive, not an equality.** a value that converts to the payload converts to the optional -
        // `Drawable? $d = Circle(4)` widens twice, once to the interface and once into the absence - and
        // while this compared the payload exactly, the two steps could not be taken in one expression.
        // one arm rather than a list of pairs, so any conversion the payload accepts an optional accepts
        return is_implicitly_convertible(bare_from, ValueType::make_non_nullable(bare_to));
    }

    if (bare_from.is_pointer() && bare_to.is_pointer()) {
        // the pointee has to be the same type, but the target may add const to it: a `const
        // int32&` only promises to read, so every `int32&` satisfies it. going the other way
        // would launder the promise away, so it stays an error. this is what makes the doc's
        // recommended read-only parameter form usable at all (L229)
        const ValueType from_pointee = bare_from.pointee();
        const ValueType to_pointee = bare_to.pointee();

        const bool pointee_compatible =
            ValueType::make_mutable(from_pointee) == ValueType::make_mutable(to_pointee)
            && (to_pointee.is_const() || !from_pointee.is_const());

        if (!pointee_compatible) {
            return false;
        }

        // a borrow widens to a nullable pointer over the same pointee: `T&` is a `ptr<T>` that
        // happens to be known non-null, so the conversion only discards a guarantee. the
        // reverse asserts non-nullness and needs the explicit cast
        return bare_from.is_nullable() == bare_to.is_nullable() || bare_to.is_nullable();
    }

    // **a weak converts to nothing and nothing converts to a weak.** it reaches here only through the
    // equality above, which is what refuses `Foo $x = $w` and `weak<Foo> $w = $obj` alike. taking a weak
    // reference is a written operation - `&$obj`, `weak($obj)` - and reading one is `strong($w)`, because
    // both move a count and an implicit conversion that moved a count would be invisible at the site
    // that pays for it
    if (bare_from.is_weak() || bare_to.is_weak()) {
        return false;
    }

    // note there is deliberately no "a pointer converts to its pointee" rule. the auto-deref
    // that makes a pointer usable where its pointee is expected is a *read*, and the pointer
    // adjustment pass writes it into the tree as an explicit deref node - so by the time
    // anything asks this question, a value-position pointer read already has the pointee type
    // allowing it here would instead accept `$p = &$b`, quietly storing an address into the
    // pointee's slot where the doc requires an error (L87)
    return false;
}

bool AST::can_type_a_literal(const ValueType &type)
{
    return type.is_primitive() && !type.is_void() && !type.is_boolean_type();
}

bool AST::contains_type_param(const ValueType &type)
{
    return contains_type_param(type, nullptr);
}

bool AST::contains_type_param(const ValueType &type, const TypeParamDecl *param)
{
    if (type.is_type_param()) {
        // a null `param` is the coarse question - any parameter at all - so the two share one walk
        // rather than one being a copy of the other with a comparison added
        return param == nullptr || type.get_type_param() == param;
    }

    if (type.is_pointer()) {
        return contains_type_param(type.pointee(), param);
    }

    // recursive for the pointer's reason: a `weak<T>` is as unresolved as a `ptr<T>`, and answering
    // false here would have the monomorphizer stop chasing it and TypeLowering throw on the T far away
    if (type.is_weak()) {
        return contains_type_param(type.weak_target(), param);
    }

    // a `T[N]` is unresolved if the element is, or if the length is still a value parameter
    if (type.is_inline_array()) {
        return contains_type_param(type.array_element(), param)
            || contains_type_param(type.array_length(), param);
    }

    if (type.is_simd()) {
        return contains_type_param(type.simd_element(), param)
            || contains_type_param(type.simd_length(), param);
    }

    // structurally, like a pointer: `function<void(T)>` is as unresolved as `ptr<T>` is. answering
    // false here would make the monomorphizer stop chasing it and TypeLowering throw on the T far away.
    // a C function pointer is the same walk over the same signature
    if (type.has_signature()) {
        if (contains_type_param(type.signature().return_type, param)) {
            return true;
        }

        for (const auto &parameter_type : type.signature().parameter_types) {
            if (contains_type_param(parameter_type, param)) {
                return true;
            }
        }

        return false;
    }

    // a tagged optional is a layout with no template, so the instantiation arm below cannot
    // see it. `Box<T>?` is as unresolved as `Box<T>` and as `ptr<T>`: answering false here
    // lets rederive_stale_variable_types skip `$q = $m->b` and TypeChecker stay silent too
    if (type.is_wrapped_optional()) {
        return contains_type_param(type.optional_payload(), param);
    }

    // a generic application is unresolved if any of its arguments still is
    if (type.has_complex_type()) {
        ComplexType *ct = type.get_complex_type();
        if (ct && ct->is_instantiated()) {
            for (const auto &arg : ct->instantiation_args) {
                if (contains_type_param(arg, param)) {
                    return true;
                }
            }
        }
    }

    return false;
}

size_t AST::generic_application_depth(const ValueType &type)
{
    // wrappers are intern keys, same as a generic application: dump<ptr<T>> grows
    // through a pointer, not through Box
    if (type.is_pointer()) {
        return generic_application_depth(type.pointee()) + 1;
    }

    if (type.is_weak()) {
        return generic_application_depth(type.weak_target()) + 1;
    }

    if (type.is_inline_array()) {
        return std::max(
            generic_application_depth(type.array_element()),
            generic_application_depth(type.array_length())
        ) + 1;
    }

    if (type.is_simd()) {
        return std::max(
            generic_application_depth(type.simd_element()),
            generic_application_depth(type.simd_length())
        ) + 1;
    }

    if (type.has_signature()) {
        size_t depth = generic_application_depth(type.signature().return_type);

        for (const auto &parameter_type : type.signature().parameter_types) {
            depth = std::max(depth, generic_application_depth(parameter_type));
        }

        return depth + 1;
    }

    if (type.is_wrapped_optional()) {
        return generic_application_depth(type.optional_payload()) + 1;
    }

    if (type.has_complex_type()) {
        ComplexType *ct = type.get_complex_type();
        if (ct != nullptr && ct->is_instantiated()) {
            size_t inner = 0;
            for (const auto &arg : ct->instantiation_args) {
                inner = std::max(inner, generic_application_depth(arg));
            }

            return inner + 1;
        }
    }

    return 0;
}

// flags live on the ValueType, not on the interned layout. every rebuild arm mints a bare type
// and must copy them from the source: copying only const is how `Box<T>?` became `Box<int32>`
// in every instance, and how `extern function<void(T)>?` would have done the same through the
// signature arm
//
// const first, then nullability, matching the type-parameter arm. where the const lands on a
// tagged pair is not decided here: get_or_create_optional owns that, and answers a const pair
// over a mutable payload either way. OR'd rather than re-derived, so a bound type that is already
// nullable stays so - `T?` with T := Node? is a Node?, which is idempotence
//
// the pointer skip is the borrow rule: a pointer level spells this bit with `ptr<T>` vs `T&`,
// so setting it on a borrow would silently turn it into a nullable pointer. `T?` with
// T := int32& is a case the grammar has no spelling for anyway. get_or_create_optional then
// decides which spelling the bound type takes - flag or tagged pair - the same question
// parse_nullable_suffix asks, asked again because only now is T known
static AST::ValueType with_level_flags(AST::ValueType rebuilt, const AST::ValueType &source, AST::TypeRegistry &registry)
{
    if (source.is_const()) {
        rebuilt = AST::ValueType::make_const(rebuilt);
    }

    if (source.is_nullable() && !rebuilt.is_pointer()) {
        rebuilt = registry.get_or_create_optional(rebuilt);
    }

    return rebuilt;
}

AST::ValueType AST::substitute_type(const ValueType &type, const TypeSubstitution &subst, TypeRegistry &registry)
{
    // a type-parameter reference resolves to its bound type, carrying the reference's flags
    // an *unbound* parameter is returned unchanged rather than asserting: that is what makes a
    // partial substitution well defined, so a generic member of a generic owner can have the
    // owner's parameters resolved while its own stay generic. the arity check sits in
    // TypeSubstitution::positional, which knows what full coverage means
    // a pointer substitutes through its pointee and is rebuilt, so `ptr<T>` with T := ptr<int>
    // now yields ptr<ptr<int>> instead of collapsing onto a single idempotent flag
    if (type.is_pointer()) {
        ValueType inner = substitute_type(type.pointee(), subst, registry);
        return with_level_flags(ValueType::make_pointer(inner, type.is_nullable()), type, registry);
    }

    // and a weak substitutes through its target, so `weak<T>` inside a template becomes `weak<Node>` in
    // the instance. an *unbound* target is rebuilt unchanged rather than skipped, for the reason the
    // pointer arm is rebuilt: partial substitution has to stay well defined
    if (type.is_weak()) {
        ValueType inner = substitute_type(type.weak_target(), subst, registry);

        // a target that substituted to something uncounted is not this function's to report - the
        // constraint that admits only a class belongs at the declaration, and rebuilding here would
        // trip make_weak's assert on a program that merely has a diagnostic waiting for it
        if (!inner.is_class() && !inner.is_type_param()) {
            return type;
        }

        return with_level_flags(ValueType::make_weak(inner), type, registry);
    }

    // and structurally through a signature, for the same reason - returning it unchanged would leave
    // `function<void(T)>` generic forever inside an instantiated body. a C function pointer rebuilds
    // through make_c_function so the kind survives
    if (type.has_signature()) {
        // a concrete signature substitutes to itself, and rebuilding one mints a fresh
        // shared_ptr that then compares structurally rather than by identity. asked here rather
        // than at the top: the arms above are cheap to redo, a signature is not
        if (!contains_type_param(type)) {
            return type;
        }

        std::vector<ValueType> params;
        params.reserve(type.signature().parameter_types.size());

        for (const auto &param : type.signature().parameter_types) {
            params.push_back(substitute_type(param, subst, registry));
        }

        const ValueType ret = substitute_type(type.signature().return_type, subst, registry);
        ValueType result = type.is_c_function()
            ? ValueType::make_c_function(ret, std::move(params))
            : ValueType::make_callable(ret, std::move(params));

        return with_level_flags(result, type, registry);
    }

    if (type.is_type_param()) {
        const ValueType *bound = subst.lookup(type.get_type_param());
        if (!bound) {
            return type;
        }

        // **every flag on the reference carries over**, because a flag describes the level it sits on
        // and this level is being replaced by what it named. `const T` with T := Node is a
        // `const Node`, and `T?` is a `Node?` - both are properties the *use* declared, not the
        // bound type's to have
        return with_level_flags(*bound, type, registry);
    }

    // `T[N]` substitutes through both halves and is rebuilt, so `T[N]` with T := int32, N := 4
    // becomes `int32[4]` rather than keeping the template's spelling
    if (type.is_inline_array()) {
        ValueType element = substitute_type(type.array_element(), subst, registry);
        ValueType length = substitute_type(type.array_length(), subst, registry);
        return with_level_flags(ValueType::make_inline_array(std::move(element), std::move(length)), type, registry);
    }

    if (type.is_simd()) {
        ValueType element = substitute_type(type.simd_element(), subst, registry);
        ValueType length = substitute_type(type.simd_length(), subst, registry);
        return with_level_flags(ValueType::make_simd(std::move(element), std::move(length)), type, registry);
    }

    // the two arms that substitute *through* a layout, sharing the one pointer they both need - and
    // mutually exclusive, an optional carrying no template and an instantiation not being one. the null
    // check is the instantiation arm's own, kept rather than dropped: has_complex_type() is a kind test
    ComplexType *ct = type.has_complex_type() ? type.get_complex_type() : nullptr;

    if (ct != nullptr) {
        // **a tagged optional is substituted through its payload.** it has a ComplexType and no template, so
        // the instantiation arm below cannot see it - and `optional<T>` has to become `optional<int32>` or a
        // generic holding one would keep the template's payload forever
        if (ct->is_optional) {
            const ValueType payload = substitute_type(type.optional_payload(), subst, registry);

            // **nothing to re-intern when nothing moved**, which is the common case rather than a corner: a
            // concrete `int32?` written in a template body is substituted once per instantiation and comes
            // back identical every time. the instantiation arm below is spared the same work by its
            // `is_instantiated()` guard, and this is that guard's equivalent
            if (payload == type.optional_payload()) {
                return type;
            }

            return with_level_flags(registry.get_or_create_optional(payload), type, registry);
        }

        // a generic application: recursively substitute its arguments, then re-intern
        if (ct->is_instantiated()) {
            std::vector<ValueType> resolved_args;
            resolved_args.reserve(ct->instantiation_args.size());
            for (const auto &arg : ct->instantiation_args) {
                resolved_args.push_back(substitute_type(arg, subst, registry));
            }
            ComplexType *inst = registry.get_or_create_instantiation(ct->template_ref, resolved_args);
            return with_level_flags(ValueType::make_complex(inst), type, registry);
        }
    }

    // primitives and already-concrete types are unchanged
    return type;
}

// structural, and recursive through every part: this is what makes two independently written
// `function<void(int32)>`s one type, which is the whole point of the callable kind being structural
bool AST::CallableSignature::operator==(const AST::CallableSignature &other) const
{
    if (parameter_types.size() != other.parameter_types.size()) {
        return false;
    }

    if (!(return_type == other.return_type)) {
        return false;
    }

    for (size_t i = 0; i < parameter_types.size(); i++) {
        if (!(parameter_types[i] == other.parameter_types[i])) {
            return false;
        }
    }

    return true;
}

namespace
{
    const char *k_void_value_sentence =
        "'void' is not a value type - a function that returns nothing says ': void'";
}

std::optional<std::string> AST::void_as_value_refusal(const ValueType &type)
{
    const ValueType bare = ValueType::make_mutable(type);

    if (bare.is_void()) {
        return std::string(k_void_value_sentence);
    }

    return nested_void_as_value_refusal(bare);
}

std::optional<std::string> AST::nested_void_as_value_refusal(const ValueType &type)
{
    const ValueType bare = ValueType::make_mutable(type);

    if (bare.is_pointer()) {
        return void_as_value_refusal(bare.pointee());
    }

    if (bare.is_wrapped_optional()) {
        return void_as_value_refusal(bare.optional_payload());
    }

    if (bare.is_inline_array()) {
        return void_as_value_refusal(bare.array_element());
    }

    if (bare.is_simd()) {
        return void_as_value_refusal(bare.simd_element());
    }

    if (bare.has_complex_type()) {
        const ComplexType *ct = bare.get_complex_type();
        if (ct != nullptr) {
            for (const ValueType &arg : ct->instantiation_args) {
                if (auto refusal = void_as_value_refusal(arg)) {
                    return refusal;
                }
            }
        }
    }

    if (bare.has_signature()) {
        const CallableSignature &sig = bare.signature();
        for (const ValueType &param : sig.parameter_types) {
            if (auto refusal = void_as_value_refusal(param)) {
                return refusal;
            }
        }

        return nested_void_as_value_refusal(sig.return_type);
    }

    return std::nullopt;
}

std::optional<std::string> AST::bare_generic_type_refusal(const ValueType &type)
{
    // a template is the ComplexType with type_parameters and no template_ref.
    // instantiations clear the list, so is_generic() is exactly "this is the template"
    const ValueType bare = ValueType::make_mutable(type);

    if (bare.has_complex_type()) {
        const ComplexType *ct = bare.get_complex_type();
        if (ct != nullptr && ct->is_generic()) {
            const std::string spelling = ct->namespaced_name();
            return fmt::format(
                "'{}' is generic, so it needs its type arguments - write '{}<...>'.",
                spelling, spelling
            );
        }

        if (ct != nullptr) {
            for (const ValueType &arg : ct->instantiation_args) {
                if (auto refusal = bare_generic_type_refusal(arg)) {
                    return refusal;
                }
            }
        }
    }

    if (bare.is_pointer()) {
        return bare_generic_type_refusal(bare.pointee());
    }

    if (bare.is_weak()) {
        return bare_generic_type_refusal(bare.weak_target());
    }

    if (bare.is_wrapped_optional()) {
        return bare_generic_type_refusal(bare.optional_payload());
    }

    if (bare.is_inline_array()) {
        return bare_generic_type_refusal(bare.array_element());
    }

    if (bare.is_simd()) {
        if (auto refusal = bare_generic_type_refusal(bare.simd_element())) {
            return refusal;
        }

        return bare_generic_type_refusal(bare.simd_length());
    }

    if (bare.has_signature()) {
        const CallableSignature &sig = bare.signature();
        for (const ValueType &param : sig.parameter_types) {
            if (auto refusal = bare_generic_type_refusal(param)) {
                return refusal;
            }
        }

        return bare_generic_type_refusal(sig.return_type);
    }

    return std::nullopt;
}
