#include "Compiler/LawObligationMint.h"

#include "AST/ASTLaw.h"
#include "AST/ASTModule.h"
#include "AST/ASTTypeInvariant.h"
#include "AST/ASTValueType.h"
#include "AST/FunctionDeclNode.h"
#include "AST/TypeDeclNode.h"
#include "AST/TypeNode.h"

#include <fmt/core.h>

AST::FunctionDeclNode &Compiler::LawObligationMint::mint(AST::Module &module, const std::string &name, const TokenReference &at)
{
    auto &law = module.nodes.emplace_back<AST::FunctionDeclNode>(
        module.make_virtual_token(AST::law_function_name(name), Token::Type::t_identifier, at),
        at
    );

    law.member_kind = AST::MemberKind::t_law;
    law.return_type = &module.nodes.emplace_back<AST::TypeNode>(AST::ValueType(AST::ValueTypePrimitive::t_bool));
    return law;
}

Compiler::LawObligationMint::Minted Compiler::LawObligationMint::total(
    const std::string &type,
    AST::FunctionDeclNode &answer,
    const AST::FunctionDeclNode &like,
    AST::Module &module,
    const TokenReference &at
)
{
    const std::string name = fmt::format("{}::{}$total", type, answer.func_name());
    AST::FunctionDeclNode *&law = _totals[&answer];

    if (law != nullptr) {
        return { law, name, false };
    }

    law = &mint(module, name, at);
    law->declared_in = like.declared_in;
    law->ast_namespace = like.ast_namespace;
    law->owed_total = &answer;
    _minted.collect(*law);

    return { law, name };
}

Compiler::LawObligationMint::Minted Compiler::LawObligationMint::invariant(const AST::InvariantObligation &obligation)
{
    const AST::FunctionDeclNode *producer = obligation.producer.decl;
    const AST::ComplexType &written = *obligation.type->template_or_self();
    const TokenReference at = producer == nullptr
        ? written.declaration->name_token.value()
        : producer->declaration_token.value_or(producer->name_token.value());
    const std::string name = AST::invariant_obligation_name(obligation);

    AST::FunctionDeclNode &law = mint(*obligation.module, name, at);
    law.declared_in = written.declared_in;
    law.ast_namespace = obligation.invariant->ast_namespace;
    law.owed_invariant = obligation.invariant;
    law.invariant_producer = obligation.producer.decl;
    _minted.collect(law);

    return { &law, name };
}
