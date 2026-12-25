#include "Compiler/LLVM/Codegen/TbaaTree.h"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>

#include <string>
#include <vector>

namespace Compiler::LLVM
{

namespace
{
    // the families from the top of the spine down. a size's own family is last but the addresses
    std::vector<AST::AccessFamily> spine_order()
    {
        const AST::AccessFamily size =
            AST::access_family_of(AST::ValueType(AST::ValueTypePrimitive::t_usize));

        std::vector<AST::AccessFamily> order;

        for (const AST::AccessFamily family : {
            AST::AccessFamily::t_integer16,
            AST::AccessFamily::t_integer32,
            AST::AccessFamily::t_float32,
            AST::AccessFamily::t_float64,
            AST::AccessFamily::t_integer64,
        }) {
            if (family != size) {
                order.push_back(family);
            }
        }

        order.push_back(size);
        order.push_back(AST::AccessFamily::t_address);

        return order;
    }
}

TbaaTree::TbaaTree(llvm::LLVMContext &context)
{
    llvm::MDBuilder builder(context);

    // an access tag is a (base, access, offset) triple. LLVM drops a bare scalar node in silence
    const auto tag_of = [&](llvm::MDNode *scalar) {
        return builder.createTBAAStructTagNode(scalar, scalar, 0);
    };

    llvm::MDNode *above = builder.createTBAANode("byte", builder.createTBAARoot("Echo TBAA"));

    // reading an object's bytes is a thing the language spells, so `byte` is above everything
    _tags[{ AST::AccessFamily::t_byte, AST::AccessStorage::t_reused }] = tag_of(above);
    _tags[{ AST::AccessFamily::t_byte, AST::AccessStorage::t_fixed }] = tag_of(above);

    for (const AST::AccessFamily family : spine_order()) {
        const std::string name = AST::access_family_name(family);

        above = builder.createTBAANode(name, above);

        _tags[{ family, AST::AccessStorage::t_reused }] = tag_of(above);
        _tags[{ family, AST::AccessStorage::t_fixed }] = tag_of(builder.createTBAANode("fixed " + name, above));
    }
}

llvm::MDNode *TbaaTree::scalar_tag(const AST::ValueType &type, AST::AccessStorage storage)
{
    const auto found = _tags.find({ AST::access_family_of(type), storage });

    return found != _tags.end() ? found->second : nullptr;
}

};
