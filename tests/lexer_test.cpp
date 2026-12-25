#include <catch2/catch_test_macros.hpp>

#include <cstdint>

#include <Lexer.h>
#include <Parser/ConditionalFilter.h>
#include <Parser/DroppedDeclaration.h>
#include <Compiler/TargetFacts.h>


TEST_CASE("Token References", "[lexer]")
{

    TokenCollection tokens;

    tokens.push("foo", Token::Type::t_identifier, 0, 0);
    tokens.push("bar", Token::Type::t_identifier, 0, 0);

    auto foo = tokens[0];
    auto bar = tokens[1];

    REQUIRE( foo.value() == "foo" );
    REQUIRE( bar.value() == "bar" );

    REQUIRE( foo.type() == Token::Type::t_identifier );
    REQUIRE( bar.type() == Token::Type::t_identifier );
}

TEST_CASE("Numeric Literals", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(
        tokens,
        "42 " // decimal
        "-42 " // negative decimal

        "1.0 " // double
        "-1.0 " // negative double

        "1.0f " // float
        "-1.0f " // negative float

        "1. " // double autozero
        "-1. " // negative double autozero

        "1.f " // float autozero
        "-1.f " // negative float autozero

        "3.1415926535897932384626433" // pi

        // todo add scientific notation
    );

    auto decimal = tokens[0];
    REQUIRE( decimal.type() == Token::Type::t_integer_literal );
    REQUIRE( decimal.value() == "42" );

    auto negative_decimal = tokens[1];
    REQUIRE( negative_decimal.type() == Token::Type::t_integer_literal );
    REQUIRE( negative_decimal.value() == "-42" );

    auto double_literal = tokens[2];
    REQUIRE( double_literal.type() == Token::Type::t_floating_literal );
    REQUIRE( double_literal.value() == "1.0" );

    auto negative_double_literal = tokens[3];
    REQUIRE( negative_double_literal.type() == Token::Type::t_floating_literal );
    REQUIRE( negative_double_literal.value() == "-1.0" );

    auto float_literal = tokens[4];
    REQUIRE( float_literal.type() == Token::Type::t_floating_literal );
    REQUIRE( float_literal.value() == "1.0f" );

    auto negative_float_literal = tokens[5];
    REQUIRE( negative_float_literal.type() == Token::Type::t_floating_literal );
    REQUIRE( negative_float_literal.value() == "-1.0f" );

    auto double_autozero = tokens[6];
    REQUIRE( double_autozero.type() == Token::Type::t_floating_literal );
    REQUIRE( double_autozero.value() == "1.0" );

    auto negative_double_autozero = tokens[7];
    REQUIRE( negative_double_autozero.type() == Token::Type::t_floating_literal );
    REQUIRE( negative_double_autozero.value() == "-1.0" );

    auto float_autozero = tokens[8];
    REQUIRE( float_autozero.type() == Token::Type::t_floating_literal );
    REQUIRE( float_autozero.value() == "1.0f" );

    auto negative_float_autozero = tokens[9];
    REQUIRE( negative_float_autozero.type() == Token::Type::t_floating_literal );
    REQUIRE( negative_float_autozero.value() == "-1.0f" );

    auto pi = tokens[10];
    REQUIRE( pi.type() == Token::Type::t_floating_literal );
    REQUIRE( pi.value() == "3.1415926535897932384626433" );
}

// **a dot followed by a dot is not a decimal point.** the range operator `..` is spelled out of two
// ordinary t_dot tokens, and LexerFunction::NumericLiteral runs ahead of the symbol trie - so without
// one character of lookahead `0..10` lexes as the float `0.0`, a stray `.` and `10`, and no `..` is
// ever formed for AST::OperatorRegistry to match
TEST_CASE("A range's dots are not a decimal point", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "0..10");

    REQUIRE( tokens.tokens.size() == 4 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_integer_literal );
    REQUIRE( tokens.token_values[0] == "0" );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_dot );
    REQUIRE( tokens.tokens[2].type == Token::Type::t_dot );
    REQUIRE( tokens.tokens[3].type == Token::Type::t_integer_literal );
    REQUIRE( tokens.token_values[3] == "10" );

    // the inclusive form is the same three tokens plus the `=`, which is why `..=` needs no token type
    // of its own - the operator registry reassembles it out of what is already here
    tokens.clear();
    lexer.tokenize(tokens, "1..=5");

    REQUIRE( tokens.tokens.size() == 5 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_integer_literal );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_dot );
    REQUIRE( tokens.tokens[2].type == Token::Type::t_dot );
    REQUIRE( tokens.tokens[3].type == Token::Type::t_assign );
    REQUIRE( tokens.tokens[4].type == Token::Type::t_integer_literal );

    // and a float beside one is untouched: the fraction run stops at the first dot on its own, so this
    // never needed the lookahead and must not have been changed by it
    tokens.clear();
    lexer.tokenize(tokens, "1.0..2.5");

    REQUIRE( tokens.tokens.size() == 4 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_floating_literal );
    REQUIRE( tokens.token_values[0] == "1.0" );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_dot );
    REQUIRE( tokens.tokens[2].type == Token::Type::t_dot );
    REQUIRE( tokens.tokens[3].type == Token::Type::t_floating_literal );
    REQUIRE( tokens.token_values[3] == "2.5" );

    // `1.` keeps its implicit zero - the one shape where the guard could have eaten a real decimal point
    tokens.clear();
    lexer.tokenize(tokens, "1. ");

    REQUIRE( tokens.tokens.size() == 1 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_floating_literal );
    REQUIRE( tokens.token_values[0] == "1.0" );
}

TEST_CASE("Strings", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "'foo', 'bar'");

    REQUIRE( tokens.tokens.size() == 3 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_string_literal );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_comma );
    REQUIRE( tokens.tokens[2].type == Token::Type::t_string_literal );

    // check the values
    REQUIRE( tokens.token_values[0] == "'foo'" );

    tokens.clear();

    // different quotes
    lexer.tokenize(tokens, "\"foo\", \"bar\"");
    REQUIRE( tokens.tokens.size() == 3 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_string_literal );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_comma );
    REQUIRE( tokens.tokens[2].type == Token::Type::t_string_literal );

    // check the values
    REQUIRE( tokens.token_values[0] == "\"foo\"" );

    // test empty string
    tokens.clear();
    lexer.tokenize(tokens, "''");

    REQUIRE( tokens.tokens[0].type == Token::Type::t_string_literal );
    REQUIRE( tokens.token_values[0] == "''" );

    // test string with escaped quotes
    tokens.clear();
    lexer.tokenize(tokens, "'\\'foo\\''");

    REQUIRE( tokens.tokens[0].type == Token::Type::t_string_literal );
    REQUIRE( tokens.token_values[0] == "'\\'foo\\''" );

    // test line breaks
    tokens.clear();
    lexer.tokenize(tokens, "'foo\nbar'");

    REQUIRE( tokens.tokens[0].type == Token::Type::t_string_literal );
    REQUIRE( tokens.token_values[0] == "'foo\nbar'" );

    // test utf-8
    tokens.clear();
    lexer.tokenize(tokens, "'🍕'");

    REQUIRE( tokens.tokens[0].type == Token::Type::t_string_literal );
    REQUIRE( tokens.token_values[0] == "'🍕'" );
}

TEST_CASE("Unterminated String", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    REQUIRE_THROWS_AS( lexer.tokenize(tokens, "'foo"), Lexer::UnterminatedStringException );
}

TEST_CASE("Variable Names", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "$foo, $bar");

    REQUIRE( tokens.tokens[0].type == Token::Type::t_varname );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_comma );
    REQUIRE( tokens.tokens[2].type == Token::Type::t_varname );

    // check the values
    REQUIRE( tokens.token_values[0] == "$foo" );
    REQUIRE( tokens.token_values[2] == "$bar" );
}

TEST_CASE("Variable Names Incomplete", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "$$bar");

    REQUIRE( tokens.tokens[0].type == Token::Type::t_varname );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_varname );

    // check the values
    REQUIRE( tokens.token_values[0] == "$" );
    REQUIRE( tokens.token_values[1] == "$bar" );
}


TEST_CASE("HexLiterals", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "0x0, 0x1");

    REQUIRE( tokens.tokens.size() == 3 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_hex_literal );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_comma );
    REQUIRE( tokens.tokens[2].type == Token::Type::t_hex_literal );

    // check the values
    REQUIRE( tokens.token_values[0] == "0x0" );
    REQUIRE( tokens.token_values[2] == "0x1" );

    // check long hex literals
    tokens.clear();
    lexer.tokenize(tokens, "0x1234567890abcdef");
    REQUIRE( tokens.tokens[0].type == Token::Type::t_hex_literal );
    REQUIRE( tokens.token_values[0] == "0x1234567890abcdef" );

    // check uppercase hex literals
    tokens.clear();
    lexer.tokenize(tokens, "0x1234567890ABCDEF");
    REQUIRE( tokens.tokens[0].type == Token::Type::t_hex_literal );
    REQUIRE( tokens.token_values[0] == "0x1234567890ABCDEF" );
}

TEST_CASE("Single Line Comments", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "foo // bar");

    REQUIRE( tokens.tokens.size() == 1 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_identifier );

    // check the values
    REQUIRE( tokens.token_values[0] == "foo" );
}

TEST_CASE("Multi Line Comments", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "hey /* this\nis\na\ncomment */ ronon");

    REQUIRE( tokens.tokens.size() == 2 );
    REQUIRE( tokens.tokens[0].type == Token::Type::t_identifier );
    REQUIRE( tokens.tokens[1].type == Token::Type::t_identifier );

    // check the values
    REQUIRE( tokens.token_values[0] == "hey" );
    REQUIRE( tokens.token_values[1] == "ronon" );
}

TEST_CASE("Doc comments are recorded without becoming tokens", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "/** adds two numbers */\nfunction add");

    REQUIRE(tokens.tokens.size() == 2);
    REQUIRE(tokens.tokens[0].type == Token::Type::t_function);
    REQUIRE(tokens.tokens[1].type == Token::Type::t_identifier);
    REQUIRE(tokens.doc_comments.size() == 1);
    REQUIRE(tokens.doc_comments[0].next_token_index == 0);
    REQUIRE(tokens.doc_comments[0].text == "/** adds two numbers */");
}

TEST_CASE("ordinary block comments are not doc comments", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "/* not a doc */ function add");

    REQUIRE(tokens.tokens.size() == 2);
    REQUIRE(tokens.doc_comments.empty());
}

TEST_CASE("the last of two adjacent doc comments wins", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "/** first */\n/** second */\nfunction add");

    REQUIRE(tokens.doc_comments.size() == 1);
    REQUIRE(tokens.doc_comments[0].text == "/** second */");
    REQUIRE(tokens.doc_comments[0].next_token_index == 0);
}

namespace
{
    // the tokens of `source` after the filter, on a linux target compiling no test blocks
    TokenCollection filtered(const std::string &source)
    {
        Lexer lexer;
        TokenCollection tokens;
        lexer.tokenize(tokens, source);

        Compiler::TargetFacts facts = Compiler::TargetFacts::host();
        facts.operating_system = "linux";
        facts.tests = false;

        AST::TokenFilterRefusal refusal;
        REQUIRE(Parser::filter_conditional_tokens(tokens, 0, facts, refusal));
        REQUIRE(refusal.message.empty());
        return tokens;
    }
}

TEST_CASE("a doc comment moves with its token when a region before it is dropped", "[lexer][conditional]")
{
    const TokenCollection tokens = filtered(
        "#[if: os == windows]\n"
        "function gone() {}\n"
        "#[end]\n"
        "/** kept */\n"
        "function kept() {}\n"
    );

    REQUIRE(tokens.token_values[0] == "function");
    REQUIRE(tokens.doc_comment_at(0) != nullptr);
    REQUIRE(tokens.doc_comment_at(0)->text == "/** kept */");
}

TEST_CASE("a doc comment inside a dropped region goes with it", "[lexer][conditional]")
{
    const TokenCollection tokens = filtered(
        "#[if: os == windows]\n"
        "/** windows only */\n"
        "function gone() {}\n"
        "#[end]\n"
        "function next() {}\n"
    );

    REQUIRE(tokens.doc_comments.empty());
    REQUIRE(tokens.doc_comment_at(0) == nullptr);
}

TEST_CASE("a doc comment above a directive documents what the region keeps", "[lexer][conditional]")
{
    const TokenCollection tokens = filtered(
        "/** linux only */\n"
        "#[if: os == linux]\n"
        "function here() {}\n"
        "#[end]\n"
    );

    REQUIRE(tokens.token_values[0] == "function");
    REQUIRE(tokens.doc_comment_at(0) != nullptr);
    REQUIRE(tokens.doc_comment_at(0)->text == "/** linux only */");
}

TEST_CASE("a doc comment on a dropped test block is not lent to the next declaration", "[lexer][conditional]")
{
    const TokenCollection tokens = filtered(
        "/** about the test */\n"
        "test adds_up { }\n"
        "function after() {}\n"
    );

    REQUIRE(tokens.token_values[0] == "function");
    REQUIRE(tokens.doc_comment_at(0) == nullptr);
}

TEST_CASE("a trailing doc comment names nothing after the filter", "[lexer][conditional]")
{
    const TokenCollection tokens = filtered("function only() {}\n/** dangling */\n");

    REQUIRE(tokens.doc_comments.empty());
}

namespace
{
    Compiler::TargetFacts dropping_laws()
    {
        Compiler::TargetFacts facts = Compiler::TargetFacts::host();
        facts.tests = false;
        facts.laws = false;
        return facts;
    }

    // the tokens of `source` after a filter that drops laws, joined with spaces
    std::string kept_without_laws(const std::string &source)
    {
        Lexer lexer;
        TokenCollection tokens;
        lexer.tokenize(tokens, source);

        AST::TokenFilterRefusal refusal;
        REQUIRE(Parser::filter_conditional_tokens(tokens, 0, dropping_laws(), refusal));
        REQUIRE(refusal.message.empty());

        std::string joined;
        for (const std::string &value : tokens.token_values) {
            joined += joined.empty() ? value : " " + value;
        }
        return joined;
    }

    // the refusal a filter dropping laws gives `source`
    AST::TokenFilterRefusal law_refusal(const std::string &source)
    {
        Lexer lexer;
        TokenCollection tokens;
        lexer.tokenize(tokens, source);

        AST::TokenFilterRefusal refusal;
        REQUIRE_FALSE(Parser::filter_conditional_tokens(tokens, 0, dropping_laws(), refusal));
        return refusal;
    }
}

TEST_CASE("a law outside test and prove never reaches pass 1", "[lexer][conditional]")
{
    REQUIRE(kept_without_laws("law holds(int32 $a) => $a == $a;\nfunction after() {}\n")
        == "function after ( ) { }");

    REQUIRE(kept_without_laws(
        "axiom ones(uint64 $x) where $x == 0 => count_ones($x) == 0;\n"
        "echo 1;\n"
    ) == "echo 1 ;");

    REQUIRE(kept_without_laws(
        "law f::proven(int32 $a) => f($a) == $a { apply holds($a); }\n"
        "echo 1;\n"
    ) == "echo 1 ;");

    REQUIRE(kept_without_laws(
        "public axiom {\n"
        "    ones(uint64 $x) where $x == 0 => count_ones($x) == 0;\n"
        "    #[inline] twos(uint64 $x) => count_ones($x) == count_ones($x);\n"
        "}\n"
        "echo 1;\n"
    ) == "echo 1 ;");
}

TEST_CASE("an axiom about a type is never dropped", "[lexer][conditional]")
{
    // every build reads it: the type's fields are nobody else's to write
    REQUIRE(kept_without_laws(
        "axiom array<T> : law::sequence<T>;\n"
        "axiom ones(uint64 $x) => count_ones($x) == count_ones($x);\n"
        "axiom str::text : law::text_builder;\n"
    ) == "axiom array < T > : law :: sequence < T > ; axiom str :: text : law :: text_builder ;");
}

TEST_CASE("a declaration named law or axiom is no law", "[lexer][conditional]")
{
    REQUIRE(kept_without_laws("struct axiom {\n    int32 $law;\n}\n") == "struct axiom { int32 $law ; }");
    REQUIRE(kept_without_laws("struct law {\n    int32 $axiom;\n}\n") == "struct law { int32 $axiom ; }");
    REQUIRE(kept_without_laws("function axiom() {}\nfunction law() {}\n") == "function axiom ( ) { } function law ( ) { }");
}

TEST_CASE("a law's claim may hold the braces of a match or a closure", "[lexer][conditional]")
{
    REQUIRE(kept_without_laws(
        "law matched(Nat $n) => match ($n) { .zero => 0, else => 1 } == 1 { no proof here }\n"
        "echo 1;\n"
    ) == "echo 1 ;");

    REQUIRE(kept_without_laws(
        "law closed(int32 $a) => apply(function (int32 $b) : bool { return true; }, $a);\n"
        "echo 1;\n"
    ) == "echo 1 ;");
}

TEST_CASE("a dropped declaration takes its visibility word with it", "[lexer][conditional]")
{
    REQUIRE(kept_without_laws("public law shown(int32 $a) => $a == $a;\nfunction after() {}\n")
        == "function after ( ) { }");

    REQUIRE(kept_without_laws("public test hidden { }\nfunction after() {}\n")
        == "function after ( ) { }");

    REQUIRE(kept_without_laws("public function kept() {}\n") == "public function kept ( ) { }");
}

TEST_CASE("a proof and a waiver in a type body are dropped with the laws", "[lexer][conditional]")
{
    REQUIRE(kept_without_laws(
        "struct Gate : contract::comparable<Gate> {\n"
        "    int32 $rank;\n"
        "    law irreflexive { nonsense; }\n"
        "    unsafe law transitive 'a reason';\n"
        "}\n"
    ) == "struct Gate : contract :: comparable < Gate > { int32 $rank ; }");
}

TEST_CASE("`law` stays a name wherever it starts no law", "[lexer][conditional]")
{
    const std::string source =
        "function law(int32 $a) : int32 { law::invariant(true); return law($a); }\n"
        "int32 $law = law(2);\n";

    REQUIRE(kept_without_laws(source).find("function law ( int32 $a )") == 0);
    REQUIRE(kept_without_laws(source).find("law :: invariant ( true )") != std::string::npos);
    REQUIRE(kept_without_laws(source).find("int32 $law = law ( 2 ) ;") != std::string::npos);
}

TEST_CASE("a doc comment on a dropped law is not lent to the next declaration", "[lexer][conditional]")
{
    Lexer lexer;
    TokenCollection tokens;
    lexer.tokenize(tokens, "/** about the law */\nlaw holds(int32 $a) => true;\nfunction after() {}\n");

    AST::TokenFilterRefusal refusal;
    REQUIRE(Parser::filter_conditional_tokens(tokens, 0, dropping_laws(), refusal));

    REQUIRE(tokens.token_values[0] == "function");
    REQUIRE(tokens.doc_comment_at(0) == nullptr);
}

TEST_CASE("a dropped law whose end cannot be found is refused where it starts", "[lexer][conditional]")
{
    const AST::TokenFilterRefusal unended = law_refusal("echo 1;\nlaw open(int32 $a) => $a == $a\n");
    REQUIRE(unended.message == "this law is never ended - add ';' after its claim");
    REQUIRE(unended.line == 2);

    const AST::TokenFilterRefusal braced = law_refusal("interface I {\n    law open(int32 $a) => true\n}\n");
    REQUIRE(braced.message == "this law is never ended - add ';' after its claim");
    REQUIRE(braced.line == 2);

    REQUIRE(law_refusal("law open(int32 $a) => true { apply x(;\n").message
        == "this law's proof is never closed - add '}'");
    REQUIRE(law_refusal("struct S { law p { apply;\n").message
        == "this proof's body is never closed - add '}'");
    REQUIRE(law_refusal("struct S { unsafe law p 'why' }\n").message == "a waiver ends with ';'");
    REQUIRE(law_refusal("law {\n    open(int32 $a) => true;\n").message
        == "this block of laws is never closed - add '}'");
}

TEST_CASE("a word that names something owes a claim no brace", "[lexer][conditional]")
{
    REQUIRE(kept_without_laws(
        "law named(const M& $k) => $k->match == $k->function { law::shows(true); }\n"
        "echo 1;\n"
    ) == "echo 1 ;");

    REQUIRE(kept_without_laws(
        "law typed(int32 $k) => of<function<int32()>>($k) { law::shows(true); }\n"
        "echo 1;\n"
    ) == "echo 1 ;");
}

TEST_CASE("where a law or a test ends is asked of the tokens its conditions keep", "[lexer][conditional]")
{
    const std::string cut =
        "law w(int32 $k) => $k == $k\n"
        "#[if: nowhere]\n{\n#[end]\n;\n"
        "echo 1;\n"
        "#[if: nowhere]\n}\n#[end]\n";

    REQUIRE(kept_without_laws(cut) == "echo 1 ;");
    REQUIRE(kept_without_laws("test t {\n#[if: nowhere]\n{\n#[end]\n}\necho 1;\n") == "echo 1 ;");
}

TEST_CASE("a law or a test read otherwise than it would be dropped is named", "[lexer][conditional]")
{
    Lexer lexer;
    TokenCollection tokens;
    lexer.tokenize(tokens, "#[inline] public law w(int32 $a) => $a == $a;\ntest t { }\necho 1;\n");

    const size_t law = 5;
    const size_t test = 16;
    REQUIRE(tokens.token_values[law] == "law");
    REQUIRE(tokens.token_values[test] == "test");

    const size_t all = tokens.size();
    REQUIRE(Parser::misread_declarations(tokens, all, { { law, test }, { test, test + 4 } }).empty());

    // one that ends elsewhere, one the parser never read, and one the scan never sees
    REQUIRE(Parser::misread_declarations(tokens, all, { { law, test + 4 }, { test, test + 4 } }) == std::vector<size_t> { law });
    REQUIRE(Parser::misread_declarations(tokens, all, { { law, test } }) == std::vector<size_t> { test });
    REQUIRE(Parser::misread_declarations(tokens, all, { { law, test }, { test, test + 4 }, { all - 3, all } }) == std::vector<size_t> { all - 3 });
}

TEST_CASE("a build that checks laws keeps every token of one", "[lexer][conditional]")
{
    Lexer lexer;
    TokenCollection tokens;
    lexer.tokenize(tokens, "public law holds(int32 $a) => $a == $a;\n");
    const size_t before = tokens.size();

    Compiler::TargetFacts facts = dropping_laws();
    facts.laws = true;

    AST::TokenFilterRefusal refusal;
    REQUIRE(Parser::filter_conditional_tokens(tokens, 0, facts, refusal));
    REQUIRE(tokens.size() == before);
}

TEST_CASE("Multi Line Comments Unterminated", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    REQUIRE_THROWS_AS( lexer.tokenize(tokens, "hey /* this\nis\na\ncomment ronon"), Lexer::UnterminatedCommentException );
}

TEST_CASE("Predefined Operatos", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    // arithmetic operators
    lexer.tokenize(tokens, "+ - * / % ** ++ --");

    REQUIRE( tokens[0].type() == Token::Type::t_op_add );
    REQUIRE( tokens[1].type() == Token::Type::t_op_sub );
    REQUIRE( tokens[2].type() == Token::Type::t_op_mul );
    REQUIRE( tokens[3].type() == Token::Type::t_op_div );
    REQUIRE( tokens[4].type() == Token::Type::t_op_mod );
    REQUIRE( tokens[5].type() == Token::Type::t_op_pow );
    REQUIRE( tokens[6].type() == Token::Type::t_op_inc );
    REQUIRE( tokens[7].type() == Token::Type::t_op_dec );

    // logical operators
    tokens.clear();
    lexer.tokenize(tokens, "== != < > <= >=");

    REQUIRE( tokens[0].type() == Token::Type::t_logical_eq );
    REQUIRE( tokens[1].type() == Token::Type::t_logical_neq );
    REQUIRE( tokens[2].type() == Token::Type::t_open_angle );
    REQUIRE( tokens[3].type() == Token::Type::t_close_angle );
    REQUIRE( tokens[4].type() == Token::Type::t_logical_leq );
    REQUIRE( tokens[5].type() == Token::Type::t_logical_geq );

    // comperison operators
    tokens.clear();
    lexer.tokenize(tokens, "&& ||");

    REQUIRE( tokens[0].type() == Token::Type::t_logical_and );
    REQUIRE( tokens[1].type() == Token::Type::t_logical_or );
}

TEST_CASE("Predefined Keywords", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(
        tokens,
        "const "
        "echo "
        "true "
        "false "
    );

    REQUIRE( tokens[0].type() == Token::Type::t_const );
    REQUIRE( tokens[1].type() == Token::Type::t_echo );
    REQUIRE( tokens[2].type() == Token::Type::t_bool_literal );
    REQUIRE( tokens[3].type() == Token::Type::t_bool_literal );
}

// the lexer has no knowledge of custom operators at all - that is the design, not an omission. a
// declared symbol lexes as the ordinary tokens it is spelled out of, and AST::OperatorRegistry
// matches the sequence in the parser (see the match_at cases in ast_ops_test.cpp)
//
// this used to be an "Operator Prepass" test over a per-file registry the lexer fed back into
// itself. what it pinned that is still worth pinning is that `<=>` reaches the parser *at all*, as
// two tokens the registry can put back together
TEST_CASE("A custom operator symbol lexes as ordinary tokens", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    std::string code =
        "operator (int $foo) <=> (int $bar) : int {"
        "    return $foo + $bar;"
        "}"
        "echo 42 <=> 69";

    lexer.tokenize(tokens, code);

    REQUIRE( tokens.tokens[0].type == Token::Type::t_operator );

    // `echo 42 <=> 69` is the tail, so index off the end rather than counting the declaration's
    // tokens - which would make this test fail for the wrong reason if the grammar around it moved
    // five tokens, because `<=>` is two of them - which is the whole point
    const size_t tail = tokens.tokens.size() - 5;

    // `<=>` is `<=` then `>`, adjacent - the two halves the registry's longest-match reassembles
    REQUIRE( tokens.tokens[tail].type == Token::Type::t_echo );
    REQUIRE( tokens.tokens[tail + 1].type == Token::Type::t_integer_literal );
    REQUIRE( tokens.tokens[tail + 2].type == Token::Type::t_logical_leq );
    REQUIRE( tokens.tokens[tail + 3].type == Token::Type::t_close_angle );
    REQUIRE( tokens.tokens[tail + 4].type == Token::Type::t_integer_literal );

    // and no token anywhere carries t_op_custom, which is now only an Operator discriminator
    for (const auto &token : tokens.tokens) {
        REQUIRE( token.type != Token::Type::t_op_custom );
    }
}
TEST_CASE("The pointer-of operator lexes without disturbing colons", "[lexer][pointer]")
{
    Lexer lexer;
    TokenCollection tokens;

    // `:$` is a two character token sharing the trie's ':' node with the plain colon and with
    // the namespace separator. a StringToken's priority is its length, so the longest match at
    // that node wins and the three stay distinguishable
    lexer.tokenize(tokens, "$p:$ a::b : c");

    REQUIRE( tokens[0].type() == Token::Type::t_varname );
    REQUIRE( tokens[1].type() == Token::Type::t_ptr_of );
    REQUIRE( tokens[2].type() == Token::Type::t_identifier );
    REQUIRE( tokens[3].type() == Token::Type::t_namespace_sep );
    REQUIRE( tokens[4].type() == Token::Type::t_identifier );
    REQUIRE( tokens[5].type() == Token::Type::t_colon );
    REQUIRE( tokens[6].type() == Token::Type::t_identifier );
}

TEST_CASE("The pointer-of operator chains", "[lexer][pointer]")
{
    Lexer lexer;
    TokenCollection tokens;

    // the trailing '$' is what makes this spellable at all - two bare colons back to back
    // would always lex as the namespace separator
    lexer.tokenize(tokens, "$pp:$:$");

    REQUIRE( tokens[0].type() == Token::Type::t_varname );
    REQUIRE( tokens[1].type() == Token::Type::t_ptr_of );
    REQUIRE( tokens[2].type() == Token::Type::t_ptr_of );
}

TEST_CASE("'&' is a reference only when it abuts a name", "[lexer][pointer]")
{
    Lexer lexer;
    TokenCollection tokens;

    // the whole disambiguation between bitwise-and and reference is one character of whitespace
    // (book/concept/pointers_and_refs_v2.md, "Taking addresses"). the parser then has to accept
    // both spellings wherever a `&` can only mean a reference - a type suffix or a cast - and
    // exactly one of them where it could be either, which is expression position
    lexer.tokenize(tokens, "$a & $b");

    REQUIRE( tokens[0].type() == Token::Type::t_varname );
    REQUIRE( tokens[1].type() == Token::Type::t_and );
    REQUIRE( tokens[2].type() == Token::Type::t_varname );

    TokenCollection tight;
    lexer.tokenize(tight, "$a &$b");

    REQUIRE( tight[0].type() == Token::Type::t_varname );
    REQUIRE( tight[1].type() == Token::Type::t_ref );
    REQUIRE( tight[2].type() == Token::Type::t_varname );
}

TEST_CASE("'&&' is one token, not two references", "[lexer][pointer]")
{
    Lexer lexer;
    TokenCollection tokens;

    // why `int&& $x` cannot reach the type parser's "a reference cannot be taken twice"
    // diagnostic: there is no second `&` token for it to see. the spaced `int& &` can
    lexer.tokenize(tokens, "int&& $x");

    REQUIRE( tokens[0].type() == Token::Type::t_identifier );
    REQUIRE( tokens[1].type() == Token::Type::t_logical_and );
}

TEST_CASE("An attribute needs a space before a '$' value", "[lexer][pointer]")
{
    Lexer lexer;

    // the one casualty of giving `:$` its own token: inside an attribute, `#[cache:$ttl]` now
    // lexes the separator and the sigil together and the value is lost. the doc calls this out
    // and requires the spaced form (book/concept/pointers_and_refs_v2.md, "Reaching the pointer
    // itself"). pinned so the requirement is a decision rather than a surprise
    TokenCollection glued;
    lexer.tokenize(glued, "#[cache:$ttl]");

    bool has_ptr_of = false;
    for (size_t i = 0; i < glued.size(); i++) {
        if (glued[i].type() == Token::Type::t_ptr_of) {
            has_ptr_of = true;
        }
    }
    REQUIRE( has_ptr_of );

    // spaced, the colon stays a colon and the value is a varname again
    TokenCollection spaced;
    lexer.tokenize(spaced, "#[cache: $ttl]");

    bool has_colon = false;
    bool has_varname = false;
    for (size_t i = 0; i < spaced.size(); i++) {
        if (spaced[i].type() == Token::Type::t_colon) {
            has_colon = true;
        }
        if (spaced[i].type() == Token::Type::t_varname) {
            has_varname = true;
        }
    }
    REQUIRE( has_colon );
    REQUIRE( has_varname );
}

TEST_CASE("Keywords are whole words", "[lexer]")
{
    Lexer lexer;

    // an identifier that merely begins with a keyword is one identifier. this used to split at
    // the keyword boundary, because keywords were matched as prefixes in the lexer's trie:
    // `constructor` came out as `const` + `ructor` and `forward` as `for` + `ward`
    for (const auto &name : {
        "constructor", "constant", "forward", "format", "classify", "elsewhere",
        "enumerate", "structure", "nullable", "pointer", "iterate", "asset",
        "breakpoint", "continues", "externals", "returns", "iffy", "whiles",
        "functional", "namespaces", "echoing", "truely", "falsehood",
    }) {
        TokenCollection tokens;
        lexer.tokenize(tokens, name);

        REQUIRE( tokens.size() == 1 );
        REQUIRE( tokens[0].type() == Token::Type::t_identifier );
        REQUIRE( tokens[0].value() == name );
    }

    // the bare keywords still lex as keywords
    const std::vector<std::pair<const char *, Token::Type>> keywords = {
        { "const", Token::Type::t_const },
        { "echo", Token::Type::t_echo },
        { "function", Token::Type::t_function },
        { "return", Token::Type::t_return },
        { "if", Token::Type::t_if },
        { "else", Token::Type::t_else },
        { "while", Token::Type::t_while },
        { "for", Token::Type::t_for },
        { "break", Token::Type::t_break },
        { "continue", Token::Type::t_continue },
        { "namespace", Token::Type::t_namespace },
        { "use", Token::Type::t_use },
        { "ptr", Token::Type::t_ptr },
        { "null", Token::Type::t_null },
        { "struct", Token::Type::t_struct },
        { "class", Token::Type::t_class },
        { "enum", Token::Type::t_enum },
        { "case", Token::Type::t_case },
        { "match", Token::Type::t_match },
        { "extern", Token::Type::t_extern },
        { "as", Token::Type::t_as },
        { "true", Token::Type::t_bool_literal },
        { "false", Token::Type::t_bool_literal },
    };

    for (const auto &[spelling, type] : keywords) {
        TokenCollection tokens;
        lexer.tokenize(tokens, spelling);

        REQUIRE( tokens.size() == 1 );
        REQUIRE( tokens[0].type() == type );
    }

    // a keyword still terminates on a non-identifier character rather than needing whitespace
    TokenCollection tight;
    lexer.tokenize(tight, "if(true){}else{}");

    // if ( true ) { } else { }
    REQUIRE( tight[0].type() == Token::Type::t_if );
    REQUIRE( tight[2].type() == Token::Type::t_bool_literal );
    REQUIRE( tight[6].type() == Token::Type::t_else );

    // the symbol keywords never went through the word path and are unaffected
    TokenCollection symbols;
    lexer.tokenize(symbols, "a::b");

    REQUIRE( symbols[0].type() == Token::Type::t_identifier );
    REQUIRE( symbols[1].type() == Token::Type::t_namespace_sep );
    REQUIRE( symbols[2].type() == Token::Type::t_identifier );
}

TEST_CASE("foreach and the double arrow", "[lexer]")
{
    Lexer lexer;
    TokenCollection tokens;

    lexer.tokenize(tokens, "foreach for forward foreachable $k => $v $a >= $b $x = $y");

    // `foreach` and `for` share a trie node, and a KeywordToken's priority is its length - so the
    // longer one is tried first and `for` still lexes on its own. `forward` and `foreachable` stay
    // identifiers because the keyword form checks for a word boundary, which a plain StringToken - a
    // prefix match - would not
    REQUIRE( tokens[0].type() == Token::Type::t_foreach );
    REQUIRE( tokens[1].type() == Token::Type::t_for );
    REQUIRE( tokens[2].type() == Token::Type::t_identifier );
    REQUIRE( tokens[3].type() == Token::Type::t_identifier );

    // `=>` is one token, and it disturbs neither spelling that shares a character with it
    REQUIRE( tokens[4].type() == Token::Type::t_varname );
    REQUIRE( tokens[5].type() == Token::Type::t_double_arrow );
    REQUIRE( tokens[6].type() == Token::Type::t_varname );

    REQUIRE( tokens[8].type() == Token::Type::t_logical_geq );
    REQUIRE( tokens[11].type() == Token::Type::t_assign );
}
