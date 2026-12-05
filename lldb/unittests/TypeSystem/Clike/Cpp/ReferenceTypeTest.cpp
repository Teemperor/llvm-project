//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Cpp/ReferenceType.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct ReferenceTypeTest : public testing::Test {
  IdentifierMap ids;
  GlobalScope global;
};
} // namespace

// An lvalue reference reports the reference type class and its referent; the
// rvalue-ness is a separate flag rather than a distinct kind.
TEST_F(ReferenceTypeTest, Reference) {
  RecordType referent(ids.get("Referent"), global);
  ReferenceType ref{TypeRef(referent), /*is_rvalue=*/false,
                    /*byte_size=*/std::nullopt};

  EXPECT_EQ(ref.GetPointeeType(), &referent);
  EXPECT_FALSE(ref.IsRValueReference());
  // The same, answered through the kind-agnostic Type interface.
  Type *as_type = &ref;
  EXPECT_TRUE(as_type->IsReference());
  EXPECT_FALSE(as_type->IsRValueReference());
  EXPECT_FALSE(as_type->IsPointer());
  EXPECT_EQ(as_type->GetPointeeType(), &referent);
  EXPECT_EQ(ref.GetTypeClass(), lldb::eTypeClassReference);
  EXPECT_EQ(ref.GetEncoding(), lldb::eEncodingUint);
  EXPECT_EQ(ref.GetFormat(), lldb::eFormatHex);
  EXPECT_EQ(ref.GetTypeInfo(),
            uint32_t(lldb::eTypeHasChildren | lldb::eTypeIsReference |
                     lldb::eTypeHasValue));
  // A reference is not an aggregate itself, even when its referent is one.
  EXPECT_FALSE(ref.IsAggregate());

  ReferenceType rvalue_ref{TypeRef(referent), /*is_rvalue=*/true,
                           /*byte_size=*/std::nullopt};
  EXPECT_TRUE(rvalue_ref.IsRValueReference());
  EXPECT_TRUE(rvalue_ref.IsRValueReference());
}

// A reference stores the target's pointer width, and reports "unknown" until
// one is set (its compact storage uses 0 as the unset sentinel).
TEST_F(ReferenceTypeTest, ReferenceByteSizeAndAlignment) {
  RecordType referent(ids.get("Referent"), global);
  ReferenceType unsized{TypeRef(referent), /*is_rvalue=*/false, std::nullopt};
  EXPECT_FALSE(unsized.GetByteSize().has_value());
  EXPECT_FALSE(unsized.GetAlignmentInBits().has_value());

  ReferenceType ref64{TypeRef(referent), /*is_rvalue=*/false, 8};
  EXPECT_EQ(ref64.GetByteSize(), std::optional<uint64_t>(8));
  // Pointer-aligned: the alignment is its own size, not the
  // largest-power-of-two-dividing-the-size heuristic Type applies.
  EXPECT_EQ(ref64.GetAlignmentInBits(), std::optional<uint64_t>(64));

  ReferenceType ref32{TypeRef(referent), /*is_rvalue=*/false, 4};
  EXPECT_EQ(ref32.GetAlignmentInBits(), std::optional<uint64_t>(32));
}

// A reference to an incomplete aggregate keeps its single deref child (no
// splicing), and looking a name up through it does not require completeness.
TEST_F(ReferenceTypeTest, ReferenceTransparencyRequiresCompleteness) {
  RecordType incomplete(ids.get("Incomplete"), global);
  ASSERT_FALSE(incomplete.IsComplete());
  ReferenceType ref{TypeRef(incomplete), /*is_rvalue=*/false, std::nullopt};

  EXPECT_EQ(ref.GetTransparentChildPointee(), nullptr);
  // The by-name counterpart is deliberately more permissive.
  EXPECT_EQ(ref.GetNamedMemberPointee(), &incomplete);

  // A non-aggregate referent qualifies for neither.
  Type scalar;
  ReferenceType scalar_ref{TypeRef(scalar), /*is_rvalue=*/false, std::nullopt};
  EXPECT_EQ(scalar_ref.GetTransparentChildPointee(), nullptr);
  EXPECT_EQ(scalar_ref.GetNamedMemberPointee(), nullptr);
}
