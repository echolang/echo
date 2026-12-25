#include "Compiler/AbiDiff.h"

#include "Compiler/HostTool.h"

#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string_view>

typedef nlohmann::json Json;

namespace
{
    // one public declaration, under the name a program reaches it by
    struct Surface
    {
        std::map<std::string, Json> callables;
        std::map<std::string, Json> types;
        std::map<std::string, Json> constants;

        // the frozen types no program names, which a public one may still hold by value
        std::map<std::string, Json> held;
        int64_t abi = 0;
        std::string name;
    };

    // a type as Echo spells it, from the shape `-p decls` prints. unknown shapes dump as-is
    std::string spelled(const Json &type)
    {
        if (!type.is_object()) {
            return type.dump();
        }

        const std::string kind = type.value("kind", std::string());
        const std::string constness = type.value("const", false) ? "const " : "";
        const auto list = [](const Json &types) {
            std::string out;

            for (const Json &each : types) {
                out += (out.empty() ? "" : ", ") + spelled(each);
            }

            return out;
        };

        if (kind == "prim" || kind == "named") {
            const Json args = type.value("args", Json::array());
            return constness + type.value("name", std::string()) + (args.empty() ? "" : "<" + list(args) + ">");
        }

        if (kind == "string") {
            return constness + "string";
        }

        if (kind == "optional") {
            return constness + spelled(type.value("of", Json())) + "?";
        }

        if (kind == "array") {
            return constness + "array<" + spelled(type.value("of", Json())) + ">";
        }

        if (kind == "map") {
            return constness + "map<" + spelled(type.value("key", Json())) + ", " + spelled(type.value("value", Json())) + ">";
        }

        if (kind == "ptr") {
            const std::string to = spelled(type.value("to", Json()));

            if (type.value("weak", false)) {
                return constness + "weak<" + to + ">";
            }

            return type.value("borrow", false) ? constness + to + "&" : constness + "ptr<" + to + ">";
        }

        if (kind == "value") {
            return std::to_string(type.value("bits", uint64_t(0)));
        }

        if (kind == "function") {
            const std::string prefix = type.value("extern", false) ? "extern function<" : "function<";
            return constness + prefix + spelled(type.value("return", Json())) + "(" + list(type.value("params", Json::array())) + ")>";
        }

        return type.dump();
    }

    // a value as its source text, or `none` where there is none
    std::string text_of(const Json &value)
    {
        return value.is_string() ? value.get<std::string>() : "none";
    }

    std::string qualified_of(const Json &decl)
    {
        return decl.value("qualified", std::string());
    }

    // a callable as a human reads it: name, labels, parameter types, const receiver
    std::string signature_of(const Json &callable)
    {
        std::string key = qualified_of(callable) + "(";
        bool first = true;

        for (const Json &param : callable.value("params", Json::array())) {
            const Json label = param.value("label", Json());
            key += (first ? "" : ", ") + (label.is_string() ? label.get<std::string>() + ": " : "")
                + spelled(param.value("type", Json()));
            first = false;
        }

        return key + (callable.value("const", false) ? ") const" : ")");
    }

    // what a program calls a callable by: its symbol. a generic has none (the program mints instances),
    // so it is signature plus kind. the return type is in neither, so a retyped return is a change to one key
    std::string callable_key(const Json &callable)
    {
        const Json symbol = callable.value("symbol", Json());

        if (symbol.is_string()) {
            return symbol.get<std::string>();
        }

        return signature_of(callable) + " " + callable.value("kind", std::string());
    }

    // a declaration as a human reads it
    std::string display_of(const Json &decl)
    {
        return decl.contains("params") ? signature_of(decl) : qualified_of(decl);
    }

    // what a program built from the interface is promised: public, and not `#[spi]`
    bool is_public(const Json &decl)
    {
        return decl.value("visibility", std::string()) == "public" && !decl.value("spi", false);
    }

    // the public ones of `list`, each under the key a program reaches it by
    void collect_public(const Json &list, std::map<std::string, Json> &into, std::string (*key_of)(const Json &))
    {
        for (const Json &decl : list) {
            if (is_public(decl)) {
                into[key_of(decl)] = decl;
            }
        }
    }

    // what `now` has and `was` has not, short of what `answered` already reported: a program built before
    // could not have named these
    void report_added(
        const std::map<std::string, Json> &was,
        const std::map<std::string, Json> &now,
        const std::set<std::string> &answered,
        std::vector<Compiler::AbiChange> &out
    )
    {
        for (const auto &entry : now) {
            if (was.count(entry.first) == 0 && answered.count(entry.first) == 0) {
                out.push_back(Compiler::AbiChange{ false, fmt::format("{} was added", display_of(entry.second)) });
            }
        }
    }

    bool read_surface(const std::string &decls, const std::string &manifest, Surface &out, std::string &error)
    {
        const Json read_manifest = Json::parse(manifest, nullptr, false);
        const Json read_decls = Json::parse(decls, nullptr, false);

        if (read_manifest.is_discarded() || read_decls.is_discarded()) {
            error = "an interface did not read as the JSON echoc prints for it";
            return false;
        }

        out.name = read_manifest.value("name", std::string());

        for (const Json &target : read_manifest.value("targets", Json::array())) {
            if (target.value("kind", std::string()) == "framework") {
                out.abi = target.value("abi", int64_t(0));
            }
        }

        if (out.abi == 0) {
            error = fmt::format("'{}' declares no framework target, so it is not a framework's interface", out.name);
            return false;
        }

        // a private member is promised only as far as a public alias offers one of its types
        std::set<std::string> offered;

        for (const Json &module : read_decls.value("modules", Json::array())) {
            if (module.value("framework", std::string()) != out.name || module.value("framework_private", false)) {
                continue;
            }

            for (const Json &decl : module.value("declarations", Json::array())) {
                const Json target = decl.value("target", Json());

                if (decl.value("kind", std::string()) == "type alias" && is_public(decl) && target.is_object()) {
                    offered.insert(target.value("name", std::string()));
                }
            }
        }

        // every module of the framework, keyed by the root's name
        for (const Json &module : read_decls.value("modules", Json::array())) {
            if (module.value("framework", std::string()) != out.name) {
                continue;
            }

            const bool hidden = module.value("framework_private", false);

            for (const Json &decl : module.value("declarations", Json::array())) {
                if (!is_public(decl) || (hidden && offered.count(qualified_of(decl)) == 0)) {
                    if (decl.value("frozen", false)) {
                        out.held[qualified_of(decl)] = decl;
                    }

                    continue;
                }

                const std::string kind = decl.value("kind", std::string());

                if (kind == "function") {
                    out.callables[callable_key(decl)] = decl;
                    continue;
                }

                if (kind == "const") {
                    out.constants[qualified_of(decl)] = decl;
                    continue;
                }

                out.types[qualified_of(decl)] = decl;

                collect_public(decl.value("constants", Json::array()), out.constants, qualified_of);
                collect_public(decl.value("constructors", Json::array()), out.callables, callable_key);
                collect_public(decl.value("methods", Json::array()), out.callables, callable_key);
            }
        }

        return true;
    }

    // what of a declaration a program built before cannot see, or what is compared by name below. every
    // other key that differs is a break, one nobody here has heard of included
    const std::set<std::string> k_type_keys {
        "kind", "name", "qualified", "visibility", "spi", "file", "line", "column", "doc", "tools", "generics",
        "conforms", "frozen", "constants", "backing", "cases", "requirements", "fields", "members", "constructors",
        "methods", "destructor", "copies", "init", "init_compiled_in", "maps", "target",
    };

    const std::set<std::string> k_field_keys {
        "name", "visibility", "static", "type", "line", "default", "default_value", "doc", "tools",
    };

    const std::set<std::string> k_case_keys {
        "name", "discriminant", "payload", "line", "doc", "value", "indirect",
    };

    // `default` is a requirement's body, compared where the requirements are. `unsafe` asks for a word in the
    // caller's source, and nothing of a program built before
    const std::set<std::string> k_callable_keys {
        "kind", "name", "qualified", "owner", "const", "visibility", "spi", "file", "line", "column", "doc", "tools",
        "export", "symbol", "params", "return", "generics", "default", "link", "moves_receiver", "moves", "names",
        "compiled_in", "unsafe",
    };

    const std::set<std::string> k_param_keys { "name", "type", "default", "default_value" };

    // the keys of `was` and `now` that differ, short of `known`
    std::vector<std::string> unlike_keys(const Json &was, const Json &now, const std::set<std::string> &known)
    {
        std::set<std::string> keys;

        for (const Json *side : { &was, &now }) {
            for (const auto &entry : side->items()) {
                keys.insert(entry.key());
            }
        }

        std::vector<std::string> unlike;

        for (const std::string &key : keys) {
            if (known.count(key) == 0 && was.value(key, Json()) != now.value(key, Json())) {
                unlike.push_back(key);
            }
        }

        return unlike;
    }

    // two spellings of one shape. the shape itself is asked too, which may say more than its spelling
    bool same_type(const Json &was, const Json &now)
    {
        return was.value("type", Json()) == now.value("type", Json());
    }

    std::vector<Json> stored_fields(const Json &type)
    {
        std::vector<Json> fields;

        for (const Json &field : type.value("fields", Json::array())) {
            if (!field.value("static", false)) {
                fields.push_back(field);
            }
        }

        return fields;
    }

    // the layout a frozen type promised: each field's name and type, in order
    bool same_fields(const Json &was, const Json &now)
    {
        const std::vector<Json> before = stored_fields(was);
        const std::vector<Json> after = stored_fields(now);

        return before.size() == after.size() && std::equal(before.begin(), before.end(), after.begin(), [](const Json &a, const Json &b) {
            return a.value("name", Json()) == b.value("name", Json()) && same_type(a, b) && unlike_keys(a, b, k_field_keys).empty();
        });
    }

    std::map<std::string, Json> cases_of(const Json &type)
    {
        std::map<std::string, Json> cases;

        for (const Json &entry : type.value("cases", Json::array())) {
            cases[entry.value("name", std::string())] = entry;
        }

        return cases;
    }

    // a case's payload as its field types, in order
    std::vector<Json> payload_of(const Json &entry)
    {
        std::vector<Json> fields;

        for (const Json &field : entry.value("payload", Json::array())) {
            fields.push_back(field.value("type", Json()));
        }

        return fields;
    }

    // an extern interface's table: each slot's link name, signature and return, in order
    std::vector<std::string> requirements_of(const Json &type)
    {
        std::vector<std::string> slots;

        for (const Json &requirement : type.value("requirements", Json::array())) {
            const std::string link = requirement.value("link", std::string());
            slots.push_back(link + " " + signature_of(requirement) + " : " + spelled(requirement.value("return", Json())));
        }

        return slots;
    }

    // a value a program compiles in: one built before keeps the old one
    Compiler::AbiChange kept_value(
        const std::string &subject,
        const std::string &now,
        const std::string &was,
        std::string_view keeps = "keeps"
    )
    {
        return Compiler::AbiChange{ false, fmt::format(
            "{} is {} now, and was {}: a program built before {} {}",
            subject, now, was, keeps, was
        ) };
    }

    // a parameter's default is evaluated by the caller, so a program built before keeps passing the old one
    void compare_defaults(const std::string &signature, const Json &was, const Json &now, std::vector<Compiler::AbiChange> &out)
    {
        const Json before = was.value("params", Json::array());
        const Json after = now.value("params", Json::array());

        for (size_t i = 0; i < before.size() && i < after.size(); ++i) {
            const Json old_default = before[i].value("default_value", Json());
            const Json new_default = after[i].value("default_value", Json());

            if (old_default == new_default) {
                continue;
            }

            const std::string param = before[i].value("name", std::string());
            const std::string old_text = text_of(old_default);
            const std::string new_text = text_of(new_default);

            out.push_back(kept_value(
                fmt::format("the default of '{}' in {}", param, signature),
                new_text,
                old_text,
                "keeps passing"
            ));
        }
    }

    // what a field or a static starts as is compiled into the program and into the image. a static is one
    // storage between them, seated by whoever reads it first
    void compare_field_values(const std::string &type, const Json &was, const Json &now, std::vector<Compiler::AbiChange> &out)
    {
        const Json after = now.value("fields", Json::array());
        const bool image_constructs = !was.value("constructors", Json::array()).empty();

        for (const Json &field : was.value("fields", Json::array())) {
            const std::string name = field.value("name", std::string());
            const bool is_static = field.value("static", false);

            // a private static is the image's alone, and so is what a written constructor starts with
            if (is_static ? !is_public(field) : image_constructs) {
                continue;
            }

            const auto found = std::find_if(after.begin(), after.end(), [&](const Json &one) {
                return one.value("name", std::string()) == name;
            });

            if (found == after.end() || field.value("default_value", Json()) == found->value("default_value", Json())) {
                continue;
            }

            out.push_back(kept_value(
                fmt::format("what {}::${} starts as", type, name),
                text_of(found->value("default_value", Json())),
                text_of(field.value("default_value", Json())),
                is_static ? "may still start it at" : "still starts it at"
            ));
        }
    }

    // a public static is one storage of the program and the image, whatever type it is in
    void compare_statics(const std::string &type, const Json &was, const Json &now, std::vector<Compiler::AbiChange> &out)
    {
        const Json after = now.value("fields", Json::array());

        for (const Json &field : was.value("fields", Json::array())) {
            if (!field.value("static", false) || !is_public(field)) {
                continue;
            }

            const std::string name = field.value("name", std::string());
            const auto found = std::find_if(after.begin(), after.end(), [&](const Json &one) {
                return one.value("static", false) && is_public(one) && one.value("name", std::string()) == name;
            });

            if (found == after.end()) {
                out.push_back(Compiler::AbiChange{ true, fmt::format("{}::${} was removed", type, name) });
            }
            else if (!same_type(field, *found) || !unlike_keys(field, *found, k_field_keys).empty()) {
                out.push_back(Compiler::AbiChange{ true, fmt::format("{}::${} has another type", type, name) });
            }
        }
    }

    // how a value is made, copied and ended is compiled into the program that holds one
    void compare_ownership(const std::string &name, const Json &was, const Json &now, std::vector<Compiler::AbiChange> &out)
    {
        const auto add = [&](const std::string &what) {
            out.push_back(Compiler::AbiChange{ true, fmt::format("{} {}, and it is '#[frozen]'", name, what) });
        };

        const auto has = [](const Json &type, const char *key) { return type.value(key, false); };

        if (has(was, "destructor") != has(now, "destructor")) {
            add(has(now, "destructor") ? "has a destructor now" : "has no destructor any more");
        }

        if (has(was, "copies") != has(now, "copies")) {
            add(has(now, "copies") ? "has a copy constructor now" : "has no copy constructor any more");
        }

        if (was.contains("init") != now.contains("init")) {
            add(now.contains("init") ? "has an 'init' now" : "has no 'init' any more");
        }
        else if (was.value("init", Json()) != now.value("init", Json())) {
            add("works out other fields in its 'init'");
        }
        else if (was.contains("init_compiled_in") && was.value("init_compiled_in", Json()) != now.value("init_compiled_in", Json())) {
            out.push_back(Compiler::AbiChange{ false, fmt::format(
                "the 'init' of {} changed, and a program built before keeps the one it compiled in",
                name
            ) });
        }
    }

    // what holds of a value of any type a program names, whoever knows its layout
    void compare_nature(const std::string &name, const Json &was, const Json &now, std::vector<Compiler::AbiChange> &out)
    {
        for (const std::string &key : unlike_keys(was, now, k_type_keys)) {
            out.push_back(Compiler::AbiChange{ true, fmt::format("{} is declared otherwise: '{}' differs", name, key) });
        }

        const Json generics = was.value("generics", Json::array());
        const Json generics_now = now.value("generics", Json::array());

        if (generics.size() != generics_now.size()) {
            out.push_back(Compiler::AbiChange{ true, fmt::format("{} takes other type parameters", name) });
        }
        else if (generics != generics_now) {
            out.push_back(Compiler::AbiChange{ false, fmt::format("the constraints of {} changed", name) });
        }

        const Json before = was.value("conforms", Json::array());
        const Json after = now.value("conforms", Json::array());

        for (const Json &interface : before) {
            if (std::find(after.begin(), after.end(), interface) == after.end()) {
                out.push_back(Compiler::AbiChange{ true, fmt::format("{} is no '{}' any more", name, spelled(interface)) });
            }
        }

        for (const Json &interface : after) {
            if (std::find(before.begin(), before.end(), interface) == before.end()) {
                out.push_back(Compiler::AbiChange{ false, fmt::format("{} is a '{}' now", name, spelled(interface)) });
            }
        }
    }

    // a named map's table is compiled into the program that asks it
    void compare_maps(const std::string &name, const Json &was, const Json &now, std::vector<Compiler::AbiChange> &out)
    {
        const Json after = now.value("maps", Json::array());

        for (const Json &map : was.value("maps", Json::array())) {
            if (!is_public(map)) {
                continue;
            }

            const std::string subject = name + "::" + map.value("name", std::string());
            const auto found = std::find_if(after.begin(), after.end(), [&](const Json &one) {
                return is_public(one) && one.value("name", Json()) == map.value("name", Json());
            });

            if (found == after.end()) {
                out.push_back(Compiler::AbiChange{ false, fmt::format(
                    "the map {} was removed, and a program built before keeps the one it had",
                    subject
                ) });
                continue;
            }

            if (map.value("range", Json()) != found->value("range", Json())) {
                out.push_back(Compiler::AbiChange{ false, fmt::format(
                    "the map {} answers '{}' now, and a program built before keeps the one it had",
                    subject, found->value("range", std::string())
                ) });
                continue;
            }

            const Json entries = map.value("entries", Json::object());
            const Json entries_now = found->value("entries", Json::object());

            for (const auto &entry : entries.items()) {
                const Json became = entries_now.value(entry.key(), Json());

                if (became != entry.value()) {
                    out.push_back(kept_value(fmt::format("{} of '{}'", subject, entry.key()), text_of(became), text_of(entry.value())));
                }
            }
        }
    }

    // what a caller compiled in beside the symbol: how each argument arrives, and what it read off the body
    void compare_calls(const std::string &signature, const Json &was, const Json &now, std::vector<Compiler::AbiChange> &out)
    {
        const auto add = [&](const std::string &what) {
            out.push_back(Compiler::AbiChange{ true, fmt::format("{} {}", signature, what) });
        };

        if (was.value("return", Json()) != now.value("return", Json())) {
            add("returns another type");
        }

        const Json before = was.value("params", Json::array());
        const Json after = now.value("params", Json::array());

        for (size_t i = 0; i < before.size() && i < after.size(); ++i) {
            if (!same_type(before[i], after[i]) || !unlike_keys(before[i], after[i], k_param_keys).empty()) {
                add(fmt::format("takes '{}' in another way", before[i].value("name", std::string())));
            }
        }

        if (was.value("const", false) && !now.value("const", false)) {
            add("may write its receiver now");
        }

        if (was.value("moves_receiver", false) != now.value("moves_receiver", false)
            || was.value("moves", Json()) != now.value("moves", Json())) {
            add("takes something else out of its receiver, which its callers end");
        }

        if (was.contains("names") && was.value("names", Json()) != now.value("names", Json())) {
            add("answers another place of its receiver, and its callers move out of the one it named");
        }

        if (was.value("export", Json()).is_string() && was.value("export", Json()) != now.value("export", Json())) {
            add(fmt::format("is no longer exported as '{}'", was.value("export", std::string())));
        }

        // null too where a later image keeps the body to itself, and the program still has its own
        if (was.contains("compiled_in") && was.value("compiled_in", Json()) != now.value("compiled_in", Json())) {
            out.push_back(Compiler::AbiChange{ false, fmt::format(
                "the body of {} changed, and a program built before keeps the one it compiled in",
                signature
            ) });
        }

        for (const std::string &key : unlike_keys(was, now, k_callable_keys)) {
            add(fmt::format("is declared otherwise: '{}' differs", key));
        }
    }

    void compare_type(const std::string &name, const Json &was, const Json &now, std::vector<Compiler::AbiChange> &out)
    {
        const auto add = [&out](bool breaking, std::string message) {
            out.push_back(Compiler::AbiChange{ breaking, std::move(message) });
        };

        const std::string kind = was.value("kind", std::string());

        if (kind != now.value("kind", std::string())) {
            const std::string became = now.value("kind", std::string());
            add(true, fmt::format("{} was declared '{}' and is now '{}'", name, kind, became));
            return;
        }

        if (kind == "type alias") {
            if (was.value("target", Json()) != now.value("target", Json())) {
                out.push_back(kept_value(name, spelled(now.value("target", Json())), spelled(was.value("target", Json()))));
            }

            return;
        }

        compare_nature(name, was, now, out);
        compare_statics(name, was, now, out);
        compare_maps(name, was, now, out);

        const bool frozen_was = was.value("frozen", false);
        const bool frozen_now = now.value("frozen", false);

        if (frozen_was && !frozen_now) {
            add(true, fmt::format("{} is no longer '#[frozen]', and programs baked its layout in", name));
            return;
        }

        if (!frozen_was && frozen_now) {
            add(false, fmt::format("{} is '#[frozen]' now, a promise its later versions keep", name));
        }

        if (frozen_was && !same_fields(was, now)) {
            add(true, fmt::format("the fields of {} moved, and it is '#[frozen]'", name));
        }

        if (frozen_was) {
            compare_ownership(name, was, now, out);
            compare_field_values(name, was, now, out);
        }

        if (kind == "enum") {
            if (was.value("backing", Json()) != now.value("backing", Json())) {
                add(true, fmt::format("{} has another backing type", name));
            }

            const std::map<std::string, Json> before = cases_of(was);
            const std::map<std::string, Json> after = cases_of(now);

            for (const auto &[case_name, entry] : before) {
                const auto found = after.find(case_name);

                if (found == after.end()) {
                    add(true, fmt::format("{}::{} was removed", name, case_name));
                    continue;
                }

                const int64_t discriminant = entry.value("discriminant", int64_t(0));
                const int64_t became = found->second.value("discriminant", int64_t(0));

                if (became != discriminant) {
                    add(true, fmt::format("{}::{} is {} now, and was {}", name, case_name, became, discriminant));
                }

                if (payload_of(entry) != payload_of(found->second)
                    || !unlike_keys(entry, found->second, k_case_keys).empty()) {
                    add(true, fmt::format("{}::{} holds another payload, and programs baked its layout in", name, case_name));
                }
                else if (entry.value("indirect", false) != found->second.value("indirect", false)) {
                    add(true, fmt::format(
                        "{}::{} {} 'indirect' now, and programs baked its layout in",
                        name, case_name, entry.value("indirect", false) ? "is not" : "is"
                    ));
                }

                // `value()` is compiled into the program that calls it
                const std::string text = text_of(entry.value("value", Json()));
                const std::string now_text = text_of(found->second.value("value", Json()));

                if (text != now_text) {
                    out.push_back(kept_value(
                        fmt::format("{}::{}", name, case_name),
                        fmt::format("'{}'", now_text),
                        fmt::format("'{}'", text)
                    ));
                }
            }

            for (const auto &[case_name, entry] : after) {
                if (before.count(case_name) == 0) {
                    add(frozen_was, fmt::format(
                        "{}::{} was added{}",
                        name, case_name, frozen_was ? ", and the enum is '#[frozen]'" : ""
                    ));
                }
            }
        }

        // the fingerprint a table is loaded by folds every slot, so any change is a table that no longer loads
        if (requirements_of(was) != requirements_of(now)) {
            add(true, fmt::format(
                "the requirements of {} changed, and a table built against the old ones does not load",
                name
            ));
        }

        // a requirement's slot is its position, and a program's conformer answers the old list
        if (kind == "interface") {
            const Json before = was.value("members", Json::array());
            const Json after = now.value("members", Json::array());

            for (size_t i = 0; i < before.size(); ++i) {
                if (i >= after.size() || signature_of(before[i]) != signature_of(after[i])
                    || spelled(before[i].value("return", Json())) != spelled(after[i].value("return", Json()))) {
                    add(true, fmt::format(
                        "the requirements of {} changed at '{}': a vtable slot is a position",
                        name,
                        before[i].value("name", std::string())
                    ));
                    return;
                }

                compare_calls(signature_of(before[i]), before[i], after[i], out);
            }

            for (size_t i = before.size(); i < after.size(); ++i) {
                const bool has_default = after[i].value("default", false);
                add(!has_default, fmt::format(
                    "{}::{} was added{}",
                    name,
                    after[i].value("name", std::string()),
                    has_default ? ", with a default" : ", with no default a program's conformer could answer it with"
                ));
            }
        }
    }
};

bool Compiler::diff_framework_interfaces(
    const FrameworkInterfaceText &old_interface,
    const FrameworkInterfaceText &new_interface,
    std::vector<AbiChange> &changes,
    std::string &error
)
{
    Surface was;
    Surface now;

    if (!read_surface(old_interface.decls, old_interface.manifest, was, error)
        || !read_surface(new_interface.decls, new_interface.manifest, now, error)) {
        return false;
    }

    if (was.abi != now.abi) {
        changes.push_back(AbiChange{ true, fmt::format(
            "the abi is {} now, and was {}: a program built against the old image does not load the new one",
            now.abi, was.abi
        ) });
    }

    // a new key that answers an old one under the same text: another symbol for what reads the same
    std::set<std::string> resymboled;

    for (const auto &[key, callable] : was.callables) {
        const std::string signature = signature_of(callable);
        const auto found = now.callables.find(key);

        if (found == now.callables.end()) {
            const auto moved = std::find_if(now.callables.begin(), now.callables.end(), [&](const auto &entry) {
                return was.callables.count(entry.first) == 0 && resymboled.count(entry.first) == 0
                    && signature_of(entry.second) == signature;
            });

            if (moved != now.callables.end()) {
                resymboled.insert(moved->first);
                changes.push_back(AbiChange{ true, fmt::format(
                    "{} is another symbol now, and a program built before calls the one it had",
                    signature
                ) });
                continue;
            }

            changes.push_back(AbiChange{ true, fmt::format("{} was removed", signature) });
            continue;
        }

        compare_calls(signature, callable, found->second, changes);
        compare_defaults(signature, callable, found->second, changes);
    }

    // a constant is its value at every use, compiled into the program that names it
    for (const auto &[name, constant] : was.constants) {
        const auto found = now.constants.find(name);

        if (found == now.constants.end()) {
            changes.push_back(AbiChange{ false, fmt::format(
                "{} was removed, and a program built before keeps the value it had",
                name
            ) });
            continue;
        }

        const std::string before = text_of(constant.value("value", Json()));
        const std::string after = text_of(found->second.value("value", Json()));

        if (before != after) {
            changes.push_back(kept_value(name, after, before));
        }
    }

    report_added(was.constants, now.constants, {}, changes);
    report_added(was.callables, now.callables, resymboled, changes);

    for (const auto &[name, type] : was.types) {
        const auto found = now.types.find(name);

        if (found == now.types.end()) {
            changes.push_back(AbiChange{ true, fmt::format("{} was removed", name) });
            continue;
        }

        compare_type(name, type, found->second, changes);
    }

    report_added(was.types, now.types, {}, changes);

    // one that came or went shows in the field that held it
    for (const auto &[name, type] : was.held) {
        const auto offered = now.types.find(name);
        const auto found = now.held.find(name);

        if (found != now.held.end() || offered != now.types.end()) {
            compare_type(name, type, found != now.held.end() ? found->second : offered->second, changes);
        }
    }

    return true;
}

std::optional<Compiler::FrameworkInterfaceText> Compiler::read_framework_interface(
    const std::filesystem::path &interface,
    std::string &error
)
{
    const std::string echoc = process_executable().string();
    const std::string module = interface.string();

    const CapturedProcess read_decls = run_captured({ echoc, "build", "-p", "decls", "-m", module, "--silent" });
    const CapturedProcess read_manifest = run_captured({ echoc, "build", "-p", "manifest", "-m", module, "--silent" });

    if (read_decls.exit_code != 0 || read_manifest.exit_code != 0) {
        const std::string said = read_decls.output + read_manifest.output;
        error = fmt::format("'{}' did not read as a framework interface:\n{}", module, said);
        return std::nullopt;
    }

    return FrameworkInterfaceText{ read_decls.stdout_text, read_manifest.stdout_text };
}
