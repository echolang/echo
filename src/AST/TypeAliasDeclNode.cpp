#include "AST/TypeAliasDeclNode.h"

#include "AST/ASTClone.h"
#include "AST/ASTTypeParam.h"
#include "AST/TypeNode.h"

const std::string AST::TypeAliasDeclNode::node_description()
{
    return "typealias(" + name() + type_parameter_names(type_parameters) + ") = "
        + (target != nullptr ? target->node_description() : "unresolved");
}

AST::Node *AST::TypeAliasDeclNode::clone(CloneContext &cc) const
{
    TypeAliasDeclNode *c = cc.shallow(this);
    c->target = cc.child(c->target);
    return c;
}
