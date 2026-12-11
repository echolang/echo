#include "AST/ASTCollector.h"
#include "AST/ASTDiagnosticRenderer.h"

#include <algorithm>
#include <set>
#include <tuple>

AST::Collector::Collector()
{

}

AST::Collector::~Collector()
{
}

void AST::Collector::print_issues(const AST::DiagnosticRenderer &renderer) const
{
    // **insertion order, deliberately.** that is pass order, and pass order is causal - a parse error
    // precedes the type errors it caused, and sorting by location would put the consequence above the
    // cause. An editor sorts for itself and does not need this to. a replayed warning was raised
    // before any of them, when its module's object was written
    for (const Diagnostic *diagnostic : replayed_only()) {
        renderer.render(*diagnostic);
    }

    for (const auto &issue : issues) {
        renderer.render_issue(*issue);
    }
}

bool AST::Collector::has_critical_issues() const
{
    return std::any_of(issues.begin(), issues.end(), [](const auto &issue) {
        return issue->is_critical();
    });
}

size_t AST::Collector::count_of(AST::IssueSeverity severity) const
{
    const auto live = std::count_if(issues.begin(), issues.end(), [severity](const auto &issue) {
        return issue->severity == severity;
    });

    const std::vector<const Diagnostic *> stored_only = replayed_only();
    const auto stored = std::count_if(stored_only.begin(), stored_only.end(), [severity](const Diagnostic *d) {
        return d->severity == severity;
    });

    return static_cast<size_t>(live + stored);
}

std::vector<const AST::Diagnostic *> AST::Collector::replayed_only() const
{
    std::vector<const Diagnostic *> out;

    if (replayed.empty()) {
        return out;
    }

    typedef std::tuple<
        IssueSeverity, std::string, std::string, const File *, uint32_t, uint32_t, uint32_t, uint32_t> Identity;

    const auto identity_of = [](const Diagnostic &d) {
        return Identity(
            d.severity, d.code.value_or(""), d.message, d.primary.file,
            d.primary.start.line, d.primary.start.column, d.primary.end.line, d.primary.end.column);
    };

    std::set<Identity> live;
    for (const auto &issue : issues) {
        if (issue->severity == IssueSeverity::Warning) {
            live.insert(identity_of(to_diagnostic(*issue)));
        }
    }

    for (const Diagnostic &diagnostic : replayed) {
        if (live.count(identity_of(diagnostic)) == 0) {
            out.push_back(&diagnostic);
        }
    }

    return out;
}
