//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Casting.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct ClassTypeTest : public testing::Test {
  GlobalScope global;
};
} // namespace

// A C++ class reports the type class of its tag keyword and, unlike a plain C
// struct, can carry base classes and the C++-only member lists.
TEST_F(ClassTypeTest, ClassDefaults) {
  ClassType record(Identifier(), global, Identifier());
  EXPECT_EQ(record.GetTypeClass(), lldb::eTypeClassStruct);
  EXPECT_EQ(ClassType(Identifier(), global, Identifier(), std::nullopt,
                      /*is_union=*/false, /*is_class_keyword=*/true)
                .GetTypeClass(),
            lldb::eTypeClassClass);
  EXPECT_EQ(ClassType(Identifier(), global, Identifier(), std::nullopt,
                      /*is_union=*/true)
                .GetTypeClass(),
            lldb::eTypeClassUnion);
  EXPECT_TRUE(record.IsAggregate());
  EXPECT_FALSE(record.IsPolymorphic());
  EXPECT_EQ(record.GetNumBaseClasses(), 0u);
  EXPECT_EQ(record.GetBaseClassAtIndex(0), nullptr);
  // A class is still a record, so RTTI sees it as both.
  Type *as_type = &record;
  EXPECT_TRUE(llvm::isa<RecordType>(as_type));
  EXPECT_TRUE(llvm::isa<ClassType>(as_type));
}

// A plain RecordType is not a ClassType: the C++-only storage exists only on
// the latter.
TEST_F(ClassTypeTest, PlainRecordIsNotAClass) {
  RecordType plain(Identifier(), global, Identifier());
  Type *as_type = &plain;
  EXPECT_FALSE(llvm::isa<ClassType>(as_type));
  EXPECT_EQ(plain.GetTypeClass(), lldb::eTypeClassOther);
}
