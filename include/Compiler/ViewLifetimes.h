#ifndef VIEWLIFETIMES_H
#define VIEWLIFETIMES_H

#pragma once

#include <cstddef>

namespace AST
{
    class Bundle;
    class DiagnosticRenderer;
};

namespace Compiler
{
    // **a borrow of a local or a temporary that is certainly used after it ended**, as errors, in every module the
    // program wrote and in its files' own statements. what `AST::LiveBorrows::dangling_view_in` answers
    void check_dangling_views(AST::Bundle &bundle);

    // **where a view, window or borrow may outlive what it names, as warnings.** off unless
    // `ECO_VIEW_LIFETIMES` is set: `user` reads every module but the standard library, `all` that too.
    // what `AST::LiveBorrows::lifetime_conflict_in` answers for each concrete body, rendered straight to the
    // renderer and never collected, so no build, cache key or warning record changes. the number reported
    size_t check_view_lifetimes(AST::Bundle &bundle, const AST::DiagnosticRenderer &renderer);
};

#endif
