#include "AST/ASTFixpointLowering.h"

#include "AST/ASTBundle.h"
#include "AST/ASTCollector.h"
#include "AST/ASTFile.h"
#include "AST/ASTModule.h"
#include "AST/ASTRegion.h"
#include "AST/FunctionDeclNode.h"
#include "AST/ScopeNode.h"

#include <utility>

namespace AST
{

FixpointLowering::FixpointLowering(Bundle &bundle)
    : RecursiveVisitor(WrittenTypes::t_passed_over), _bundle(bundle), _collector(bundle.collector)
{
}

CodeRef FixpointLowering::code_ref_for(const TokenReference &token)
{
    return CodeRef{_current_module, token.make_slice()};
}

size_t FixpointLowering::next_hoist_index()
{
    assert_region_accepts_mutation(_current_function, _current_file);
    return _hoist_count++;
}

bool FixpointLowering::run_round()
{
    _changed = false;

    for (auto &module_ptr : _bundle.modules) {
        _current_module = module_ptr.get();

        for_each_semantic_root(*module_ptr, [&](File &file, ScopeNode &root) {
            // the file root's own numbering. a function numbers its own - see walk_function
            _hoist_count = 0;
            _current_file = &file;
            root.accept(*this);
        });
    }

    // once for the round, not once per discard: nothing between a forget() and here reads of_type
    _detached.flush(_bundle);

    return _changed;
}

void FixpointLowering::finalize()
{
    // one more round rather than a sweep: a round inherits visitFunctionDecl's generic-body skip and
    // walks scope children, which is the tree walk these passes are required to use - NodeCollection
    // owns a detached node forever, so an of_type sweep would blame nodes that were lowered away
    _finalizing = true;
    run_round();
    _finalizing = false;
}

void FixpointLowering::forget(Node &root)
{
    _detached.collect(root);
}

void FixpointLowering::walk_function(FunctionDeclNode &node)
{
    // **the hoist numbering is per body**, so a name minted in one cannot be renumbered by a sibling
    // growing one, or by a sibling not being walked at all - a dormant body, an instance some other
    // program asked for. an instance's names are then a function of its template alone
    const size_t enclosing_count = std::exchange(_hoist_count, 0);
    FunctionDeclNode *enclosing = _current_function;
    _current_function = &node;
    RecursiveVisitor::visitFunctionDecl(node);
    _current_function = enclosing;
    _hoist_count = enclosing_count;
}

void FixpointLowering::visitFunctionDecl(FunctionDeclNode &node)
{
    if (!function_is_fixpoint_open(node)) {
        return;
    }

    walk_function(node);
}

};  // namespace AST
