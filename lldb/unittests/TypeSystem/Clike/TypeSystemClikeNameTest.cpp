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
  std::shared_ptr<TypeSystemClike> ts =
      std::make_shared<TypeSystemClike>(llvm::cantFail(
          clike::LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu"))));
  Builder builder{*ts};

  CompilerType GetInt() { return ts->GetBasicTypeFromAST(lldb::eBasicTypeInt); }
};
} // namespace

// A plain builtin's type name is just its spelling.
TEST_F(TypeSystemClikeNameTest, BuiltinName) {
  EXPECT_EQ(GetInt().GetTypeName(), "int");
  EXPECT_EQ(GetInt().GetDisplayTypeName(), "int");
  EXPECT_EQ(ts->GetBasicTypeFromAST(lldb::eBasicTypeUnsignedLong).GetTypeName(),
            "unsigned long");
}

TEST_F(TypeSystemClikeNameTest, InvalidBasicType) {
  EXPECT_FALSE(ts->GetBasicTypeFromAST(lldb::eBasicTypeInvalid));
}

// A pointer/reference has no name of its own; it's built from the pointee's
// name plus the sigil, mirroring C declarator syntax.
TEST_F(TypeSystemClikeNameTest, PointerAndReferenceNames) {
  CompilerType ptr = builder.CreatePointerType(GetInt());
  EXPECT_EQ(ptr.GetTypeName(), "int *");

  CompilerType ptr_ptr = builder.CreatePointerType(ptr);
  // No space between two pointer sigils.
  EXPECT_EQ(ptr_ptr.GetTypeName(), "int **");

  CompilerType lref = builder.CreateReferenceType(GetInt(), false);
  EXPECT_EQ(lref.GetTypeName(), "int &");

  CompilerType rref = builder.CreateReferenceType(GetInt(), true);
  EXPECT_EQ(rref.GetTypeName(), "int &&");
}

// An array's name is "<element>[<count>]"; an array of unknown bound omits
// the count.
TEST_F(TypeSystemClikeNameTest, ArrayNames) {
  CompilerType bounded = builder.CreateArrayType(GetInt(), 4);
  EXPECT_EQ(bounded.GetTypeName(), "int[4]");

  CompilerType unbounded = builder.CreateArrayType(GetInt(), std::nullopt);
  EXPECT_EQ(unbounded.GetTypeName(), "int[]");
}

// Vector registers ask for a builtin with eEncodingVector and get a vector of
// bytes, like TypeSystemClang hands out.
TEST_F(TypeSystemClikeNameTest, VectorEncoding) {
  CompilerType vec =
      ts->GetBuiltinTypeForEncodingAndBitSize(lldb::eEncodingVector, 64);
  EXPECT_TRUE(vec.IsVectorType(nullptr, nullptr));
  EXPECT_EQ(vec.GetTypeName(),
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
  EXPECT_EQ(const_int.GetTypeName(), "const int");

  CompilerType volatile_int =
      builder.CreateCVQualifiedType(GetInt(), false, true);
  EXPECT_EQ(volatile_int.GetTypeName(), "volatile int");

  CompilerType record =
      builder.CreateRecordType(builder.GetGlobalScope(), "Foo", 4, false);
  CompilerType const_record =
      builder.CreateCVQualifiedType(record, true, false);
  EXPECT_EQ(const_record.GetTypeName(), "Foo");
}

// A named leaf type (record, typedef) reports its stored spelling verbatim.
TEST_F(TypeSystemClikeNameTest, NamedLeafTypes) {
  CompilerType record =
      builder.CreateRecordType(builder.GetGlobalScope(), "MyStruct", 4, false);
  EXPECT_EQ(record.GetTypeName(), "MyStruct");

  CompilerType alias =
      builder.CreateTypedefType(builder.GetGlobalScope(), "MyAlias", GetInt());
  EXPECT_EQ(alias.GetTypeName(), "MyAlias");
}

// An unnamed struct/class/union prints as "(unnamed struct)" etc, matching
// clang's anonymous-tag spelling.
TEST_F(TypeSystemClikeNameTest, UnnamedRecordName) {
  CompilerType anon_struct = builder.CreateRecordType(
      builder.GetGlobalScope(), "", 4, /*is_cpp_class=*/false);
  EXPECT_EQ(anon_struct.GetTypeName(), "(unnamed struct)");

  CompilerType anon_union =
      builder.CreateRecordType(builder.GetGlobalScope(), "", 4,
                               /*is_cpp_class=*/false, /*is_union=*/true);
  EXPECT_EQ(anon_union.GetTypeName(), "(unnamed union)");
}

// GetDisplayTypeName prefixes a type's declaring (non-inline) namespaces, but
// skips an inline namespace (e.g. libc++'s `std::__1`) -- so `std::__1::foo`
// still displays as `std::foo`.
TEST_F(TypeSystemClikeNameTest, DisplayNameSkipsInlineNamespace) {
  const Namespace &std_ns =
      builder.GetNamespace("std", nullptr, /*is_inline=*/false);
  const Namespace &inline_ns =
      builder.GetNamespace("__1", &std_ns, /*is_inline=*/true);

  CompilerType record = builder.CreateRecordType(inline_ns, "basic_string", 32,
                                                 true, /*is_union=*/false,
                                                 /*is_class_keyword=*/false);

  EXPECT_EQ(ts->GetDisplayTypeName(record.GetOpaqueQualType()),
            "std::basic_string");
}

// Like TypeSystemClang, BaseOnly only drops the scopes of a record or enum.
// Typedefs and compound types keep their full name.
TEST_F(TypeSystemClikeNameTest, BaseOnlyName) {
  const Namespace &ns =
      builder.GetNamespace("ns", nullptr, /*is_inline=*/false);
  CompilerType record = builder.CreateRecordType(ns, "Foo", 4, true);
  EXPECT_EQ(record.GetTypeName(/*BaseOnly=*/false), "ns::Foo");
  EXPECT_EQ(record.GetTypeName(/*BaseOnly=*/true), "Foo");
  EXPECT_EQ(builder.CreateCVQualifiedType(record, true, false)
                .GetTypeName(/*BaseOnly=*/true),
            "Foo");
  EXPECT_EQ(record.GetPointerType().GetTypeName(/*BaseOnly=*/true),
            "ns::Foo *");

  CompilerType alias = builder.CreateTypedefType(ns, "Alias", GetInt());
  EXPECT_EQ(alias.GetTypeName(/*BaseOnly=*/true), "ns::Alias");
}

// A CompilerDeclContext wraps a declaration context. Its qualified name skips
// inline namespaces, while its CompilerContext chain lists every scope.
TEST_F(TypeSystemClikeNameTest, CompilerDeclContext) {
  const Namespace &std_ns =
      builder.GetNamespace("std", nullptr, /*is_inline=*/false);
  const Namespace &inline_ns =
      builder.GetNamespace("__1", &std_ns, /*is_inline=*/true);
  CompilerType record =
      builder.CreateRecordType(inline_ns, "Outer", 1, true, /*is_union=*/false,
                               /*is_class_keyword=*/false);
  const auto *outer = llvm::cast<RecordType>(
      static_cast<clike::Type *>(record.GetOpaqueQualType()));

  EXPECT_FALSE(ts->GetCompilerDeclContext(nullptr).IsValid());

  CompilerDeclContext ns_ctx = ts->GetCompilerDeclContext(&inline_ns);
  EXPECT_EQ(ns_ctx.GetName(), "__1");
  EXPECT_EQ(ns_ctx.GetScopeQualifiedName(), "std");
  EXPECT_EQ(
      TypeSystemClike::GetDeclarationContext(ns_ctx.GetOpaqueDeclContext()),
      &inline_ns);

  CompilerDeclContext record_ctx = ts->GetCompilerDeclContext(outer);
  EXPECT_EQ(record_ctx.GetName(), "Outer");
  EXPECT_EQ(record_ctx.GetScopeQualifiedName(), "std::Outer");
  EXPECT_EQ(
      TypeSystemClike::GetDeclarationContext(record_ctx.GetOpaqueDeclContext()),
      outer);
  std::vector<CompilerContext> context = record_ctx.GetCompilerContext();
  ASSERT_EQ(context.size(), 3u);
  EXPECT_EQ(context[0].kind, CompilerContextKind::Namespace);
  EXPECT_EQ(context[0].name.GetStringRef(), "std");
  EXPECT_EQ(context[1].kind, CompilerContextKind::Namespace);
  EXPECT_EQ(context[1].name.GetStringRef(), "__1");
  EXPECT_EQ(context[2].kind, CompilerContextKind::ClassOrStruct);
  EXPECT_EQ(context[2].name.GetStringRef(), "Outer");

  // The lookup of `std` also contains the inline namespace, but not the record
  // declared in it.
  CompilerDeclContext std_ctx = ts->GetCompilerDeclContext(&std_ns);
  EXPECT_TRUE(std_ctx.IsContainedInLookup(ns_ctx));
  EXPECT_FALSE(std_ctx.IsContainedInLookup(record_ctx));
}

// A class-template instantiation's display name hides defaulted template
// arguments (e.g. `vector<int>` instead of `vector<int, allocator<int>>`),
// while GetTypeName (the fully-qualified/DWARF-matching name) keeps them.
TEST_F(TypeSystemClikeNameTest, TemplateDisplayNameHidesDefaultArgs) {
  CompilerType record = builder.CreateRecordType(
      builder.GetGlobalScope(), "vector<int, allocator<int> >", 24, true,
      /*is_union=*/false, /*is_class_keyword=*/false);
  auto *r = llvm::cast<ClassType>(
      static_cast<clike::Type *>(record.GetOpaqueQualType()));
  builder.SetRecordTemplateInstantiation(*r);

  CompilerType allocator = builder.CreateRecordType(builder.GetGlobalScope(),
                                                    "allocator<int>", 1, true);

  builder.AddTemplateArgument(
      *r, lldb::eTemplateArgumentKindType,
      static_cast<clike::Type *>(GetInt().GetOpaqueQualType()), llvm::APSInt(),
      /*is_default=*/false);
  builder.AddTemplateArgument(
      *r, lldb::eTemplateArgumentKindType,
      static_cast<clike::Type *>(allocator.GetOpaqueQualType()), llvm::APSInt(),
      /*is_default=*/true);

  EXPECT_EQ(ts->GetDisplayTypeName(record.GetOpaqueQualType()), "vector<int>");
}
