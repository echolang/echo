#include "Compiler/ModuleWarnings.h"

#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTFile.h"
#include "AST/ASTModule.h"
#include "AST/ASTObjectPrivacy.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"
#include "AST/VarDeclNode.h"
#include "Compiler/ArtifactFile.h"
#include "Compiler/ArtifactSeal.h"

#include <fmt/format.h>

#include <charconv>
#include <optional>
#include <string_view>
#include <tuple>

namespace
{
    constexpr std::string_view k_header = "echo-warnings 1\n";

    // every field is a decimal length or number then a space, or `<length>:<bytes>`, so a message holding
    // any byte reads back exactly
    void put_number(std::string &out, uint64_t value)
    {
        out += std::to_string(value);
        out += ' ';
    }

    void put_text(std::string &out, std::string_view text)
    {
        out += std::to_string(text.size());
        out += ':';
        out += text;
    }

    // a file as its module's name and its path under that module's directory, so a vendored copy moved
    // elsewhere - which still hits - still finds its frames
    void put_span(std::string &out, const AST::Span &span)
    {
        const AST::File *file = span.file;
        const AST::Module *module = file != nullptr ? file->module : nullptr;

        if (module == nullptr) {
            put_text(out, "");
            put_text(out, "");
        }
        else {
            put_text(out, module->name);

            const std::filesystem::path relative = module->directory.empty()
                ? file->get_path()
                : file->get_path().lexically_relative(module->directory);
            put_text(out, relative.generic_string());
        }

        put_number(out, span.start.line);
        put_number(out, span.start.column);
        put_number(out, span.end.line);
        put_number(out, span.end.column);
    }

    class Reader
    {
    public:
        Reader(std::string_view text, AST::Bundle &bundle) : _text(text), _bundle(bundle) {}

        bool done() const {
            return _at >= _text.size();
        }

        std::optional<uint64_t> number()
        {
            const size_t space = _text.find(' ', _at);
            if (space == std::string_view::npos) {
                return std::nullopt;
            }

            uint64_t value = 0;
            const auto [end, ec] = std::from_chars(_text.data() + _at, _text.data() + space, value);
            if (ec != std::errc() || end != _text.data() + space) {
                return std::nullopt;
            }

            _at = space + 1;
            return value;
        }

        std::optional<std::string> text()
        {
            const size_t colon = _text.find(':', _at);
            if (colon == std::string_view::npos) {
                return std::nullopt;
            }

            size_t length = 0;
            const auto [end, ec] = std::from_chars(_text.data() + _at, _text.data() + colon, length);
            if (ec != std::errc() || end != _text.data() + colon || colon + 1 + length > _text.size()) {
                return std::nullopt;
            }

            std::string value(_text.substr(colon + 1, length));
            _at = colon + 1 + length;
            return value;
        }

        std::optional<AST::Span> span()
        {
            const auto module_name = text();
            const auto relative = text();
            const auto start_line = number();
            const auto start_column = number();
            const auto end_line = number();
            const auto end_column = number();

            if (!module_name || !relative || !start_line || !start_column || !end_line || !end_column) {
                return std::nullopt;
            }

            AST::Span span;
            span.file = find_file(*module_name, *relative);
            span.start = { static_cast<uint32_t>(*start_line), static_cast<uint32_t>(*start_column) };
            span.end = { static_cast<uint32_t>(*end_line), static_cast<uint32_t>(*end_column) };
            return span;
        }

    private:
        const AST::File *find_file(const std::string &module_name, const std::string &relative)
        {
            if (module_name.empty()) {
                return nullptr;
            }

            for (auto &module_ptr : _bundle.modules) {
                if (module_ptr->name != module_name) {
                    continue;
                }

                for (AST::File &file : module_ptr->files()) {
                    const std::filesystem::path written = module_ptr->directory.empty()
                        ? file.get_path()
                        : file.get_path().lexically_relative(module_ptr->directory);

                    if (written.generic_string() == relative) {
                        return &file;
                    }
                }
            }

            return nullptr;
        }

        std::string_view _text;
        size_t _at = 0;
        AST::Bundle &_bundle;
    };
}

std::filesystem::path Compiler::module_warnings_path(
    const Parser::ModuleManifest &manifest,
    const ModuleCacheKey &key,
    const BuildLayout &layout
)
{
    return layout.module_dir(manifest) / fmt::format("{}-{}.warnings", manifest.name, key.hex);
}

bool Compiler::module_warnings_are_stored(const std::filesystem::path &path)
{
    std::error_code ec;

    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return false;
    }

    return artifact_is_sealed(path);
}

std::string Compiler::module_warnings_record(
    const AST::Bundle &bundle,
    const AST::Module &module,
    const AST::ObjectPrivacy &privacy
)
{
    // the object-private functions, as spans over their token collections: from the first parameter,
    // whose default a dormant function does not check either, to the closing brace
    std::vector<std::tuple<const TokenCollection *, size_t, size_t>> bodies;

    for (AST::FunctionDeclNode *fn : module.nodes.of_type<AST::FunctionDeclNode>()) {
        if (fn == nullptr || fn->declared_in.module != &module || !privacy.body_is_object_private(*fn)) {
            continue;
        }

        const auto span = AST::written_body_span(*fn);
        if (!span.has_value()) {
            continue;
        }

        const TokenCollection &tokens = fn->body->token_brace->get_collection_ref();
        size_t open = span->first;

        for (const AST::VarDeclNode *arg : fn->args) {
            // the token before the name, since a span's open is exclusive
            if (arg != nullptr && arg->token_varname.belongs_to(tokens)
                && arg->token_varname.get_handle() > 0 && arg->token_varname.get_handle() <= open) {
                open = arg->token_varname.get_handle() - 1;
            }
        }

        bodies.emplace_back(&tokens, open, span->second);
    }

    std::string record(k_header);

    for (const auto &issue : bundle.collector.issues) {
        if (issue->severity != AST::IssueSeverity::Warning || issue->code_ref.module != &module) {
            continue;
        }

        const TokenSlice &slice = issue->code_ref.token_slice;
        bool inside = false;

        for (const auto &[tokens, open, close] : bodies) {
            if (&slice.tokens == tokens && slice.start_index > open && slice.start_index < close) {
                inside = true;
                break;
            }
        }

        if (!inside) {
            continue;
        }

        const AST::Diagnostic diagnostic = AST::to_diagnostic(*issue);

        put_number(record, static_cast<uint64_t>(diagnostic.severity));
        put_number(record, diagnostic.code.has_value() ? 1 : 0);
        put_text(record, diagnostic.code.value_or(""));
        put_text(record, diagnostic.message);
        put_text(record, diagnostic.module_name);
        put_span(record, diagnostic.primary);
        put_text(record, diagnostic.primary_label);

        put_number(record, diagnostic.labels.size());
        for (const AST::DiagnosticLabel &label : diagnostic.labels) {
            put_span(record, label.span);
            put_text(record, label.message);
        }

        put_number(record, diagnostic.notes.size());
        for (const AST::DiagnosticNote &note : diagnostic.notes) {
            put_number(record, static_cast<uint64_t>(note.kind));
            put_text(record, note.message);
        }
    }

    return record;
}

bool Compiler::write_module_warnings(const std::filesystem::path &path, const std::string &record)
{
    return write_artifact_file(path, record) && seal_artifact(path);
}

bool Compiler::read_module_warnings(
    const std::filesystem::path &path,
    AST::Bundle &bundle,
    std::vector<AST::Diagnostic> &out
)
{
    const std::optional<std::string> contents = read_whole_file(path);

    if (!contents.has_value() || contents->compare(0, k_header.size(), k_header) != 0) {
        return false;
    }

    Reader reader(std::string_view(*contents).substr(k_header.size()), bundle);
    std::vector<AST::Diagnostic> read;

    while (!reader.done()) {
        AST::Diagnostic diagnostic;

        const auto severity = reader.number();
        const auto has_code = reader.number();
        const auto code = reader.text();
        const auto message = reader.text();
        const auto module_name = reader.text();
        const auto primary = reader.span();
        const auto primary_label = reader.text();
        const auto label_count = reader.number();

        if (!severity || !has_code || !code || !message || !module_name || !primary || !primary_label
            || !label_count || *severity > static_cast<uint64_t>(AST::IssueSeverity::Info)) {
            return false;
        }

        diagnostic.severity = static_cast<AST::IssueSeverity>(*severity);
        if (*has_code != 0) {
            diagnostic.code = *code;
        }
        diagnostic.message = *message;
        diagnostic.module_name = *module_name;
        diagnostic.primary = *primary;
        diagnostic.primary_label = *primary_label;

        for (uint64_t i = 0; i < *label_count; i++) {
            const auto span = reader.span();
            const auto label = reader.text();
            if (!span || !label) {
                return false;
            }

            diagnostic.labels.push_back(AST::DiagnosticLabel{ *span, *label });
        }

        const auto note_count = reader.number();
        if (!note_count) {
            return false;
        }

        for (uint64_t i = 0; i < *note_count; i++) {
            const auto kind = reader.number();
            const auto note = reader.text();
            if (!kind || !note || *kind > static_cast<uint64_t>(AST::NoteKind::t_help)) {
                return false;
            }

            diagnostic.notes.push_back(AST::DiagnosticNote{ static_cast<AST::NoteKind>(*kind), *note });
        }

        read.push_back(std::move(diagnostic));
    }

    out.insert(out.end(), read.begin(), read.end());
    return true;
}
