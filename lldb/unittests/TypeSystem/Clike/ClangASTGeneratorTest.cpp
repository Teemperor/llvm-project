//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGeneratorTestUtils.h"

#include "Plugins/TypeSystem/Clike/Type.h"

#include "clang/AST/Decl.h"
#include "clang/AST/Type.h"

#include "llvm/Support/Casting.h"

using namespace lldb_private;
using namespace lldb_private::clike;

namespace {
using ClangASTGeneratorTest = ClangASTGeneratorTestUtils;
} // namespace

// Generating a builtin cpp type produces the matching clang builtin QualType.
TEST_F(ClangASTGeneratorTest, GenerateBuiltinInt) {
  ClangASTGenerator generator(ast);
  clang::QualType qt = generator.Generate(GetInt());
  ASSERT_FALSE(qt.isNull());
  EXPECT_EQ(qt, ast.IntTy);
}

// A pointer/reference cpp type generates the matching clang pointer/reference
// type over the recursively-generated pointee.
TEST_F(ClangASTGeneratorTest, GeneratePointerAndReference) {
  ClangASTGenerator generator(ast);
  CompilerType ptr = builder.CreatePointerType(GetInt());
  clang::QualType ptr_qt = generator.Generate(ptr);
  ASSERT_TRUE(ptr_qt->isPointerType());
  EXPECT_EQ(ptr_qt->getPointeeType(), ast.IntTy);

  CompilerType lref =
      builder.CreateReferenceType(GetInt(), /*is_rvalue=*/false);
  clang::QualType lref_qt = generator.Generate(lref);
  EXPECT_TRUE(lref_qt->isLValueReferenceType());

  CompilerType rref = builder.CreateReferenceType(GetInt(), /*is_rvalue=*/true);
  clang::QualType rref_qt = generator.Generate(rref);
  EXPECT_TRUE(rref_qt->isRValueReferenceType());
}

// A cv-qualified cpp type generates a clang QualType carrying the matching
// local qualifiers.
TEST_F(ClangASTGeneratorTest, GenerateCVQualified) {
  ClangASTGenerator generator(ast);
  CompilerType const_int =
      builder.CreateCVQualifiedType(GetInt(), /*is_const=*/true,
                                    /*is_volatile=*/false);
  clang::QualType qt = generator.Generate(const_int);
  EXPECT_TRUE(qt.isConstQualified());
  EXPECT_FALSE(qt.isVolatileQualified());
}

// A bounded array generates a clang ConstantArrayType with the matching
// element count; an unbounded array generates an IncompleteArrayType.
TEST_F(ClangASTGeneratorTest, GenerateArrays) {
  ClangASTGenerator generator(ast);
  CompilerType bounded = builder.CreateArrayType(GetInt(), 4);
  clang::QualType bounded_qt = generator.Generate(bounded);
  auto *cat = llvm::dyn_cast<clang::ConstantArrayType>(bounded_qt.getTypePtr());
  ASSERT_NE(cat, nullptr);
  EXPECT_EQ(cat->getSize(), 4u);

  CompilerType unbounded = builder.CreateArrayType(GetInt(), std::nullopt);
  clang::QualType unbounded_qt = generator.Generate(unbounded);
  EXPECT_TRUE(llvm::isa<clang::IncompleteArrayType>(unbounded_qt.getTypePtr()));
}

// A typedef generates a clang TypedefType wrapping the (recursively
// generated) underlying type, with its own name preserved.
TEST_F(ClangASTGeneratorTest, GenerateTypedef) {
  ClangASTGenerator generator(ast);
  CompilerType alias =
      builder.CreateTypedefType(builder.GetGlobalScope(), "MyInt", GetInt());
  clang::QualType qt = generator.Generate(alias);
  auto *tdt = llvm::dyn_cast<clang::TypedefType>(qt.getTypePtr());
  ASSERT_NE(tdt, nullptr);
  EXPECT_EQ(tdt->getDecl()->getNameAsString(), "MyInt");
  EXPECT_EQ(tdt->getDecl()->getUnderlyingType(), ast.IntTy);
}

// An empty (invalid) CompilerType generates a null QualType rather than
// crashing.
TEST_F(ClangASTGeneratorTest, GenerateInvalidTypeIsNull) {
  ClangASTGenerator generator(ast);
  EXPECT_TRUE(generator.Generate(CompilerType()).isNull());
}
