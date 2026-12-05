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
  IdentifierMap ids;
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
  EXPECT_FALSE(record.IsTemplateInstantiation());
  EXPECT_EQ(record.GetNumBaseClasses(), 0u);
  EXPECT_EQ(record.GetBaseClassAtIndex(0), nullptr);
  EXPECT_EQ(record.GetNumTemplateArguments(), 0u);
  EXPECT_EQ(record.GetTemplateArgumentAtIndex(0), nullptr);
  EXPECT_EQ(record.GetNumMemberFunctions(), 0u);
  EXPECT_EQ(record.GetMemberFunctionAtIndex(0), nullptr);
  EXPECT_EQ(record.GetNumStaticDataMembers(), 0u);
  EXPECT_EQ(record.GetStaticDataMemberAtIndex(0), nullptr);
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

// A static data member occupies no storage in the object: it either has a
// mangled name to resolve an address through, or a compile-time constant.
TEST_F(ClassTypeTest, StaticDataMember) {
  RecordType int_type(Identifier(), global, Identifier());
  StaticDataMember with_storage{ids.get("s"), TypeRef(int_type),
                                ids.get("_ZN3Foo1sE"), std::nullopt};
  EXPECT_FALSE(with_storage.HasConstValue());
  EXPECT_EQ(with_storage.mangled_name.GetName(), "_ZN3Foo1sE");

  StaticDataMember constant{ids.get("k"), TypeRef(int_type), Identifier(),
                            /*const_value=*/42};
  EXPECT_TRUE(constant.HasConstValue());
  EXPECT_EQ(constant.const_value, std::optional<uint64_t>(42));
  // A constant-only member has no storage, hence no mangled name.
  EXPECT_TRUE(constant.mangled_name.GetName().empty());
}

// A template argument is a type argument, an integral value, or a
// template-template argument that names a template and has no type at all.
TEST_F(ClassTypeTest, TemplateArgument) {
  RecordType int_type(Identifier(), global, Identifier());

  TemplateArgument type_arg;
  type_arg.kind = lldb::eTemplateArgumentKindType;
  type_arg.type = TypeRef(int_type);
  ASSERT_TRUE(type_arg.type.has_value());
  EXPECT_EQ(&type_arg.type->Get(), &int_type);
  EXPECT_FALSE(type_arg.is_default);

  TemplateArgument integral;
  integral.kind = lldb::eTemplateArgumentKindIntegral;
  integral.type = TypeRef(int_type);
  integral.integral_value = 7;
  EXPECT_EQ(integral.integral_value, 7u);

  // The one genuinely optional reference in the model.
  TemplateArgument tmpl_arg;
  tmpl_arg.kind = lldb::eTemplateArgumentKindTemplate;
  tmpl_arg.name = ids.get("T1");
  EXPECT_FALSE(tmpl_arg.type.has_value());
  EXPECT_EQ(tmpl_arg.name.GetName(), "T1");

  // A defaulted argument is flagged so it can be hidden from a display name.
  TemplateArgument defaulted;
  defaulted.kind = lldb::eTemplateArgumentKindType;
  defaulted.type = TypeRef(int_type);
  defaulted.is_default = true;
  EXPECT_TRUE(defaulted.is_default);
  EXPECT_EQ(TemplateArgument().kind, lldb::eTemplateArgumentKindNull);
}

// A member function defaults to a plain non-static, non-virtual, unqualified
// method; only its type is required.
TEST_F(ClassTypeTest, MemberFunctionDefaults) {
  RecordType fn_type(Identifier(), global, Identifier());
  MemberFunction method{TypeRef(fn_type)};
  EXPECT_EQ(&method.type.Get(), &fn_type);
  EXPECT_FALSE(method.is_static);
  EXPECT_FALSE(method.is_const);
  EXPECT_FALSE(method.is_volatile);
  EXPECT_FALSE(method.is_virtual);
  EXPECT_EQ(method.ref_qualifier, RefQualifier::None);
  EXPECT_EQ(method.kind, MemberFunctionKind::Method);

  // The overloadable ref-qualifier and the special-member kind round-trip
  // through the packed bit-fields.
  method.ref_qualifier = RefQualifier::RValue;
  method.kind = MemberFunctionKind::Destructor;
  method.is_virtual = true;
  EXPECT_EQ(method.ref_qualifier, RefQualifier::RValue);
  EXPECT_EQ(method.kind, MemberFunctionKind::Destructor);
  EXPECT_TRUE(method.is_virtual);
}
