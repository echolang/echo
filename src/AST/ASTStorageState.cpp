#include "AST/ASTStorageState.h"

#include "AST/ASTPlaceExpr.h"

#include <algorithm>

bool AST::StorageState::above(const Places &places, const AST::VarDeclNode *root, const Path &path)
{
    const auto found = places.find(root);

    return found != places.end() && std::any_of(found->second.begin(), found->second.end(), [&](const Path &entry) {
        return path_is_prefix(entry, path);
    });
}

bool AST::StorageState::below(const Places &places, const AST::VarDeclNode *root, const Path &path)
{
    const auto found = places.find(root);

    return found != places.end() && std::any_of(found->second.begin(), found->second.end(), [&](const Path &entry) {
        return path_is_prefix(path, entry);
    });
}

void AST::StorageState::clear(Places &places, const AST::VarDeclNode *root, const Path &path)
{
    const auto found = places.find(root);

    if (found == places.end()) {
        return;
    }

    std::erase_if(found->second, [&](const Path &entry) {
        return path_is_prefix(path, entry);
    });

    if (found->second.empty()) {
        places.erase(found);
    }
}

bool AST::StorageState::is_gone(const AST::VarDeclNode *root, const Path &path) const
{
    return above(_gone, root, path);
}

bool AST::StorageState::has_hole(const AST::VarDeclNode *root, const Path &path) const
{
    return above(_gone, root, path) || below(_gone, root, path);
}

bool AST::StorageState::may_be_gone(const AST::VarDeclNode *root, const Path &path) const
{
    return above(_maybe, root, path);
}

bool AST::StorageState::may_have_hole(const AST::VarDeclNode *root, const Path &path) const
{
    return above(_maybe, root, path) || below(_maybe, root, path);
}

const AST::StorageState::Paths &AST::StorageState::gone(const AST::VarDeclNode *root) const
{
    static const Paths none;
    const auto found = _gone.find(root);
    return found != _gone.end() ? found->second : none;
}

const AST::StorageState::Paths &AST::StorageState::maybe_gone(const AST::VarDeclNode *root) const
{
    static const Paths none;
    const auto found = _maybe.find(root);
    return found != _maybe.end() ? found->second : none;
}

std::vector<const AST::VarDeclNode *> AST::StorageState::touched() const
{
    std::vector<const VarDeclNode *> found;

    for (const auto &[root, paths] : _gone) {
        found.push_back(root);
    }

    return found;
}

void AST::StorageState::hand_over(const AST::VarDeclNode *root, const Path &path)
{
    if (root == nullptr) {
        return;
    }

    clear(_maybe, root, path);

    if (is_gone(root, path)) {
        return;
    }

    clear(_gone, root, path);
    _gone[root].insert(path);
}

void AST::StorageState::fill(const AST::VarDeclNode *root, const Path &path)
{
    clear(_gone, root, path);
    clear(_maybe, root, path);
}

void AST::StorageState::forget(const AST::VarDeclNode *root)
{
    fill(root);
}

bool AST::StorageState::fill_fresh(const AST::VarDeclNode *root, const Path &path)
{
    return _filled.emplace(root, path).second;
}

bool AST::StorageState::was_filled(const AST::VarDeclNode *root, const Path &path) const
{
    return _filled.count(Place(root, path)) > 0;
}

std::vector<AST::StorageState::Place> AST::StorageState::join(const std::vector<StorageState> &ways)
{
    std::vector<Place> conditional;

    if (ways.empty()) {
        return conditional;
    }

    if (ways.size() == 1) {
        *this = ways[0];
        return conditional;
    }

    StorageState joined;

    for (const StorageState &way : ways) {
        joined._filled.insert(way._filled.begin(), way._filled.end());

        for (const auto &[root, paths] : way._maybe) {
            joined._maybe[root].insert(paths.begin(), paths.end());
        }
    }

    for (const StorageState &way : ways) {
        for (const auto &[root, paths] : way._gone) {
            for (const Path &path : paths) {
                const bool on_all = std::all_of(ways.begin(), ways.end(), [&](const StorageState &other) {
                    return other.is_gone(root, path);
                });

                if (on_all) {
                    joined._gone[root].insert(path);
                }
                else if (joined._maybe[root].insert(path).second) {
                    conditional.emplace_back(root, path);
                }
            }
        }
    }

    *this = std::move(joined);
    return conditional;
}
