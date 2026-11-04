//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/ScopedType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"

#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

// A type in the global scope is not qualified.
TEST(ScopedTypeTest, GlobalScope) {
  IdentifierMap ids;
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};
  ScopedType<Type> type(ids.get("vector<int>"), context.GetGlobalScope());
  EXPECT_EQ(type.GetName(), "vector<int>");
  EXPECT_EQ(type.GetUnqualifiedName().GetName(), "vector<int>");
  EXPECT_EQ(&type.GetDeclContext(), &context.GetGlobalScope());
  EXPECT_FALSE(type.IsUnnamed());
}

// An unnamed type (e.g. `enum { A } x;`) has an empty name and is not
// qualified with its scope.
TEST(ScopedTypeTest, Unnamed) {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};
  ScopedType<Type> type(Identifier(), context.GetGlobalScope());
  EXPECT_EQ(type.GetName(), "");
  EXPECT_EQ(type.GetUnqualifiedName().GetName(), "");
  EXPECT_EQ(&type.GetDeclContext(), &context.GetGlobalScope());
}
