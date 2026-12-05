//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Cpp/MemberPointerType.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct MemberPointerTypeTest : public testing::Test {
  IdentifierMap ids;
  GlobalScope global;
};

struct MemberPointerTypeContextTest : public testing::Test {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};

  Type *Int() { return context.GetBuiltinType(BuiltinKind::Int); }

  /// A complete record, since several queries below (pointer transparency)
  /// deliberately only apply to complete aggregates.
  RecordType *CompleteRecord(llvm::StringRef name) {
    RecordType *record =
        context.CreateRecordType(context.GetGlobalScope(), name,
                                 /*byte_size=*/8, /*is_cpp_class=*/false);
    context.SetComplete(*record);
    return record;
  }
};
} // namespace

// A pointer-to-member is an opaque scalar: it has no children and is not
// transparent, unlike a pointer or a reference.
TEST_F(MemberPointerTypeTest, MemberPointer) {
  RecordType containing(ids.get("Containing"), global);
  RecordType member_type(ids.get("MemberType"), global);
  MemberPointerType mem_ptr{TypeRef(member_type), TypeRef(containing),
                            /*byte_size=*/std::nullopt};

  EXPECT_EQ(mem_ptr.GetMemberType(), &member_type);
  EXPECT_EQ(mem_ptr.GetContainingType(), &containing);
  // A pointer-to-member can't be dereferenced on its own, so it has no
  // pointee as far as the Type interface is concerned.
  EXPECT_EQ(mem_ptr.GetPointeeType(), nullptr);
  EXPECT_FALSE(mem_ptr.IsPointer());
  // A record-typed member is a data member.
  EXPECT_TRUE(mem_ptr.IsMemberDataPointer());
  EXPECT_FALSE(mem_ptr.IsMemberFunctionPointer());
  EXPECT_EQ(mem_ptr.GetTypeClass(), lldb::eTypeClassMemberPointer);
  EXPECT_EQ(mem_ptr.GetEncoding(), lldb::eEncodingUint);
  EXPECT_EQ(mem_ptr.GetFormat(), lldb::eFormatHex);
  EXPECT_EQ(mem_ptr.GetTypeInfo(),
            uint32_t(lldb::eTypeIsPointer | lldb::eTypeIsMember |
                     lldb::eTypeHasValue));
  EXPECT_EQ(mem_ptr.GetTransparentChildPointee(), nullptr);
  EXPECT_EQ(mem_ptr.GetNamedMemberPointee(), nullptr);
}

// The member-pointer width is ABI-defined and supplied by the DWARF parser
// rather than derived, so it round-trips through the compact storage.
TEST_F(MemberPointerTypeTest, MemberPointerByteSize) {
  RecordType containing(ids.get("Containing"), global);
  RecordType member_type(ids.get("MemberType"), global);
  MemberPointerType unsized{TypeRef(member_type), TypeRef(containing),
                            std::nullopt};
  EXPECT_FALSE(unsized.GetByteSize().has_value());

  // Itanium: sizeof(ptrdiff_t) for a data member...
  MemberPointerType to_data{TypeRef(member_type), TypeRef(containing), 8};
  EXPECT_EQ(to_data.GetByteSize(), std::optional<uint64_t>(8));
  // ...two pointers for a member function.
  MemberPointerType to_fn{TypeRef(member_type), TypeRef(containing), 16};
  EXPECT_EQ(to_fn.GetByteSize(), std::optional<uint64_t>(16));
}

// A pointer-to-member-function is told apart from a pointer-to-data-member by
// what it points at (testing it needs a FunctionType, hence lands here).
TEST_F(MemberPointerTypeContextTest, MemberPointerFunctionVsData) {
  RecordType *containing = CompleteRecord("C");
  FunctionType *fn =
      context.CreateFunctionType(TypeRef(*Int()), {}, /*is_variadic=*/false);

  MemberPointerType *to_fn =
      context.CreateMemberPointerType(TypeRef(*fn), TypeRef(*containing));
  EXPECT_TRUE(to_fn->IsMemberFunctionPointer());
  EXPECT_FALSE(to_fn->IsMemberDataPointer());
  // Itanium: two pointers wide, but only pointer-aligned.
  EXPECT_EQ(to_fn->GetByteSize(), std::optional<uint64_t>(16));
  EXPECT_EQ(to_fn->GetAlignmentInBits(), std::optional<uint64_t>(64));

  MemberPointerType *to_data =
      context.CreateMemberPointerType(TypeRef(*Int()), TypeRef(*containing));
  EXPECT_FALSE(to_data->IsMemberFunctionPointer());
  EXPECT_TRUE(to_data->IsMemberDataPointer());
  EXPECT_EQ(to_data->GetByteSize(), std::optional<uint64_t>(8));
  EXPECT_EQ(to_data->GetAlignmentInBits(), std::optional<uint64_t>(64));

  // Seen through sugar on the pointee, too.
  TypedefType *alias =
      context.CreateTypedefType(context.GetGlobalScope(), "fn_t", TypeRef(*fn));
  MemberPointerType *to_alias =
      context.CreateMemberPointerType(TypeRef(*alias), TypeRef(*containing));
  EXPECT_TRUE(to_alias->IsMemberFunctionPointer());
}
