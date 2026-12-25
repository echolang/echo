#ifndef ASTARGUMENTSTORAGE_H
#define ASTARGUMENTSTORAGE_H

#pragma once

#include "AST/ASTAccess.h"
#include "AST/ASTLiveBorrows.h"
#include "AST/ASTNodeReference.h"
#include "AST/ASTRunningCode.h"
#include "AST/ASTValueType.h"

#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace AST
{
    class ExprNode;
    class FunctionCallExprNode;
    class FunctionDeclNode;
    class FunctionRefExprNode;
    class VarDeclNode;
    struct HeldAddressReading;

    enum class RegionKind
    {
        // storage nothing here followed: it may be any
        t_unknown,

        // a value the expression makes, which nothing else names
        t_fresh,

        // a local's own storage, a parameter taken by value included
        t_local,

        t_static,

        // inside some object of a class, whichever
        t_object,

        // what a borrow parameter addresses, which the caller chose
        t_lent,

        // what a borrow held inside a parameter's value names, which the caller chose too
        t_held,
    };

    // storage a program names: where it starts, the steps into it, and the type it has there
    struct Region
    {
        RegionKind kind = RegionKind::t_unknown;

        // the local, the static, or the parameter
        const VarDeclNode *root = nullptr;

        // t_object: the class
        const ComplexType *owner = nullptr;

        // the type at the start of the path, and at its end. unknown where a cast hid it
        ValueType base = ValueType::make_unknown();
        ValueType type = ValueType::make_unknown();

        std::vector<Projection> path;
    };

    typedef std::vector<Region> Regions;

    enum class Separation
    {
        t_separate,
        t_may_be_one,

        // the caller's choice: two regions a parameter names
        t_caller_decides,
    };

    // **are these two arguments shown to be separate storage.** anything not followed is `t_unknown`, and
    // unknown storage is separate from nothing its type allows: a call is safe because it was shown to be.
    //
    // one reading per body, whatever the order of its statements: what each local may address or hold is
    // the union of everything it is ever given. two regions are separate where their types cannot hold one
    // another, where one is a frame's own storage and the other is not that local's, where they are inside
    // objects of two classes, or where their paths part from one start
    class ArgumentStorage
    {
    public:
        ArgumentStorage(const LiveBorrows::Questions &questions, RunningCode &code);
        ~ArgumentStorage();

        // a body of the program, or a file root's statements with no declaration
        struct Body
        {
            const FunctionDeclNode *decl = nullptr;
            const NodeReferenceList *statements = nullptr;

            std::vector<FunctionCallExprNode *> calls;

            // every node code runs at, the calls among them, for `RunningCode::at`
            std::vector<const Node *> running;
            std::vector<const FunctionRefExprNode *> addresses_taken;
            std::vector<const ClosureExprNode *> closures;
        };

        Body &body_of(const FunctionDeclNode *decl, const NodeReferenceList &statements);

        // what a parameter's argument may name: the storage lent, and what each borrow inside it names
        std::vector<Region> named_through(const VarDeclNode &param);
        static Region lent(const VarDeclNode &param);

        // a region of `callee`'s, said over its parameters, as the call hands it over
        Regions at_call(const Region &region, const FunctionDeclNode &callee, const std::vector<ExprNode *> &arguments, Body &body);

        // the storage a place has, and every storage a value or a local may name, at any depth
        Regions place_of(ExprNode &place, Body &body);
        Regions names_of(ExprNode &expr, Body &body);
        Regions names_of(const VarDeclNode &local, Body &body);

        // what the borrows inside the value an address names may name, that value itself aside
        Regions held_behind(ExprNode &address, Body &body);

        // what the body stored in what it was lent, and what it left in an object, a static or a closure
        Regions left_lent(Body &body);
        Regions left_shared(Body &body);

        // the same, less what the library or C may have kept of what it was handed
        Regions put_in_shared(Body &body);

        // what is named from outside the body's locals: an object, a static, a closure, storage lent to it
        Regions kept_elsewhere(Body &body);

        // reads every callback of the program, before anything is asked
        void settle_callbacks();

        // may a closure hand out, or leave anywhere, a borrow of what one of these captured
        bool is_named_outside(const ComplexType &environment);

        // the types a value of this one keeps in allocations of its own, which a move hands over with it
        const std::vector<ValueType> &heap_types(const ValueType &type);

        // may storage of the inner type lie inside storage of the outer
        bool holds(const ValueType &outer, const ValueType &inner);

        // every type a borrow held in a value of this one can name
        const std::vector<ValueType> &held_types(const ValueType &type);

        // the same without the raw addresses of a type with a destructor, which are how it owns them
        const std::vector<ValueType> &borrowed_types(const ValueType &type);

        // does a value inside one of this type have a destructor of the program's and hold a borrow
        bool ends_a_borrower(const ValueType &type);

        Separation separation(const Region &a, const Region &b);

        // may storage of the one type be, or lie inside, storage of the other
        bool may_be_one(const ValueType &a, const ValueType &b);

        static bool same(const Region &a, const Region &b);

        // some of them were left out, and are the unknown storage in there
        static bool is_cut_off(const Regions &regions);

    private:
        struct Facts;

        // what every local of a body is given, worked out the first time it is asked of
        Facts &facts_of(Body &body);

        // the storage a place has, and the storage an address points at
        Regions storage(ExprNode *place, Facts &facts);
        Regions addressed(ExprNode *address, Facts &facts);

        // what the borrows inside a value may name
        Regions held(ExprNode *value, Facts &facts);
        Regions held_in(const Regions &regions, Facts &facts);
        Regions held_through(Regions regions, Facts &facts);
        Regions named_by(const ValueType &type, Regions regions, Facts &facts);

        // what a call answers, or what its borrows name
        Regions answered(FunctionCallExprNode &call, Facts &facts);
        Regions handed(FunctionCallExprNode &call, Facts &facts, const ExprNode *into = nullptr);

        // and what a function of the library reaches behind the handles and callables among them
        Regions handed_to_library(FunctionCallExprNode &call, Facts &facts, const ExprNode *into = nullptr);
        void collect_shared(const ValueType &type, Regions &into, std::vector<const ComplexType *> &seen);

        // what a callee's own body gives its locals, or null where it cannot be read or is being read
        Facts *read_whole(const FunctionDeclNode &callee);

        // regions of a callee's body, as its caller names them
        Regions said_by_caller(const Regions &regions, const FunctionDeclNode &callee, FunctionCallExprNode &call, Facts &facts);

        void store(const Regions &into, const Regions &names, Facts &facts);
        void effects(FunctionCallExprNode &call, Facts &facts);

        // a parameter's argument, as what `region` names inside the callee
        Regions from_argument(const Region &region, ExprNode &argument, Facts &facts);

        // the ones an address of `pointee` can be: all of them, of no known type, where none is left
        Regions narrowed(Regions regions, const ValueType &pointee);

        // may a function of the library leave a borrow it is handed in something shared
        bool library_keeps(FunctionCallExprNode &call);

        // what a function nobody here calls by name does with borrows
        struct Callback
        {
            // it leaves one it was handed outside its call
            bool keeps = false;

            // what it answers or stores one of though it was not handed it, as storage nobody followed
            Regions elsewhere;
        };

        bool any_keeps(const std::vector<const FunctionDeclNode *> &decls);

        // what a body answers and what it stores, wherever that is
        Regions left_by(Facts &facts);

        bool holds(const ValueType &outer, const ValueType &inner, std::vector<const ComplexType *> &seen, size_t depth);
        void collect_heap(const ValueType &type, std::vector<ValueType> &into, std::vector<const ComplexType *> &seen);
        std::vector<ValueType> read_types(const ValueType &type, const HeldAddressReading &reading) const;
        bool ends_a_borrower(const ValueType &type, std::vector<const ComplexType *> &seen);

        const LiveBorrows::Questions &_ask;
        RunningCode &_code;
        std::unordered_map<const NodeReferenceList *, std::unique_ptr<Body>> _bodies;
        std::unordered_map<const Body *, std::unique_ptr<Facts>> _facts;
        std::unordered_map<ValueType, std::unordered_map<ValueType, bool>> _holds;
        std::unordered_map<ValueType, std::vector<ValueType>> _held_types;
        std::unordered_map<ValueType, std::vector<ValueType>> _borrowed_types;
        std::unordered_map<ValueType, std::vector<ValueType>> _heap_types;
        std::unordered_map<const FunctionDeclNode *, Callback> _callbacks;
        std::optional<Regions> _left_by_values;
    };
};

#endif
