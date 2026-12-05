//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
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

// A pointer to a complete aggregate splices in the pointee's members; one to an
// incomplete pointee (or to a non-aggregate such as `void`) keeps its deref
// child, so that counting children never forces completion.
TEST_F(PointerTypeTest, PointerTransparency) {
  RecordType *complete = CompleteRecord("Complete");
  PointerType *to_complete = context.CreatePointerType(TypeRef(*complete));
  EXPECT_EQ(to_complete->GetTransparentChildPointee(), complete);
  EXPECT_EQ(to_complete->GetNamedMemberPointee(), complete);

  RecordType *incomplete = context.CreateRecordType(
      context.GetGlobalScope(), "Incomplete", /*byte_size=*/std::nullopt,
      /*is_cpp_class=*/false);
  PointerType *to_incomplete = context.CreatePointerType(TypeRef(*incomplete));
  EXPECT_EQ(to_incomplete->GetTransparentChildPointee(), nullptr);
  // The by-name path is more permissive: resolving a name may complete it.
  EXPECT_EQ(to_incomplete->GetNamedMemberPointee(), incomplete);

  PointerType *void_ptr = context.CreatePointerType(TypeRef(*Void()));
  EXPECT_EQ(void_ptr->GetTransparentChildPointee(), nullptr);
  EXPECT_EQ(void_ptr->GetNamedMemberPointee(), nullptr);
}

// A pointer to a record is a C++ construct (so class formatters fire); a
// pointer to anything else a C one.
TEST_F(PointerTypeTest, PointerMinimumLanguage) {
  EXPECT_EQ(context.CreatePointerType(TypeRef(*Int()))->GetMinimumLanguage(),
            lldb::eLanguageTypeC);
  RecordType *record = CompleteRecord("Rec");
  EXPECT_EQ(context.CreatePointerType(TypeRef(*record))->GetMinimumLanguage(),
            lldb::eLanguageTypeC_plus_plus);
  // Seen through sugar on the pointee.
  TypedefType *alias = context.CreateTypedefType(context.GetGlobalScope(),
                                                 "Rec_t", TypeRef(*record));
  EXPECT_EQ(context.CreatePointerType(TypeRef(*alias))->GetMinimumLanguage(),
            lldb::eLanguageTypeC_plus_plus);
}

// A `void *` is always a possible dynamic type; a pointer to a C struct or a
// scalar never is.
TEST_F(PointerTypeTest, PointerDynamicTypeCandidate) {
  auto complete = [](Type *) {};
  const DynamicTypeCheck kBoth =
      DynamicTypeCheck::CPlusPlus | DynamicTypeCheck::ObjC;
  PointerType *void_ptr = context.CreatePointerType(TypeRef(*Void()));
  EXPECT_EQ(void_ptr->GetDynamicTypeCandidate(DynamicTypeCheck::None, complete),
            Void());
  PointerType *int_ptr = context.CreatePointerType(TypeRef(*Int()));
  EXPECT_EQ(int_ptr->GetDynamicTypeCandidate(kBoth, complete), nullptr);
  RecordType *record = CompleteRecord("CStruct");
  PointerType *record_ptr = context.CreatePointerType(TypeRef(*record));
  EXPECT_EQ(record_ptr->GetDynamicTypeCandidate(kBoth, complete), nullptr);
}

// A pointer's function-pointer-ness is seen through sugar on the pointee.
TEST_F(PointerTypeTest, FunctionPointerThroughSugar) {
  FunctionType *fn =
      context.CreateFunctionType(TypeRef(*Int()), {}, /*is_variadic=*/false);
  TypedefType *alias =
      context.CreateTypedefType(context.GetGlobalScope(), "fn_t", TypeRef(*fn));
  PointerType *ptr = context.CreatePointerType(TypeRef(*alias));
  EXPECT_TRUE(ptr->IsFunctionPointer());
}
