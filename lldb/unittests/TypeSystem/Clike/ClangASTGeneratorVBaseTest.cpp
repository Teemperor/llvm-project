//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGeneratorTestUtils.h"

#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Casting.h"

using namespace lldb_private;
using namespace lldb_private::clike;

namespace {
using ClangASTGeneratorVBaseTest = ClangASTGeneratorTestUtils;

ClassType *AsClass(const CompilerType &ct) {
  return llvm::cast<ClassType>(
      static_cast<clike::Type *>(ct.GetOpaqueQualType()));
}
} // namespace

// When DWARF lacks a virtual base's offset-offset expression (dsymutil strips
// it), ComputeVBaseOffsetOffset recomputes it from a Clang vtable layout.
// Check that it is plausible (positive, word-aligned) for a virtual base.
TEST_F(ClangASTGeneratorVBaseTest, ComputeVBaseOffsetOffset) {
  // struct A { int a; };  -- the (polymorphic, because it is a virtual base)
  // shared base.
  CompilerType a = builder.CreateRecordType(builder.GetGlobalScope(), "A", 8,
                                            /*is_cpp_class=*/true);
  ClassType *a_cls = AsClass(a);
  builder.AddField(*a_cls, builder.GetIdentifier("a"),
                   static_cast<clike::Type *>(GetInt().GetOpaqueQualType()), 0);
  builder.SetRecordPolymorphic(*a_cls);
  builder.SetRecordComplete(*a_cls);

  // struct B : virtual A { int b; };
  CompilerType b = builder.CreateRecordType(builder.GetGlobalScope(), "B", 24,
                                            /*is_cpp_class=*/true);
  ClassType *b_cls = AsClass(b);
  builder.AddBaseClass(*b_cls,
                       static_cast<clike::Type *>(a.GetOpaqueQualType()),
                       /*byte_offset=*/0, /*is_virtual=*/true);
  builder.AddField(*b_cls, builder.GetIdentifier("b"),
                   static_cast<clike::Type *>(GetInt().GetOpaqueQualType()), 8);
  builder.SetRecordPolymorphic(*b_cls);
  builder.SetRecordComplete(*b_cls);

  std::optional<uint64_t> ooo =
      ClangASTGenerator::ComputeVBaseOffsetOffset(*ts, ts->GetTriple(), b, a);
  ASSERT_TRUE(ooo.has_value());
  // It is a positive, pointer-word-aligned byte value (subtracted from the
  // vtable pointer by ReadVirtualBaseOffset).
  EXPECT_GT(*ooo, 0u);
  EXPECT_EQ(*ooo % 8, 0u);
}

// A non-virtual base has a constant offset and no vtable-relative
// offset-offset, so ComputeVBaseOffsetOffset must not invent one (querying it
// is meaningless).
TEST_F(ClangASTGeneratorVBaseTest, NonVirtualBaseHasNoOffsetOffset) {
  CompilerType a = builder.CreateRecordType(builder.GetGlobalScope(), "A2", 4,
                                            /*is_cpp_class=*/true);
  ClassType *a_cls = AsClass(a);
  builder.AddField(*a_cls, builder.GetIdentifier("a"),
                   static_cast<clike::Type *>(GetInt().GetOpaqueQualType()), 0);
  builder.SetRecordComplete(*a_cls);

  CompilerType b = builder.CreateRecordType(builder.GetGlobalScope(), "B2", 8,
                                            /*is_cpp_class=*/true);
  ClassType *b_cls = AsClass(b);
  builder.AddBaseClass(*b_cls,
                       static_cast<clike::Type *>(a.GetOpaqueQualType()),
                       /*byte_offset=*/0, /*is_virtual=*/false);
  builder.AddField(*b_cls, builder.GetIdentifier("b"),
                   static_cast<clike::Type *>(GetInt().GetOpaqueQualType()), 4);
  builder.SetRecordComplete(*b_cls);

  // B2 is not polymorphic and A2 is not a virtual base, so there is no vtable
  // slot for it.
  std::optional<uint64_t> ooo =
      ClangASTGenerator::ComputeVBaseOffsetOffset(*ts, ts->GetTriple(), b, a);
  EXPECT_FALSE(ooo.has_value());
}
