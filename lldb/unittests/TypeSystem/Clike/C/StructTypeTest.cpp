//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/StructType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Casting.h"
#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct StructTypeTest : public testing::Test {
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

// A C struct reports the struct type class, distinguishing it from a C++ class.
TEST_F(StructTypeTest, StructTypeClass) {
  RecordType *record = CompleteRecord("MyStruct");
  EXPECT_EQ(record->GetTypeClass(), lldb::eTypeClassStruct);
  EXPECT_TRUE(llvm::isa<StructType>(static_cast<Type *>(record)));
  EXPECT_FALSE(llvm::isa<ClassType>(static_cast<Type *>(record)));
}

// An HFA is a record whose direct fields are all the same floating-point type;
// an HVA the same for vectors. A mix, or any other field kind, disqualifies it.
TEST_F(StructTypeTest, HomogeneousAggregateBase) {
  Type *flt = context.GetBuiltinType(BuiltinKind::Float);
  uint32_t num_fields = 0;

  RecordType *hfa = context.CreateRecordType(context.GetGlobalScope(), "HFA", 8,
                                             /*is_cpp_class=*/false);
  context.AddField(*hfa, context.GetIdentifier("a"), TypeRef(*flt), 0);
  context.AddField(*hfa, context.GetIdentifier("b"), TypeRef(*flt), 4);
  context.SetComplete(*hfa);
  EXPECT_EQ(hfa->GetHomogeneousAggregateBase(num_fields), flt);
  EXPECT_EQ(num_fields, 2u);

  // A mix of a float and an int is not homogeneous.
  RecordType *mixed =
      context.CreateRecordType(context.GetGlobalScope(), "Mixed", 8,
                               /*is_cpp_class=*/false);
  context.AddField(*mixed, context.GetIdentifier("a"), TypeRef(*flt), 0);
  context.AddField(*mixed, context.GetIdentifier("b"), TypeRef(*Int()), 4);
  context.SetComplete(*mixed);
  EXPECT_EQ(mixed->GetHomogeneousAggregateBase(num_fields), nullptr);
  EXPECT_EQ(num_fields, 0u);

  // An empty record has no base type either.
  RecordType *empty = CompleteRecord("Empty");
  EXPECT_EQ(empty->GetHomogeneousAggregateBase(num_fields), nullptr);
  EXPECT_EQ(num_fields, 0u);
}
