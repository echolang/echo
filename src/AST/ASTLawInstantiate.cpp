#include "AST/ASTMonomorphizer.h"

#include "AST/ASTLaw.h"
#include "AST/FunctionDeclNode.h"

bool AST::Monomorphizer::instantiate_law_obligations()
{
    if (_law_obligations_minted) {
        return false;
    }

    bool progressed = false;

    for (const LawObligation &owed : law_obligations(_bundle)) {
        if (owed.arguments.empty()) {
            continue;
        }

        FunctionDeclNode *instance = owed.law->instance_for(owed.arguments);

        if (instance == nullptr) {
            instance = instantiate_into(owed.law, owed.arguments, owed.module);
            progressed |= instance != nullptr;
        }

        if (instance != nullptr && owed.proof != nullptr && instance->proof_decl == nullptr) {
            instance->proof_decl = owed.proof;
            owed.proof->proven_law = instance;
        }
    }

    _law_obligations_minted = !progressed;

    return progressed;
}
