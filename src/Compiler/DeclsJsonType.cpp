#include "Compiler/DeclsJsonType.h"

#include "AST/ASTCoreTypes.h"
#include "AST/ASTTypeParam.h"
#include "AST/ASTValueType.h"

namespace
{
    typedef nlohmann::ordered_json Json;

    Json json_type_shape(const AST::ValueType &type, const AST::CoreTypes &core)
    {
        if (type.is_unknown()) {
            return { { "kind", "named" }, { "name", "unknown" } };
        }

        if (type.is_wrapped_optional()) {
            return { { "kind", "optional" }, { "of", Compiler::decls_type_json(type.optional_payload(), core) } };
        }

        if (type.is_nullable() && !type.is_pointer() && !type.is_weak() && !type.is_c_function()) {
            return {
                { "kind", "optional" },
                { "of", Compiler::decls_type_json(AST::ValueType::make_non_nullable(type), core) },
            };
        }

        if (type.is_pointer() || type.is_weak()) {
            const AST::ValueType &inner = type.is_weak() ? type.weak_target() : type.pointee();
            return {
                { "kind", "ptr" },
                { "to", Compiler::decls_type_json(inner, core) },
                { "borrow", type.is_pointer() && !type.is_nullable() },
                { "weak", type.is_weak() },
                { "const", type.is_const() },
                { "nullable", type.is_nullable() },
            };
        }

        if (type.has_signature()) {
            const AST::CallableSignature &sig = type.signature();
            Json params = Json::array();

            for (const AST::ValueType &param : sig.parameter_types) {
                params.push_back(Compiler::decls_type_json(param, core));
            }

            return {
                { "kind", "function" },
                { "return", Compiler::decls_type_json(sig.return_type, core) },
                { "params", std::move(params) },
                { "extern", type.is_c_function() },
            };
        }

        if (type.is_primitive()) {
            return {
                { "kind", "prim" },
                { "name", AST::get_primitive_name(type.get_primitive_type()) },
            };
        }

        if (type.is_type_param()) {
            return { { "kind", "named" }, { "name", type.get_type_param()->name } };
        }

        if (type.is_simd()) {
            return {
                { "kind", "named" },
                { "name", "simd" },
                { "args", Json::array({
                    Compiler::decls_type_json(type.simd_element(), core),
                    Compiler::decls_type_json(type.simd_length(), core),
                }) },
            };
        }

        if (type.is_inline_array()) {
            return {
                { "kind", "named" },
                { "name", "inline_array" },
                { "args", Json::array({
                    Compiler::decls_type_json(type.array_element(), core),
                    Compiler::decls_type_json(type.array_length(), core),
                }) },
            };
        }

        // an inline array's length, a vector's lanes, a written value argument: part of the type's identity
        if (type.is_const_value()) {
            return {
                { "kind", "value" },
                { "type", AST::get_primitive_name(type.const_value_primitive()) },
                { "bits", type.const_value_bits() },
            };
        }

        if (!type.has_complex_type()) {
            return { { "kind", "named" }, { "name", "unknown" } };
        }

        const AST::ComplexType *ct = type.get_complex_type();
        const AST::ComplexType *tmpl = ct->template_or_self();

        if (core.is_string(AST::ValueType::make_mutable(type))) {
            return { { "kind", "string" } };
        }

        if (tmpl == core.declared_template(AST::CoreTypeKind::t_array)) {
            Json of = ct->instantiation_args.empty()
                ? Json { { "kind", "named" }, { "name", "unknown" } }
                : Compiler::decls_type_json(ct->instantiation_args[0], core);
            return { { "kind", "array" }, { "of", std::move(of) } };
        }

        if (tmpl == core.declared_template(AST::CoreTypeKind::t_map)) {
            Json out = { { "kind", "map" } };

            if (ct->instantiation_args.size() >= 2) {
                out["key"] = Compiler::decls_type_json(ct->instantiation_args[0], core);
                out["value"] = Compiler::decls_type_json(ct->instantiation_args[1], core);
            }

            return out;
        }

        Json out = { { "kind", "named" }, { "name", tmpl->namespaced_name() } };

        if (!ct->instantiation_args.empty()) {
            Json args = Json::array();

            for (const AST::ValueType &arg : ct->instantiation_args) {
                args.push_back(Compiler::decls_type_json(arg, core));
            }

            out["args"] = std::move(args);
        }

        return out;
    }
};

nlohmann::ordered_json Compiler::decls_type_json(const AST::ValueType &type, const AST::CoreTypes &core)
{
    Json out = json_type_shape(type, core);

    if (type.is_const() && !type.is_pointer() && !type.is_weak() && out.is_object() && !out.contains("const")) {
        out["const"] = true;
    }

    return out;
}
