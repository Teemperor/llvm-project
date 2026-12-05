//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGeneratorTestUtils.h"

#include "Plugins/TypeSystem/Clike/Type.h"

#include "clang/AST/Type.h"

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

// An empty (invalid) CompilerType generates a null QualType rather than
// crashing.
TEST_F(ClangASTGeneratorTest, GenerateInvalidTypeIsNull) {
  ClangASTGenerator generator(ast);
  EXPECT_TRUE(generator.Generate(CompilerType()).isNull());
}
