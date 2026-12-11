#ifndef ASTREGION_H
#define ASTREGION_H

#pragma once

#include "AST/ASTReach.h"

#include <cassert>
#include <utility>
#include <vector>

namespace AST
{
    class Bundle;
    class File;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class IndirectCallExprNode;
    class Module;
    class ScopeNode;
    class Visitor;

    // **how far a region has got**, as a fact of the node rather than a set on a pass.
    //
    // a region is a function body or a file root - the unit AST::OwnershipPass walks exactly once.
    // t_generic is not stored: it is FunctionDeclNode::is_generic(), and nothing runs there.
    //
    //   - **t_open**   types, lowerings, or calls still arriving
    //   - **t_ready**  ownership is walking it. mutation is still allowed; re-entry is not
    //   - **t_owned**  ownership has walked it. minting a drop, a copy, or a hoist into it is an assert
    enum class RegionState
    {
        t_open,
        t_ready,
        t_owned,
    };

    // may this region still be rewritten? the predicate the assert below is, so a test can ask
    // without aborting
    inline bool region_accepts_mutation(RegionState state)
    {
        return state != RegionState::t_owned;
    }

    inline void assert_region_accepts_mutation(RegionState state)
    {
        assert(region_accepts_mutation(state)
            && "a lowering minted into a body ownership has already walked");
    }

    // the region actually being written: a function body if the walk is inside one, else the file root.
    // one spelling, so the five mint sites cannot drift
    void assert_region_accepts_mutation(FunctionDeclNode *fn, File *file);

    // **the deny-list OwnershipPass walked as BodyAnswerable.** true while anything in the scope is
    // still arriving - an unfolder const if, an unlowered foreach, a non-terminal call, a binary
    // or unary that will become a declared-operator call, an untyped declaration, **a T& method
    // whose body is still arriving** (borrow_result_of would freeze a copy). a t_owned
    // or body_concrete callee is already concrete. nested function declarations and type
    // declarations are separate regions and do not count. a new transient node is one arm here
    bool body_is_pending(ScopeNode &scope);
    bool body_is_pending(FunctionDeclNode &fn);

    inline bool body_is_concrete(ScopeNode &scope)
    {
        return !body_is_pending(scope);
    }

    inline bool body_is_concrete(FunctionDeclNode &fn)
    {
        return !body_is_pending(fn);
    }

    // every call the live tree still contains that bind or settle still owes. skips generic bodies
    // and t_owned bodies whose live_calls_pending is clear; walks a const if's condition so it can
    // fold, and only the taken arm once it has. a different visitor from body_is_pending: that one
    // stops at the first unfinished node, this one has to see every live call. direct and indirect
    // from one walk, so a t_owned body that still has an uncoerced `$pred($x)` is not skipped
    template <class Call>
    struct LiveCallSite
    {
        Call *call = nullptr;
        Module *module = nullptr;

        // the function the call was found in, null for a file root's code. what AST::Reach::of_body
        // is asked, so a call resolves against what its body can see
        const FunctionDeclNode *body = nullptr;

        Reach reach() const {
            return Reach::of_body(body, module);
        }
    };

    using LiveCall = LiveCallSite<FunctionCallExprNode>;

    // an indirect call, whose arguments can still name an overload set (`&name`)
    using LiveIndirectCall = LiveCallSite<IndirectCallExprNode>;

    struct LiveCalls
    {
        std::vector<LiveCall> calls;
        std::vector<LiveIndirectCall> indirect_calls;
    };

    LiveCalls live_calls(Bundle &bundle);

    // **a body no pass walks this build**: AST::ObjectPrivacy said only its object reads it, and the
    // driver links that object (Module::object_reused). nothing runs there, like t_generic, and it
    // never becomes t_owned. FunctionDeclNode::body_dormant, written by AST::mark_dormant_bodies
    bool body_is_dormant(const FunctionDeclNode &fn);

    // a template is never walked; a t_owned body is done for every lowering that mints
    bool function_is_fixpoint_open(const FunctionDeclNode &fn);

    // bind/settle, literal typing, and operator rewrite still walk a t_owned body: ownership
    // can type a neighbouring call in the same round it marks t_owned, and the next round
    // retypes `== 0` / widens a binary beside it. mutation lowerings use function_is_fixpoint_open
    bool function_needs_typing(const FunctionDeclNode &fn);

    bool function_is_settled(const FunctionDeclNode &fn);

    // **skip a settled function the pass's last walk of it left nothing open in.** `quiet` is the
    // pass's flag on the function; `walk` answers whether it changed or left undecided anything. no
    // function is walked inside another - every one hangs off the file root - so the answer is its own
    template <typename Walk>
    void walk_unless_quiet(FunctionDeclNode &fn, bool &quiet, Walk &&walk)
    {
        const bool settled = function_is_settled(fn);

        if (settled && quiet) {
            return;
        }

        const bool left_open = walk();

        if (settled) {
            quiet = !left_open;
        }
    }

    // **what a semantic pipeline round walks.** every live file root. one iterator so TypeChecker,
    // PointerAdjuster, AccessPass, FixpointLowering, OwnershipPass, OperatorRewriter, ConstFolding,
    // ConstantExpander and live_calls cannot disagree. a lowering's visitFunctionDecl skips
    // t_owned; the file root is still walked so a TypeDecl property and a newly cloned instance
    // stay reachable. the loop lives in the .cpp because ASTFile.h includes this header
    void visit_semantic_roots(
        Module &module,
        void *ctx,
        void (*on_file)(void *ctx, File &file, ScopeNode &root)
    );

    template <typename OnFile>
    void for_each_semantic_root(Module &module, OnFile on_file)
    {
        struct Ctx
        {
            OnFile *on_file;
        };

        Ctx ctx { &on_file };

        visit_semantic_roots(
            module,
            &ctx,
            [](void *raw, File &file, ScopeNode &root) {
                (*static_cast<Ctx *>(raw)->on_file)(file, root);
            });
    }

    // `for_each_semantic_root` then `accept`. the File* overload stamps `_current_file` for
    // visitors that diagnose; live_calls does not need the seam
    void accept_semantic_roots(Module &module, Visitor &visitor, File *&current_file);
    void accept_semantic_roots(Module &module, Visitor &visitor);
};

#endif
