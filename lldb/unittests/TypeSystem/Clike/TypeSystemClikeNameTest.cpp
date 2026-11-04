//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "llvm/Support/Casting.h"
#include "llvm/Support/Error.h"

#include "gtest/gtest.h"

using namespace lldb_private;
using namespace lldb_private::clike;

namespace {
struct TypeSystemClikeNameTest : public testing::Test {
  std::shared_ptr<TypeSystemClike> ts = std::make_shared<TypeSystemClike>(
      "test", llvm::cantFail(clike::LanguageOpts::Create(
                  llvm::Triple("x86_64-pc-linux-gnu"))));
  Builder builder{*ts};

  CompilerType GetInt() {
    return builder.GetBuiltinType("int", 4, lldb::eEncodingSint,
                                  lldb::eFormatDecimal);
  }
};
} // namespace

// A plain builtin's type name is just its spelling.
TEST_F(TypeSystemClikeNameTest, BuiltinName) {
  EXPECT_EQ(GetInt().GetTypeName().GetStringRef(), "int");
}

// A pointer has no name of its own; it's built from the pointee's name plus
// the sigil, mirroring C declarator syntax.
TEST_F(TypeSystemClikeNameTest, PointerNames) {
  CompilerType ptr = builder.CreatePointerType(GetInt());
  EXPECT_EQ(ptr.GetTypeName().GetStringRef(), "int *");

  CompilerType ptr_ptr = builder.CreatePointerType(ptr);
  // No space between two pointer sigils.
  EXPECT_EQ(ptr_ptr.GetTypeName().GetStringRef(), "int **");
}

// An array's name is "<element>[<count>]"; an array of unknown bound omits
// the count.
TEST_F(TypeSystemClikeNameTest, ArrayNames) {
  CompilerType bounded = builder.CreateArrayType(GetInt(), 4);
  EXPECT_EQ(bounded.GetTypeName().GetStringRef(), "int[4]");

  CompilerType unbounded = builder.CreateArrayType(GetInt(), std::nullopt);
  EXPECT_EQ(unbounded.GetTypeName().GetStringRef(), "int[]");
}

// Vector registers ask for a builtin with eEncodingVector and get a vector of
// bytes, like TypeSystemClang hands out.
TEST_F(TypeSystemClikeNameTest, VectorEncoding) {
  CompilerType vec =
      ts->GetBuiltinTypeForEncodingAndBitSize(lldb::eEncodingVector, 64);
  EXPECT_TRUE(vec.IsVectorType(nullptr, nullptr));
  EXPECT_EQ(vec.GetTypeName().GetStringRef(),
            "unsigned char __attribute__((ext_vector_type(8)))");
  EXPECT_FALSE(
      ts->GetBuiltinTypeForEncodingAndBitSize(lldb::eEncodingVector, 12));
}

// A cv-qualified builtin spells its qualifiers as a prefix; a cv-qualified
// record/enum/typedef drops them (their name comes from the decl, matching
// TypeSystemClang).
TEST_F(TypeSystemClikeNameTest, CVQualifiedNames) {
  CompilerType const_int =
      builder.CreateCVQualifiedType(GetInt(), /*is_const=*/true,
                                    /*is_volatile=*/false);
  EXPECT_EQ(const_int.GetTypeName().GetStringRef(), "const int");

  CompilerType volatile_int =
      builder.CreateCVQualifiedType(GetInt(), false, true);
  EXPECT_EQ(volatile_int.GetTypeName().GetStringRef(), "volatile int");

  CompilerType record =
      builder.CreateRecordType(builder.GetGlobalScope(), "Foo", 4);
  CompilerType const_record =
      builder.CreateCVQualifiedType(record, true, false);
  EXPECT_EQ(const_record.GetTypeName().GetStringRef(), "Foo");
}

// A named leaf type (record, typedef) reports its stored spelling verbatim.
TEST_F(TypeSystemClikeNameTest, NamedLeafTypes) {
  CompilerType record =
      builder.CreateRecordType(builder.GetGlobalScope(), "MyStruct", 4);
  EXPECT_EQ(record.GetTypeName().GetStringRef(), "MyStruct");

  CompilerType alias =
      builder.CreateTypedefType(builder.GetGlobalScope(), "MyAlias", GetInt());
  EXPECT_EQ(alias.GetTypeName().GetStringRef(), "MyAlias");
}

// An unnamed struct/class/union prints as "(unnamed struct)" etc, matching
// clang's anonymous-tag spelling.
TEST_F(TypeSystemClikeNameTest, UnnamedRecordName) {
  CompilerType anon_struct =
      builder.CreateRecordType(builder.GetGlobalScope(), "", 4);
  EXPECT_EQ(anon_struct.GetTypeName().GetStringRef(), "(unnamed struct)");

  CompilerType anon_union = builder.CreateRecordType(builder.GetGlobalScope(),
                                                     "", 4, /*is_union=*/true);
  EXPECT_EQ(anon_union.GetTypeName().GetStringRef(), "(unnamed union)");
}
