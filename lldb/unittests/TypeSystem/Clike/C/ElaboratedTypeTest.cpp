//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/ElaboratedType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct ElaboratedTypeTest : public testing::Test {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};

  Type *Int() { return context.GetBuiltinType(BuiltinKind::Int); }
};
} // namespace

// Elaborated sugar is peeled by StripElaborated, which stops at a typedef.
TEST_F(ElaboratedTypeTest, Elaborated) {
  TypedefType *alias = context.CreateTypedefType(context.GetGlobalScope(),
                                                 "my_int", TypeRef(*Int()));
  ElaboratedType *el =
      context.CreateElaboratedType("::my_int", TypeRef(*alias));
  ElaboratedType *el_el =
      context.CreateElaboratedType("::my_int", TypeRef(*el));
  EXPECT_EQ(el->GetSpelling().GetName(), "::my_int");
  EXPECT_EQ(el_el->StripElaborated(), alias);
  EXPECT_EQ(alias->StripElaborated(), alias);
  // An elaborated type isn't itself a typedef.
  EXPECT_EQ(el->GetTypedefedType(), nullptr);
}
