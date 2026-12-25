#ifndef ASTSTORAGESTATE_H
#define ASTSTORAGESTATE_H

#pragma once

#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AST
{
    class VarDeclNode;

    // **what is in every place a body follows, at one point of it.** a place is a variable and the fields
    // named below it. it is whole unless something was handed over: the place itself, something it lies in,
    // or a part of it. on a way that not every run takes, that is a "maybe"
    //
    // the one answer a read, a hand-over, a teardown, a new value and a method's caller go by. snapshotted
    // at a branch, joined where its ways meet, and compared at a loop's back edge
    class StorageState
    {
    public:
        typedef std::vector<std::string> Path;
        typedef std::set<Path> Paths;

        // a place that is whole on one way into a join and not on another
        typedef std::pair<const VarDeclNode *, Path> Place;

        // it went, or what it lies in did: nothing of it is there
        bool is_gone(const VarDeclNode *root, const Path &path = {}) const;

        // nothing of it is there, or a part of it is not
        bool has_hole(const VarDeclNode *root, const Path &path = {}) const;

        // the same two on some of the ways that lead here
        bool may_be_gone(const VarDeclNode *root, const Path &path = {}) const;
        bool may_have_hole(const VarDeclNode *root, const Path &path = {}) const;

        // every place below a variable that was handed over, an empty path being the variable
        const Paths &gone(const VarDeclNode *root) const;
        const Paths &maybe_gone(const VarDeclNode *root) const;

        // every variable something was handed over of
        std::vector<const VarDeclNode *> touched() const;

        void hand_over(const VarDeclNode *root, const Path &path = {});

        // it holds a value again, all of it
        void fill(const VarDeclNode *root, const Path &path = {});

        // its storage is not there any more
        void forget(const VarDeclNode *root);

        // a place whose storage starts out empty is written for the first time. false where it was already
        bool fill_fresh(const VarDeclNode *root, const Path &path);
        bool was_filled(const VarDeclNode *root, const Path &path) const;

        // what holds after exclusive ways met, answering the places that went on some of them only. one with
        // no way into it is left as it is
        std::vector<Place> join(const std::vector<StorageState> &ways);

    private:
        typedef std::unordered_map<const VarDeclNode *, Paths> Places;

        static bool above(const Places &places, const VarDeclNode *root, const Path &path);
        static bool below(const Places &places, const VarDeclNode *root, const Path &path);
        static void clear(Places &places, const VarDeclNode *root, const Path &path);

        Places _gone;
        Places _maybe;

        // places a constructor or a literal filled, whose first write ends nothing
        std::set<Place> _filled;
    };
};

#endif
