//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/ComplexType.h"
#include "Plugins/TypeSystem/Clike/C/EnumType.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct ComplexTypeTest : public testing::Test {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};

  Type *Int() { return context.GetBuiltinType(BuiltinKind::Int); }
};
} // namespace

// A `_Complex T` is two contiguous components, so twice the element size.
TEST_F(ComplexTypeTest, Complex) {
  Type *dbl = context.GetBuiltinType(BuiltinKind::Double);
  ComplexType *cplx = context.CreateComplexType(TypeRef(*dbl));
  EXPECT_EQ(cplx->GetElementType(), dbl);
  ASSERT_TRUE(dbl->GetByteSize().has_value());
  EXPECT_EQ(cplx->GetByteSize(),
            std::optional<uint64_t>(*dbl->GetByteSize() * 2));
  EXPECT_EQ(cplx->GetTypeClass(), lldb::eTypeClassComplexFloat);
}

// Enumerations, complex types and sugar are aligned like the type they are
// made of.
TEST_F(ComplexTypeTest, DerivedAlignment) {
  Type *ld = context.GetBuiltinType(BuiltinKind::LongDouble);
  EnumType *e =
      context.CreateEnumType(context.GetGlobalScope(), "E", /*byte_size=*/16,
                             TypeRef(*ld), /*is_scoped=*/false);
  EXPECT_EQ(e->GetAlignmentInBits(), 128u);
  EXPECT_EQ(context.CreateComplexType(TypeRef(*ld))->GetAlignmentInBits(),
            128u);
  EXPECT_EQ(
      context.CreateTypedefType(context.GetGlobalScope(), "ld_t", TypeRef(*ld))
          ->GetAlignmentInBits(),
      128u);
  EXPECT_EQ(context
                .CreateCVQualifiedType(TypeRef(*ld), /*is_const=*/true,
                                       /*is_volatile=*/false)
                ->GetAlignmentInBits(),
            128u);
  FunctionType *fn =
      context.CreateFunctionType(TypeRef(*Int()), {}, /*is_variadic=*/false);
  EXPECT_FALSE(fn->GetAlignmentInBits().has_value());
}
