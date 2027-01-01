#include "AST/ASTReturnedPlace.h"

#include "AST/ASTControlFlow.h"
#include "AST/ASTDestruction.h"
#include "AST/ASTMemberLookup.h"
#include "AST/ASTPlaceExpr.h"
#include "AST/ASTRecursiveVisitor.h"
#include "AST/ASTRegion.h"
#include "AST/ASTUnseenCode.h"
#include "AST/ExprNode.h"
#include "AST/FunctionDeclNode.h"
#include "AST/MatchExprNode.h"
#include "AST/MemberAccessNode.h"
#include "AST/ReturnNode.h"
#include "AST/ScopeNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/VarDeclNode.h"
#include "AST/VarRefNode.h"

#include <algorithm>
#include <optional>
#include <unordered_set>
#include <vector>

namespace AST
{

namespace
{

    // **total by construction**, so a NodeType added without an arm is still walked.
    // nested decls are their own bodies. a missed return of this one is fail-open
    class CollectReturns : public RecursiveVisitor
    {
    public:
        std::vector<ExprNode *> &out;

        explicit CollectReturns(std::vector<ExprNode *> &into) : out(into) {}

        void visitFunctionDecl(FunctionDeclNode &) override
        {
        }

        void visit_type_decl(TypeDeclNode &) override
        {
        }

        void visitReturn(ReturnNode &node) override
        {
            if (node.expr != nullptr && !expression_never_returns(*node.expr)) {
                out.push_back(node.expr);
            }

            RecursiveVisitor::visitReturn(node);
        }
    };

    std::optional<std::vector<std::string>> place_named_by(
        ExprNode *expr,
        VarDeclNode *self,
        const FunctionDeclNode *fn,
        std::unordered_set<const VarDeclNode *> &visited
    );

    std::optional<std::vector<std::string>> match_place(
        MatchExprNode &match,
        VarDeclNode *self,
        const FunctionDeclNode *fn,
        const std::unordered_set<const VarDeclNode *> &visited
    )
    {
        if (!match.patterns_decided) {
            return std::nullopt;
        }

        std::optional<std::vector<std::string>> agreed;

        for (MatchExprNode::Arm &arm : match.arms) {
            if (arm.scope != nullptr && scope_always_exits(*arm.scope)) {
                continue;
            }

            if (arm.value == nullptr || expression_never_returns(*arm.value)
                || expression_produces_no_value(*arm.value)) {
                continue;
            }

            // each arm reaches the one subject; a second meeting it is a sibling, not a cycle
            std::unordered_set<const VarDeclNode *> arm_visited = visited;
            auto path = place_named_by(arm.value, self, fn, arm_visited);

            if (!path.has_value()) {
                return std::nullopt;
            }

            if (agreed.has_value() && *agreed != *path) {
                return std::nullopt;
            }

            agreed = std::move(path);
        }

        return agreed;
    }

    std::optional<std::vector<std::string>> place_named_by(
        ExprNode *expr,
        VarDeclNode *self,
        const FunctionDeclNode *fn,
        std::unordered_set<const VarDeclNode *> &visited
    )
    {
        expr = strip_implicit_casts(expr);

        if (expr == nullptr || self == nullptr) {
            return std::nullopt;
        }

        switch (expr->get_node_type()) {
            case NodeType::n_expr_addrof:
                return place_named_by(static_cast<AddrOfExprNode *>(expr)->operand, self, fn, visited);

            case NodeType::n_expr_deref:
                return place_named_by(static_cast<DerefExprNode *>(expr)->operand, self, fn, visited);

            case NodeType::n_varref:
            {
                VarDeclNode *root = place_root_of(expr);

                if (root == self) {
                    return std::vector<std::string>{};
                }

                // a match payload binding is `&$__match->__cN_field`; only a T& local
                // is that projection. a by-value copy of `$this` names the copy
                if (is_borrow_local(root, fn) && root->init_expr != nullptr) {
                    if (!visited.insert(root).second) {
                        return std::nullopt;
                    }

                    return place_named_by(root->init_expr, self, fn, visited);
                }

                return std::nullopt;
            }

            case NodeType::n_member_access:
            {
                auto *access = static_cast<MemberAccessNode *>(expr);
                auto &base = access->get_base_node();

                if (!base.has() || !base.is_expression_node()) {
                    return std::nullopt;
                }

                auto inner = place_named_by(base.unsafe_ptr<ExprNode>(), self, fn, visited);

                if (!inner.has_value()) {
                    return std::nullopt;
                }

                inner->push_back(access->get_member_name().value());
                return inner;
            }

            case NodeType::n_expr_match:
                return match_place(*static_cast<MatchExprNode *>(expr), self, fn, visited);

            default:
                return std::nullopt;
        }
    }

    void append_path(std::vector<std::string> &into, const std::vector<std::string> &extra)
    {
        into.insert(into.end(), extra.begin(), extra.end());
    }

    bool remainder_of_properties(
        const ComplexType *ct,
        size_t skip_index,
        const std::vector<std::string> &rest,
        size_t first,
        size_t count
    )
    {
        for (size_t i = 0; i < count; i++) {
            const size_t index = first + i;
            const ComplexType::Property &prop = ct->get_property(index);

            if (index == skip_index) {
                if (!rest.empty() && remainder_needs_destruction(prop.type, rest)) {
                    return true;
                }

                continue;
            }

            if (needs_destruction(prop.type)) {
                return true;
            }
        }

        return false;
    }

};

bool borrow_result_reads_body(const FunctionDeclNode &fn)
{
    return fn.has_receiver() && fn.body != nullptr && fn.get_return_type().is_pointer();
}

BorrowResult borrow_result_of(FunctionDeclNode *fn)
{
    BorrowResult none;

    if (fn == nullptr || !borrow_result_reads_body(*fn) || fn->args.empty() || fn->args[0] == nullptr) {
        return none;
    }

    if (!body_is_concrete(*fn)) {
        return none;
    }

    std::vector<ExprNode *> returns;
    CollectReturns walk(returns);
    fn->body->accept(walk);

    if (returns.empty()) {
        return none;
    }

    VarDeclNode *self = fn->args[0];
    std::optional<std::vector<std::string>> agreed;

    for (ExprNode *expr : returns) {
        std::unordered_set<const VarDeclNode *> visited;
        auto path = place_named_by(expr, self, fn, visited);

        if (!path.has_value()) {
            return none;
        }

        if (agreed.has_value() && *agreed != *path) {
            return none;
        }

        agreed = std::move(path);
    }

    BorrowResult result;
    result.path = std::move(*agreed);
    result.kind = result.path.empty() ? BorrowResultKind::t_whole : BorrowResultKind::t_field;
    return result;
}

bool element_answer_reads_body(const FunctionDeclNode &fn)
{
    if (fn.body == nullptr || fn.return_type == nullptr) {
        return false;
    }

    const ValueType answered = fn.get_return_type();
    return answered.is_pointer() && !answered.is_nullable();
}

namespace
{

    bool answers_element(const FunctionDeclNode &fn, std::vector<const FunctionDeclNode *> &asking);

    // the call a returned address is the answer of, or null. how often it is read through and addressed again is
    // not looked at, since a later pass spells `return $a[0]` out as `&$a[0]`: the caller compares the types
    FunctionCallExprNode *answering_call(ExprNode *expr)
    {
        while ((expr = strip_implicit_casts(expr)) != nullptr) {
            switch (expr->get_node_type()) {
                case NodeType::n_expr_addrof:
                    expr = static_cast<AddrOfExprNode *>(expr)->operand;
                    break;

                case NodeType::n_expr_deref:
                    expr = static_cast<DerefExprNode *>(expr)->operand;
                    break;

                case NodeType::n_expr_index:
                    expr = static_cast<IndexExprNode *>(expr)->element_call;
                    break;

                case NodeType::n_expr_call:
                    return static_cast<FunctionCallExprNode *>(expr);

                default:
                    return nullptr;
            }
        }

        return nullptr;
    }

    // does this place lie in `container` with nothing in between that only names something else
    bool lies_in(ExprNode *place, const VarDeclNode *container, std::vector<const FunctionDeclNode *> &asking)
    {
        while ((place = strip_implicit_casts(place)) != nullptr) {
            switch (place->get_node_type()) {
                case NodeType::n_expr_addrof:
                    place = static_cast<AddrOfExprNode *>(place)->operand;
                    break;

                case NodeType::n_expr_deref:
                    place = static_cast<DerefExprNode *>(place)->operand;
                    break;

                case NodeType::n_varref:
                {
                    const auto *read = static_cast<VarRefNode *>(place);
                    return read->is_var() && &read->get_var().decl() == container;
                }

                case NodeType::n_member_access:
                {
                    // an address or a handle kept in a field leads out of the container
                    if (!place->result_type().is_struct()) {
                        return false;
                    }

                    auto &base = static_cast<MemberAccessNode *>(place)->get_base_node();

                    if (!base.has() || !base.is_expression_node()) {
                        return false;
                    }

                    place = base.unsafe_ptr<ExprNode>();
                    break;
                }

                case NodeType::n_expr_index:
                    place = static_cast<IndexExprNode *>(place)->element_call;
                    break;

                case NodeType::n_expr_call:
                {
                    auto *call = static_cast<FunctionCallExprNode *>(place);

                    if (call->decl == nullptr || call->arguments.empty() || !value_type_of(call->result_type()).is_struct()
                        || !answers_element(*call->decl, asking)) {
                        return false;
                    }

                    place = call->arguments[0];
                    break;
                }

                default:
                    return false;
            }
        }

        return false;
    }

    bool passes_an_element_on(const FunctionDeclNode &fn, std::vector<const FunctionDeclNode *> &asking)
    {
        if (fn.args.empty() || fn.args[0] == nullptr) {
            return false;
        }

        std::vector<ExprNode *> returns;
        CollectReturns walk(returns);
        fn.body->accept(walk);

        const ValueType answered = ValueType::make_mutable(value_type_of(fn.get_return_type()));

        for (ExprNode *expr : returns) {
            const FunctionCallExprNode *call = answering_call(expr);

            if (call == nullptr || call->decl == nullptr || call->arguments.empty()) {
                return false;
            }

            const ValueType handed = call->decl->get_return_type();

            // an element that is an address was read through on the way out, and names something else
            if (!handed.is_pointer() || !(ValueType::make_mutable(value_type_of(handed)) == answered)) {
                return false;
            }

            if (!answers_element(*call->decl, asking) || !lies_in(call->arguments[0], fn.args[0], asking)) {
                return false;
            }
        }

        return !returns.empty();
    }

    bool answers_element(const FunctionDeclNode &fn, std::vector<const FunctionDeclNode *> &asking)
    {
        if (fn.template_or_self()->is_marked_element) {
            return true;
        }

        if (const std::optional<bool> kept = fn.element_answer.get(); kept.has_value()) {
            return *kept;
        }

        // an image's next version may answer something else, and its program is not built again
        if (fn.is_generic() || !element_answer_reads_body(fn) || body_is_dormant(fn) || body_is_the_images(fn)) {
            return false;
        }

        if (std::find(asking.begin(), asking.end(), &fn) != asking.end()) {
            return false;
        }

        if (!fn.body_concrete && fn.region_state != RegionState::t_owned
            && !body_is_concrete(const_cast<FunctionDeclNode &>(fn))) {
            return false;
        }

        asking.push_back(&fn);
        const bool answer = passes_an_element_on(fn, asking);
        asking.pop_back();

        // one asked on the way round a cycle was answered for that round alone
        if (answer || asking.empty()) {
            fn.element_answer.keep(answer);
        }

        return answer;
    }

}

bool hands_out_element(const FunctionDeclNode &fn)
{
    std::vector<const FunctionDeclNode *> asking;
    return answers_element(fn, asking);
}

std::optional<BorrowChain> borrow_chain_of(ExprNode *expr)
{
    expr = strip_implicit_casts(expr);

    if (expr == nullptr) {
        return std::nullopt;
    }

    switch (expr->get_node_type()) {
        case NodeType::n_expr_deref:
            return borrow_chain_of(static_cast<DerefExprNode *>(expr)->operand);

        case NodeType::n_expr_addrof:
            return borrow_chain_of(static_cast<AddrOfExprNode *>(expr)->operand);

        case NodeType::n_expr_call:
        {
            auto *call = static_cast<FunctionCallExprNode *>(expr);

            if (call->decl == nullptr || !call->result_type().is_pointer()) {
                BorrowChain chain;
                chain.root = expr;
                return chain;
            }

            const BorrowResult named = borrow_result_of(call->decl);

            if (named.kind == BorrowResultKind::t_none || call->arguments.empty()
                || call->arguments[0] == nullptr) {
                return std::nullopt;
            }

            auto inner = borrow_chain_of(call->arguments[0]);

            if (!inner.has_value()) {
                return std::nullopt;
            }

            append_path(inner->path, named.path);
            return inner;
        }

        default:
        {
            BorrowChain chain;
            chain.root = expr;
            return chain;
        }
    }
}

bool remainder_needs_destruction(const ValueType &holder, const std::vector<std::string> &path)
{
    if (path.empty()) {
        return false;
    }

    if (!holder.has_complex_type()) {
        return true;
    }

    const ComplexType *ct = holder.get_complex_type();

    // a class always owes a release; a user destructor is teardown leftover fields
    // do not describe. taking one field of a dying Holder still runs it
    if (holder.is_class() || holder.is_interface() || find_destructor(ct) != nullptr) {
        return true;
    }

    const ComplexType::Property *prop = ct->find_property(path[0]);

    if (prop == nullptr) {
        return true;
    }

    const std::vector<std::string> rest(path.begin() + 1, path.end());

    if (ct->is_optional) {
        if (path[0] != k_optional_value_name) {
            return true;
        }

        return remainder_of_properties(ct, prop->index, rest, 0, ct->property_count());
    }

    if (ct->is_enum_kind()) {
        for (const ComplexType::EnumCase &entry : ct->enum_cases()) {
            if (prop->index >= entry.first_payload_property
                && prop->index < entry.first_payload_property + entry.payload_field_count) {
                return remainder_of_properties(
                    ct,
                    prop->index,
                    rest,
                    entry.first_payload_property,
                    entry.payload_field_count
                );
            }
        }

        return true;
    }

    return remainder_of_properties(ct, prop->index, rest, 0, ct->property_count());
}

};
