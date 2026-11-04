//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct FunctionTypeTest : public testing::Test {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};

  Type *Int() { return context.GetBuiltinType(BuiltinKind::Int); }
  Type *Void() { return context.GetBuiltinType(BuiltinKind::Void); }
};
} // namespace

// A function type carries its return type, parameters and variadic-ness, and
// has no size of its own.
TEST_F(FunctionTypeTest, Function) {
  FunctionType *fn =
      context.CreateFunctionType(TypeRef(*Int()), {}, /*is_variadic=*/false);
  EXPECT_TRUE(fn->IsFunction());
  EXPECT_EQ(fn->GetReturnType(), Int());
  EXPECT_FALSE(fn->IsVariadic());
  EXPECT_EQ(fn->GetNumParameters(), 0u);
  EXPECT_FALSE(fn->GetByteSize().has_value());
  EXPECT_EQ(fn->GetTypeClass(), lldb::eTypeClassFunction);

  Type *void_ptr = context.CreatePointerType(TypeRef(*Void()));
  FunctionType *with_params = context.CreateFunctionType(
      TypeRef(*Int()), {TypeRef(*Int()), TypeRef(*void_ptr)},
      /*is_variadic=*/false, /*use_void_for_empty_params=*/false,
      {context.GetIdentifier("x")});
  EXPECT_EQ(with_params->GetNumParameters(), 2u);
  EXPECT_EQ(with_params->GetParameterAtIndex(0), Int());
  EXPECT_EQ(with_params->GetParameterAtIndex(1), void_ptr);
  EXPECT_EQ(with_params->GetParameterAtIndex(2), nullptr);
  // Names not given are empty.
  EXPECT_EQ(with_params->GetParameterNameAtIndex(0), "x");
  EXPECT_EQ(with_params->GetParameterNameAtIndex(1), "");

  FunctionType *variadic =
      context.CreateFunctionType(TypeRef(*Int()), {}, /*is_variadic=*/true);
  EXPECT_TRUE(variadic->IsVariadic());
}
