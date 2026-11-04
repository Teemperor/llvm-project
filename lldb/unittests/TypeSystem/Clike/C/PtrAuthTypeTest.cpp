//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/PtrAuthType.h"
#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct PtrAuthTypeTest : public testing::Test {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};

  Type *Int() { return context.GetBuiltinType(BuiltinKind::Int); }
};
} // namespace

// A `__ptrauth` qualifier is reported through any sugar wrapped around it, but
// not through a pointer (it qualifies the pointer, not its pointee).
TEST_F(PtrAuthTypeTest, PtrAuth) {
  PointerType *ptr = context.CreatePointerType(TypeRef(*Int()));
  PtrAuthType *signed_ptr = context.CreatePtrAuthType(
      TypeRef(*ptr), /*key=*/2, /*addr_discriminated=*/true,
      /*extra_discriminator=*/42);
  EXPECT_EQ(signed_ptr->GetKey(), 2u);
  EXPECT_TRUE(signed_ptr->IsAddressDiscriminated());
  EXPECT_EQ(signed_ptr->GetExtraDiscriminator(), 42u);

  TypedefType *alias = context.CreateTypedefType(context.GetGlobalScope(), "sp",
                                                 TypeRef(*signed_ptr));
  std::optional<PtrAuthQualifier> q = alias->GetPtrAuthQualifier();
  ASSERT_TRUE(q.has_value());
  EXPECT_EQ(q->GetKey(), 2u);
  EXPECT_TRUE(q->IsAddressDiscriminated());
  EXPECT_EQ(q->GetExtraDiscriminator(), 42u);

  EXPECT_FALSE(ptr->GetPtrAuthQualifier().has_value());
  PointerType *to_signed = context.CreatePointerType(TypeRef(*signed_ptr));
  EXPECT_FALSE(to_signed->GetPtrAuthQualifier().has_value());
}
