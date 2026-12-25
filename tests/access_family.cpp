#include <catch2/catch_test_macros.hpp>

#include <AST/ASTAccessFamily.h>
#include <AST/ASTValueType.h>
#include <Compiler/LLVM/Codegen/TbaaTree.h>

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>

#include <vector>

namespace
{
    // LLVM's own rule over scalar tags: two accesses alias where one's node is above the other's
    bool is_above(const llvm::MDNode *upper, const llvm::MDNode *node)
    {
        while (node != nullptr) {
            if (node == upper) {
                return true;
            }

            node = node->getNumOperands() > 1 ? llvm::dyn_cast<llvm::MDNode>(node->getOperand(1)) : nullptr;
        }

        return false;
    }

    bool tags_alias(const llvm::MDNode *a, const llvm::MDNode *b)
    {
        const auto *first = llvm::cast<llvm::MDNode>(a->getOperand(0));
        const auto *second = llvm::cast<llvm::MDNode>(b->getOperand(0));

        return is_above(first, second) || is_above(second, first);
    }

    const std::vector<AST::ValueType> k_scalars = {
        AST::ValueType(AST::ValueTypePrimitive::t_bool),
        AST::ValueType(AST::ValueTypePrimitive::t_uint8),
        AST::ValueType(AST::ValueTypePrimitive::t_int16),
        AST::ValueType(AST::ValueTypePrimitive::t_int32),
        AST::ValueType(AST::ValueTypePrimitive::t_uint32),
        AST::ValueType(AST::ValueTypePrimitive::t_int64),
        AST::ValueType(AST::ValueTypePrimitive::t_usize),
        AST::ValueType(AST::ValueTypePrimitive::t_float32),
        AST::ValueType(AST::ValueTypePrimitive::t_float64),
        AST::ValueType::make_pointer(AST::ValueType(AST::ValueTypePrimitive::t_int32), false),
    };
}

TEST_CASE("the tbaa tree separates no two accesses the language lets meet", "[tbaa]")
{
    llvm::LLVMContext context;
    Compiler::LLVM::TbaaTree tree(context);

    for (const AST::ValueType &a : k_scalars) {
        for (const AST::ValueType &b : k_scalars) {
            for (const AST::AccessStorage a_storage : { AST::AccessStorage::t_fixed, AST::AccessStorage::t_reused }) {
                for (const AST::AccessStorage b_storage : { AST::AccessStorage::t_fixed, AST::AccessStorage::t_reused }) {
                    INFO(a.get_type_desciption() << " and " << b.get_type_desciption());

                    const bool may = AST::accesses_may_alias(
                        AST::access_family_of(a),
                        a_storage,
                        AST::access_family_of(b),
                        b_storage
                    );

                    if (may) {
                        REQUIRE(tags_alias(tree.scalar_tag(a, a_storage), tree.scalar_tag(b, b_storage)));
                    }
                }
            }
        }
    }
}

TEST_CASE("an element is told apart from the header it was reached through", "[tbaa]")
{
    llvm::LLVMContext context;
    Compiler::LLVM::TbaaTree tree(context);

    const llvm::MDNode *length = tree.scalar_tag(
        AST::ValueType(AST::ValueTypePrimitive::t_usize),
        AST::AccessStorage::t_reused
    );
    const llvm::MDNode *data = tree.scalar_tag(
        AST::ValueType::make_pointer(AST::ValueType(AST::ValueTypePrimitive::t_int32), false),
        AST::AccessStorage::t_reused
    );

    for (const AST::ValueTypePrimitive element : {
        AST::ValueTypePrimitive::t_int16,
        AST::ValueTypePrimitive::t_int32,
        AST::ValueTypePrimitive::t_float32,
        AST::ValueTypePrimitive::t_float64,
    }) {
        const llvm::MDNode *stored = tree.scalar_tag(AST::ValueType(element), AST::AccessStorage::t_fixed);

        REQUIRE_FALSE(tags_alias(stored, length));
        REQUIRE_FALSE(tags_alias(stored, data));
    }

    const llvm::MDNode *size = tree.scalar_tag(
        AST::ValueType(AST::ValueTypePrimitive::t_usize),
        AST::AccessStorage::t_fixed
    );

    REQUIRE(tags_alias(size, length));
    REQUIRE_FALSE(tags_alias(size, data));
}

TEST_CASE("a type with no family is not tagged", "[tbaa]")
{
    llvm::LLVMContext context;
    Compiler::LLVM::TbaaTree tree(context);

    REQUIRE(tree.scalar_tag(AST::ValueType::make_unknown(), AST::AccessStorage::t_fixed) == nullptr);
    REQUIRE(tree.scalar_tag(AST::ValueType(AST::ValueTypePrimitive::t_void), AST::AccessStorage::t_reused) == nullptr);
}
