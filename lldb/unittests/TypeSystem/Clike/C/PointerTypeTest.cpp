//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct PointerTypeTest : public testing::Test {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};

  Type *Int() { return context.GetBuiltinType(BuiltinKind::Int); }
  Type *Void() { return context.GetBuiltinType(BuiltinKind::Void); }
};
} // namespace

// A pointer takes the target's pointer width from the Context that owns it,
// rather than storing a size of its own -- so even `void *` has a size.
TEST_F(PointerTypeTest, PointerSizeComesFromContext) {
  PointerType *ptr = context.CreatePointerType(TypeRef(*Int()));
  EXPECT_EQ(ptr->GetPointeeType(), Int());
  EXPECT_TRUE(ptr->IsPointer());
  EXPECT_FALSE(ptr->IsBlockPointer());
  EXPECT_EQ(ptr->GetByteSize(),
            std::optional<uint64_t>(context.GetPointerSize()));
  EXPECT_EQ(ptr->GetByteSize(), std::optional<uint64_t>(8));
  // Pointer-aligned, i.e. its own size.
  EXPECT_EQ(ptr->GetAlignmentInBits(), std::optional<uint64_t>(64));

  PointerType *void_ptr = context.CreatePointerType(TypeRef(*Void()));
  EXPECT_EQ(void_ptr->GetByteSize(), std::optional<uint64_t>(8));
}

// A pointer on a 32-bit target is 4 bytes: the width really does follow the
// Context's target rather than being hardcoded.
TEST_F(PointerTypeTest, PointerSizeFollowsTarget) {
  Context context32{
      llvm::cantFail(LanguageOpts::Create(llvm::Triple("i386-pc-linux-gnu")))};
  PointerType *ptr = context32.CreatePointerType(
      TypeRef(*context32.GetBuiltinType(BuiltinKind::Int)));
  EXPECT_EQ(ptr->GetByteSize(), std::optional<uint64_t>(4));
  EXPECT_EQ(ptr->GetAlignmentInBits(), std::optional<uint64_t>(32));
}
