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

    // the layout a frozen type promised: each field's name and type, in order
    std::vector<std::string> fields_of(const Json &type)
    {
        std::vector<std::string> fields;

        for (const Json &field : type.value("fields", Json::array())) {
            if (!field.value("static", false)) {
                fields.push_back(field.value("name", std::string()) + " " + spelled(field.value("type", Json())));
            }
        }

        return fields;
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
    std::vector<std::string> payload_of(const Json &entry)
    {
        std::vector<std::string> fields;

        for (const Json &field : entry.value("payload", Json::array())) {
            fields.push_back(spelled(field.value("type", Json())));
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
            "{} is {} now, and was {}: a program built before {} {}", subject, now, was, keeps, was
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

        const bool frozen_was = was.value("frozen", false);
        const bool frozen_now = now.value("frozen", false);

        if (frozen_was && !frozen_now) {
            add(true, fmt::format("{} is no longer '#[frozen]', and programs baked its layout in", name));
            return;
        }

        if (!frozen_was && frozen_now) {
            add(false, fmt::format("{} is '#[frozen]' now, a promise its later versions keep", name));
        }

        if (frozen_was && fields_of(was) != fields_of(now)) {
            add(true, fmt::format("the fields of {} moved, and it is '#[frozen]'", name));
        }

        if (kind == "enum") {
            if (spelled(was.value("backing", Json())) != spelled(now.value("backing", Json()))) {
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

                if (payload_of(entry) != payload_of(found->second)) {
                    add(true, fmt::format("{}::{} holds another payload, and programs baked its layout in", name, case_name));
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
                        "{}::{} was added{}", name, case_name, frozen_was ? ", and the enum is '#[frozen]'" : ""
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
                    "{} is another symbol now, and a program built before calls the one it had", signature
                ) });
                continue;
            }

            changes.push_back(AbiChange{ true, fmt::format("{} was removed", signature) });
            continue;
        }

        if (spelled(callable.value("return", Json())) != spelled(found->second.value("return", Json()))) {
            changes.push_back(AbiChange{ true, fmt::format("{} returns another type", signature) });
        }

        compare_defaults(signature, callable, found->second, changes);
    }

    // a constant is its value at every use, compiled into the program that names it
    for (const auto &[name, constant] : was.constants) {
        const auto found = now.constants.find(name);

        if (found == now.constants.end()) {
            changes.push_back(AbiChange{ false, fmt::format(
                "{} was removed, and a program built before keeps the value it had", name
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
