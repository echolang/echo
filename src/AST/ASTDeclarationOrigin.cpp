#include "AST/ASTDeclarationOrigin.h"

#include "AST/ASTContext.h"
#include "AST/ASTFile.h"

AST::DeclarationOrigin AST::origin_at(const AST::Context &context)
{
    return AST::DeclarationOrigin { &context.module, context.file.file };
}

AST::DeclarationOrigin AST::origin_of(const TokenReference &token)
{
    const File *file = token.file();
    return AST::DeclarationOrigin { file != nullptr ? file->module : nullptr, file };
}
