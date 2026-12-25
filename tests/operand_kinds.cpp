#include <catch2/catch_test_macros.hpp>

#include <AST/ASTBesideMove.h>
#include <AST/ASTModule.h>
#include <AST/ASTNodeReference.h>
#include <AST/ASTOperandKind.h>
#include <AST/ConstExprNode.h>
#include <AST/ConstRefExprNode.h>
#include <AST/ConstantDataExprNode.h>
#include <AST/ExprNode.h>
#include <AST/FunctionDeclNode.h>
#include <AST/GenericValueExprNode.h>
#include <AST/LiteralValueNode.h>
#include <AST/MatchExprNode.h>
#include <AST/MemberAccessNode.h>
#include <AST/NullNode.h>
#include <AST/StaticPropertyExprNode.h>
#include <AST/StringInterpolationNode.h>
#include <AST/TemporaryBindExprNode.h>
#include <AST/TypeCastNode.h>
#include <AST/VarDeclNode.h>
#include <AST/VarNode.h>
#include <AST/VarRefNode.h>

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "helpers.h"

// AST::operand_kind - what an operand is beside another one that runs code, over **every** kind of expression node
// there is. the test goes over the enum and not over a list of examples, so a node added without a row here fails

using namespace AST;

namespace
{
    struct Row
    {
        NodeType type;
        std::string label;
        ExprNode *expr;
        OperandUse use;
        OperandKind expected;
    };

    const char *k_program =
        "struct Row { int32 $n; string2 $t; }\n"
        "struct string2 { int32 $id; #[implicit] const function plain() : view2 { return view2($this:$); } }\n"
        "struct view2 { ptr<const string2> $of; }\n"
        "class Obj { public Row $row; }\n"
        "struct Shelf { Row $r; }\n"
        "struct S { public static Row $row = Row(1, string2(1)); }\n"
        "enum Pick { case a; case b; }\n"
        "operator (Shelf& $s)[int32 $i] : Row& { return &$s->r; }\n"
        "function handed(Row& $r) : Row& { return $r; }\n"
        "function made() : Row { return Row(1, string2(1)); }\n"
        "function number() : int32 { return 1; }\n"
        "function run(Pick $pick) : void {\n"
        "    Row $local = made();\n"
        "    Obj $obj = Obj(made());\n"
        "    Shelf $shelf = Shelf(made());\n"
        "    Row& $borrow = &$local;\n"
        "    ptr<Row> $raw = &$local;\n"
        "    int32 $i = 0;\n"
        "    int32[2] $fixed = [1, 2];\n"
        "    function<int32()> $fn = function() : int32 { return 1; };\n"
        "    Row? $maybe = null;\n"
        "    weak<Obj> $weak = &$obj;\n"
        "    handed(&$local);\n"
        "    handed($shelf[0]);\n"
        "    S::$row->n = 2;\n"
        "    $fn();\n"
        "    $i = $i + 1;\n"
        "    $x = match ($pick) { .a => $local, .b => $borrow, };\n"
        "    $y = match ($pick) { .a => 1, .b => 2, };\n"
        "}\n";

    struct Fixture
    {
        std::unique_ptr<Bundle> bundle = EchoTests::tests_make_parsed_bundle(k_program);
        Module &module = bundle->modules.find_module("test");
        std::vector<Row> rows;

        template <typename T, typename... Args>
        T *make(Args &&...args) { return &module.nodes.emplace_back<T>(std::forward<Args>(args)...); }

        template <typename T, typename Test>
        T *found(Test test)
        {
            for (T *node : module.nodes.of_type<T>()) {
                if (test(*node)) {
                    return node;
                }
            }

            FAIL("the fixture has no such " << typeid(T).name());
            return nullptr;
        }

        VarDeclNode &local(const std::string &name)
        {
            return *found<VarDeclNode>([&](VarDeclNode &decl) { return decl.name_full() == "$" + name && decl.has_type(); });
        }

        TokenReference token() { return local("local").token_varname; }
        VarRefNode *var(const std::string &name) { return make<VarRefNode>(make<VarNode>(&local(name))); }

        FunctionDeclNode *function(const std::string &name)
        {
            return found<FunctionDeclNode>([&](FunctionDeclNode &decl) { return decl.func_name() == name; });
        }

        FunctionCallExprNode *call(const std::string &name, std::vector<ExprNode *> arguments)
        {
            auto *node = make<FunctionCallExprNode>(token(), std::move(arguments));
            node->decl = function(name);
            return node;
        }

        MemberAccessNode *field(ExprNode *base, const std::string &name)
        {
            const TokenReference member = found<VarDeclNode>([&](VarDeclNode &decl) { return decl.name_full() == "$" + name; })->token_varname;
            return make<MemberAccessNode>(NodeReference(base->get_node_type(), base), member);
        }

        void row(ExprNode *expr, OperandUse use, OperandKind expected, std::string label = "")
        {
            rows.push_back(Row{expr->get_node_type(), std::move(label), expr, use, expected});
        }

        void fill()
        {
            const auto quiet = [&](ExprNode *expr) { row(expr, OperandUse::t_looked_at, OperandKind::t_quiet); };
            const auto value = [&](ExprNode *expr) { row(expr, OperandUse::t_looked_at, OperandKind::t_value); };
            const auto place = [&](ExprNode *expr, OperandKind kind, const char *label) { row(expr, OperandUse::t_looked_at, kind, label); };

            quiet(make<NullNode>());
            quiet(make<LiteralIntExprNode>(token()));
            quiet(make<LiteralFloatExprNode>(token()));
            quiet(make<LiteralBoolExprNode>(token()));
            quiet(make<LiteralStringExprNode>(token()));
            quiet(make<VoidExprNode>());
            quiet(make<FunctionRefExprNode>(token(), token()));
            quiet(make<GenericValueExprNode>(token(), nullptr));
            quiet(make<ConstantDataExprNode>(token(), ValueType(ValueTypePrimitive::t_int32), std::vector<uint64_t>{}));
            quiet(make<ArrayLiteralExprNode>(std::vector<ExprNode *>{}, token()));
            quiet(make<MapLiteralExprNode>(std::vector<MapLiteralExprNode::Entry>{}, token()));
            quiet(make<ChainBaseNode>(local("local").type(), token()));

            value(found<BinaryExprNode>([](BinaryExprNode &) { return true; }));
            value(make<UnaryExprNode>(token(), var("i")));
            value(make<MoveExprNode>(var("local"), token()));
            value(make<ClassAllocExprNode>(local("obj").type(), token()));
            value(make<RetainExprNode>(var("obj")));
            value(make<StrongExprNode>(var("weak"), token()));
            value(make<ClosureExprNode>(function("number"), token()));
            value(make<InstanceOfExprNode>(var("obj"), nullptr, token()));
            value(make<ConstRefExprNode>(token(), nullptr, false));
            value(make<ConstExprNode>(token(), var("i")));
            value(make<StringInterpolationExprNode>(token()));
            value(call("made", {}));
            value(make<IndirectCallExprNode>(var("fn"), std::vector<ExprNode *>{}, token()));
            value(make<NullCoalesceExprNode>(var("maybe"), call("made", {}), token()));

            auto *base = make<ChainBaseNode>(local("local").type(), token());
            value(make<OptionalChainExprNode>(var("maybe"), call("number", {}), base, token(), ValueType(ValueTypePrimitive::t_int32)));
            place(field(base, "n"), OperandKind::t_found_again, "behind a question");

            place(var("local"), OperandKind::t_frame, "a variable");
            place(field(var("local"), "n"), OperandKind::t_frame, "a field of one");
            place(field(var("obj"), "row"), OperandKind::t_found_again, "a field of an object");
            place(found<StaticPropertyExprNode>([](StaticPropertyExprNode &) { return true; }), OperandKind::t_found_again, "a static");
            place(make<AddrOfExprNode>(field(var("obj"), "row")), OperandKind::t_found_again, "an address of one");
            place(make<DerefExprNode>(var("raw")), OperandKind::t_found_again, "through a raw address");
            place(make<PointerValueNode>(var("raw"), token()), OperandKind::t_found_again, "a raw address");
            place(
                make<TypeCastNode>(ValueType::make_pointer(ValueType(ValueTypePrimitive::t_uint32), false), make<AddrOfExprNode>(field(var("obj"), "row")), false),
                OperandKind::t_found_again,
                "an address cast to an address"
            );
            value(make<TypeCastNode>(ValueType(ValueTypePrimitive::t_int64), field(var("local"), "n"), false));
            place(make<IndexExprNode>(var("fixed"), std::vector<ExprNode *>{var("i")}, token()), OperandKind::t_found_again, "bytes under a bracket");

            auto *bracket = make<IndexExprNode>(nullptr, std::vector<ExprNode *>{}, token());
            bracket->element_call = found<IndexExprNode>([](IndexExprNode &node) { return node.element_call != nullptr; })->element_call;
            place(bracket, OperandKind::t_written_bracket, "a bracket of the program's");

            place(call("handed", {make<AddrOfExprNode>(var("local"))}), OperandKind::t_handed_out, "a borrow a body answered");
            place(field(make<DerefExprNode>(call("handed", {make<AddrOfExprNode>(var("local"))})), "n"), OperandKind::t_handed_out, "a field of one");

            place(found<MatchExprNode>([](MatchExprNode &node) { return node.yields_a_place; }), OperandKind::t_branch, "a match over places");
            place(found<MatchExprNode>([](MatchExprNode &node) { return !node.yields_a_place; }), OperandKind::t_value, "a match of values");

            // statements around a value are the value's, and around a place nobody can look it up again
            place(make<TemporaryBindExprNode>(call("made", {}), token()), OperandKind::t_value, "bound around a value");
            place(make<TemporaryBindExprNode>(field(var("obj"), "row"), token()), OperandKind::t_kept, "bound around a place");
        }
    };
}

TEST_CASE("Every kind of expression node is an operand of a known kind", "[AST][operands]")
{
    Fixture fixture;
    REQUIRE_FALSE(fixture.bundle->collector.has_critical_issues());
    fixture.fill();

    std::map<NodeType, size_t> rows;

    for (const Row &row : fixture.rows) {
        INFO(static_cast<int>(row.type) << " " << row.label);
        CHECK(operand_kind(*row.expr, row.use) == row.expected);
        rows[row.type]++;
    }

    // the last one of the enum, so what is put behind it is seen as well
    for (int at = 0; at <= static_cast<int>(NodeType::n_member_access); at++) {
        NullNode any;
        const auto type = static_cast<NodeType>(at);

        INFO("node type " << at << " has to have a row, or is no expression");
        CHECK((rows.count(type) > 0) == (type == NodeType::n_null || NodeReference(type, &any).is_expression_node()));
    }
}

TEST_CASE("What is read where it stands is a value, whatever place it is read from", "[AST][operands]")
{
    Fixture fixture;
    fixture.fill();

    for (const Row &row : fixture.rows) {
        INFO(static_cast<int>(row.type) << " " << row.label);
        const OperandKind kind = operand_kind(*row.expr, OperandUse::t_value);
        CHECK((kind == OperandKind::t_value || (kind == OperandKind::t_quiet && row.expected == OperandKind::t_quiet)));
    }

    // but a view the compiler made still names what it was made of
    FunctionCallExprNode *view = fixture.call("plain", {fixture.make<AddrOfExprNode>(fixture.field(fixture.field(fixture.var("obj"), "row"), "t"))});
    CHECK(operand_kind(*view, OperandUse::t_value) == OperandKind::t_value);
    view->is_conversion = true;
    CHECK(operand_kind(*view, OperandUse::t_value) == OperandKind::t_written_bracket);
}

TEST_CASE("A borrow somebody stored is a value, and one that is worked out is a place", "[AST][operands]")
{
    Fixture fixture;

    CHECK(operand_kind(*fixture.var("borrow"), OperandUse::t_lent) == OperandKind::t_value);
    CHECK(operand_kind(*fixture.var("raw"), OperandUse::t_lent) == OperandKind::t_value);
    CHECK(operand_kind(*fixture.make<AddrOfExprNode>(fixture.var("local")), OperandUse::t_lent) == OperandKind::t_frame);
    CHECK(operand_kind(*fixture.make<AddrOfExprNode>(fixture.field(fixture.var("obj"), "row")), OperandUse::t_lent) == OperandKind::t_found_again);
}

TEST_CASE("Whatever the storage audit would stop at, the seats look up last or keep", "[AST][operands]")
{
    Fixture fixture;
    REQUIRE_FALSE(fixture.bundle->collector.has_critical_issues());
    fixture.fill();

    const auto answers = [](OperandKind kind) {
        return is_found_last(kind) || kind == OperandKind::t_kept || kind == OperandKind::t_handed_out;
    };

    // a `?->` over something that may move
    const auto marker = [](const ChainBaseNode &) { return true; };
    const TokenReference n = fixture.field(fixture.var("local"), "n")->get_member_name();
    size_t movable = 0;

    // every shape there is, and up to three steps of every kind behind it
    std::vector<ExprNode *> places;

    for (const Row &row : fixture.rows) {
        places.push_back(row.expr);
    }

    for (size_t depth = 0, from = 0; depth < 3; depth++) {
        const size_t until = places.size();

        for (; from < until; from++) {
            ExprNode *base = places[from];

            if (base->result_type().is_void() || is_undetermined_type(base->result_type())) {
                continue;
            }

            auto *bracket = fixture.make<IndexExprNode>(nullptr, std::vector<ExprNode *>{}, fixture.token());
            bracket->element_call = fixture.call("operator []", {fixture.make<AddrOfExprNode>(base)});

            places.push_back(fixture.make<MemberAccessNode>(NodeReference(base->get_node_type(), base), n));
            places.push_back(fixture.make<AddrOfExprNode>(base));
            places.push_back(bracket);
            places.push_back(fixture.make<TemporaryBindExprNode>(base, fixture.token()));
            places.push_back(fixture.make<TypeCastNode>(ValueType::make_pointer(ValueType(ValueTypePrimitive::t_uint32), false), base, true));

            if (base->result_type().is_pointer()) {
                places.push_back(fixture.make<DerefExprNode>(base));
            }
        }
    }

    for (ExprNode *place : places) {
        // the marker by itself is the slot the question left
        if (place->get_node_type() == NodeType::n_expr_chain_base || !may_move_under(*place, marker)) {
            continue;
        }

        movable++;
        INFO(place->node_description());
        REQUIRE((!place->result_type().is_pointer() || answers(operand_kind(*place, OperandUse::t_lent))));
        REQUIRE(answers(operand_kind(*place, OperandUse::t_looked_at)));
    }

    CHECK(movable > 100);
}
