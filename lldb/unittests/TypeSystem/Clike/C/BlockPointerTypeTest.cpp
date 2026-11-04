//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/BlockPointerType.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Casting.h"
#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct BlockPointerTypeTest : public testing::Test {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};

  Type *Int() { return context.GetBuiltinType(BuiltinKind::Int); }
};
} // namespace

// A pointer to a function is a function pointer; a block pointer never is, even
// though it also points at a function type.
TEST_F(BlockPointerTypeTest, FunctionPointer) {
  FunctionType *fn =
      context.CreateFunctionType(TypeRef(*Int()), {}, /*is_variadic=*/false);
  PointerType *fn_ptr = context.CreatePointerType(TypeRef(*fn));
  EXPECT_TRUE(fn_ptr->IsFunctionPointer());

  PointerType *int_ptr = context.CreatePointerType(TypeRef(*Int()));
  EXPECT_FALSE(int_ptr->IsFunctionPointer());

  BlockPointerType *block = context.CreateBlockPointerType(TypeRef(*fn));
  EXPECT_FALSE(block->IsFunctionPointer());
  EXPECT_TRUE(block->IsBlockPointer());
  EXPECT_TRUE(block->IsPointer());
  EXPECT_TRUE(llvm::isa<PointerType>(static_cast<Type *>(block)));
}
