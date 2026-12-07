#ifndef ASTNODE_H
#define ASTNODE_H

#pragma once

#include "AST/ASTNodeTypes.h"
#include "AST/ASTNodeReference.h"
#include "AST/ASTVisitor.h"

#include <string>
#include <vector>
#include <memory>
#include <typeindex>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>

namespace AST
{
    struct CloneContext;

    class Node
    {
    public:
        virtual ~Node() {}

        virtual const std::string node_description() = 0;

        virtual bool is_assignable() {
            return false;
        }

        virtual void accept(Visitor &visitor) = 0;

        // runtime dual of the per-class `static constexpr node_type`; lets a bare Node*
        // rejoin the NodeType-tag idiom (make_ref/has_type<T>) without RTTI. pure-virtual
        // for the same exhaustiveness reason as accept()/clone()
        virtual NodeType get_node_type() const = 0;

        // deep-copies this node (and the subtree it owns) into cc's target NodeCollection,
        // substituting types through cc's TypeSubstitution and rebinding intra-subtree
        // references to their clones. Pure-virtual so the compiler forces every concrete
        // node to provide one - the exhaustiveness the monomorphizer relies on
        // implemented in src/AST/ASTClone.cpp
        virtual Node *clone(CloneContext &cc) const = 0;

        // set by NodeCollection::mark_forgotten, so the sweep is a bit test rather than a set lookup
        mutable bool forgotten = false;
    };

    // re-tag a bare Node* into a NodeReference using its runtime kind, so a raw pointer
    // can rejoin the has_type<T>()/get_ptr<T>() idiom instead of reaching for RTTI. defined
    // here (not in ASTNodeReference.h) because it needs the complete Node type
    inline const NodeReference make_ref(Node *node) {
        return node ? NodeReference(node->get_node_type(), node) : make_void_ref();
    }

    typedef std::vector<std::unique_ptr<Node>> NodeList;


    // node collection is just a wrapper around a node list
    class NodeCollection
    {
        std::unique_ptr<NodeList> nodes = std::make_unique<NodeList>();

        std::unordered_map<std::type_index, std::vector<Node *>> node_map;
    public:

        // emplace back
        template <typename T, typename... Args>
            requires NodeTypeProvider<T>
        inline T &emplace_back(Args&&... args) {
            auto node = std::make_unique<T>(std::forward<Args>(args)...);
            auto &node_ref = *node;
            nodes->push_back(std::move(node));

            // a clone copy-constructs its source, and a new arena entry is never a forgotten one
            node_ref.forgotten = false;

            // store a reference to the node in the node map for the type
            node_map[typeid(T)].push_back(&node_ref);

            return node_ref;
        }

        template <typename T>
            requires NodeTypeProvider<T>
        inline const std::vector<T *> &of_type() const {
            static const std::vector<T *> empty;
            auto it = node_map.find(std::type_index(typeid(T)));
            if (it != node_map.end()) {
                return reinterpret_cast<const std::vector<T *> &>(it->second);
            }
            return empty;
        }

        inline size_t size() const {
            return nodes->size();
        }

        // flag every node in `gone` and answer their kinds, so forget sweeps only those buckets.
        // once per batch, however many collections then sweep it
        static std::unordered_set<std::type_index> mark_forgotten(const std::unordered_set<const Node *> &gone) {
            std::unordered_set<std::type_index> kinds;

            for (const Node *node : gone) {
                if (node != nullptr) {
                    node->forgotten = true;
                    kinds.insert(std::type_index(typeid(*node)));
                }
            }

            return kinds;
        }

        void forget(const std::unordered_set<const Node *> &gone) {
            forget(mark_forgotten(gone));
        }

        // stop answering for the nodes mark_forgotten flagged. unique_ptrs stay, so live pointers stay
        // valid; `of_type` is an arena sweep, so a detached subtree stays visible forever without this.
        // order-preserving (IR goldens name symbols by position). a caller must release what it
        // keeps first: forgetting a live node is a missing symbol at link time
        void forget(const std::unordered_set<std::type_index> &kinds) {
            for (const auto &kind : kinds) {
                const auto found = node_map.find(kind);

                if (found == node_map.end()) {
                    continue;
                }

                auto &bucket = found->second;

                bucket.erase(
                    std::remove_if(bucket.begin(), bucket.end(), [](Node *node) {
                        return node->forgotten;
                    }),
                    bucket.end());
            }
        }
    };
};

#endif
