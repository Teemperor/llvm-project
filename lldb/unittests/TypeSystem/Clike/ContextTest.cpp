//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/C/ArrayType.h"
#include "Plugins/TypeSystem/Clike/C/BlockPointerType.h"
#include "Plugins/TypeSystem/Clike/C/ComplexType.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/C/StructType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/LanguageOpts.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/Support/Casting.h"
#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Triple.h"

#include "gtest/gtest.h"

using namespace lldb_private::clike;

namespace {
struct ContextTest : public testing::Test {
  Context context{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};
};
} // namespace

// A plain (non-C++) record is created as a StructType, not a ClassType, and
// starts out incomplete.
TEST_F(ContextTest, CreateStructRecord) {
  RecordType *r =
      context.CreateRecordType(context.GetGlobalScope(), "Foo", /*byte_size=*/4,
                               /*is_cpp_class=*/false);
  ASSERT_NE(r, nullptr);
  EXPECT_TRUE(llvm::isa<StructType>(r));
  EXPECT_FALSE(llvm::isa<ClassType>(r));
  EXPECT_EQ(r->GetName(), "Foo");
  EXPECT_EQ(&r->GetDeclContext(), &context.GetGlobalScope());
  EXPECT_EQ(r->GetByteSize(), 4u);
  EXPECT_FALSE(r->IsComplete());
  EXPECT_FALSE(r->IsUnion());
}

// A C++ record is created as a ClassType (which can carry base classes), even
// though it is also still a RecordType.
TEST_F(ContextTest, CreateClassRecord) {
  RecordType *r = context.CreateRecordType(context.GetGlobalScope(), "Foo",
                                           /*byte_size=*/8,
                                           /*is_cpp_class=*/true);
  EXPECT_TRUE(llvm::isa<ClassType>(r));
  EXPECT_TRUE(llvm::isa<RecordType>(r));
}

// The is_union flag is threaded through to the created record.
TEST_F(ContextTest, CreateUnionRecord) {
  RecordType *r = context.CreateRecordType(
      context.GetGlobalScope(), "U", /*byte_size=*/4, /*is_cpp_class=*/false,
      /*is_union=*/true);
  EXPECT_TRUE(r->IsUnion());
}

// The declaration scope a named type is created with is what it reports.
TEST_F(ContextTest, CreateRecordWithDeclContext) {
  const Namespace *ns =
      context.GetNamespace(context.GetIdentifier("std"), nullptr, false);
  RecordType *r = context.CreateRecordType(
      *ns, "string", /*byte_size=*/32, /*is_cpp_class=*/true,
      /*is_union=*/false, /*is_class_keyword=*/true);
  EXPECT_EQ(r->GetName(), "std::string");
  EXPECT_EQ(&r->GetDeclContext(), ns);
  EXPECT_EQ(r->GetUnqualifiedName().GetName(), "string");
  EXPECT_TRUE(r->IsClassKeyword());
}

// A type nested in a record is declared in the record, and the enclosing
// namespace of the type is found by looking through the record.
TEST_F(ContextTest, CreateRecordNestedInRecord) {
  const Namespace *ns =
      context.GetNamespace(context.GetIdentifier("ns"), nullptr, false);
  RecordType *outer = context.CreateRecordType(
      *ns, "Outer", /*byte_size=*/4, /*is_cpp_class=*/true,
      /*is_union=*/false, /*is_class_keyword=*/false);
  RecordType *inner = context.CreateRecordType(
      *outer, "Inner", /*byte_size=*/4, /*is_cpp_class=*/true,
      /*is_union=*/false, /*is_class_keyword=*/false);
  EXPECT_EQ(&inner->GetDeclContext(), outer);
  EXPECT_EQ(outer->GetParent(), ns);
  EXPECT_EQ(GetEnclosingNamespace(&inner->GetDeclContext()), ns);
  EXPECT_EQ(inner->GetName(), "ns::Outer::Inner");
}

// Function scopes are interned by (parent, name) and report both.
TEST_F(ContextTest, FunctionScope) {
  const Namespace *ns =
      context.GetNamespace(context.GetIdentifier("ns"), nullptr, false);
  const FunctionScope *f =
      context.GetFunctionScope(context.GetIdentifier("f(int)"), ns);
  ASSERT_NE(f, nullptr);
  const DeclarationContext *ctx = f;
  EXPECT_EQ(llvm::dyn_cast<FunctionScope>(ctx), f);
  EXPECT_FALSE(llvm::isa<Namespace>(ctx));
  EXPECT_EQ(f->GetName().GetName(), "f(int)");
  EXPECT_EQ(f->GetParent(), ns);
  EXPECT_EQ(GetEnclosingNamespace(f), ns);

  EXPECT_EQ(context.GetFunctionScope(context.GetIdentifier("f(int)"), ns), f);
  EXPECT_NE(context.GetFunctionScope(context.GetIdentifier("f(int)"), nullptr),
            f);
  EXPECT_NE(context.GetFunctionScope(context.GetIdentifier("g()"), ns), f);
}

// A type declared directly in a function is unqualified, but the function
// qualifies the types nested in a function-local record.
TEST_F(ContextTest, FunctionLocalQualifiedNames) {
  const Namespace *ns =
      context.GetNamespace(context.GetIdentifier("ns"), nullptr, false);
  const FunctionScope *f =
      context.GetFunctionScope(context.GetIdentifier("f(int)"), ns);
  EXPECT_EQ(f->GetQualifiedName(), "ns::f(int)");
  RecordType *local = context.CreateRecordType(*f, "Local", /*byte_size=*/4,
                                               /*is_cpp_class=*/true);
  EXPECT_EQ(local->GetName(), "Local");
  EXPECT_EQ(local->GetQualifiedName(), "ns::f(int)::Local");
  RecordType *nested = context.CreateRecordType(
      *local, "Nested", /*byte_size=*/4, /*is_cpp_class=*/true);
  EXPECT_EQ(nested->GetName(), "ns::f(int)::Local::Nested");
  RecordType *unnamed = context.CreateRecordType(
      *local, "", /*byte_size=*/4, /*is_cpp_class=*/true, /*is_union=*/true);
  EXPECT_EQ(unnamed->GetName(), "ns::f(int)::Local::(unnamed union)");
  EXPECT_EQ(unnamed->GetQualifiedName(), "ns::f(int)::Local::(unnamed union)");
}

// A record created from a forward declaration learns its size (and any
// explicitly recorded alignment) when it is completed. Sugar over it forwards
// the size dynamically, so it picks up the size learned later.
TEST_F(ContextTest, RecordLearnsSizeOnCompletion) {
  RecordType *r = context.CreateRecordType(context.GetGlobalScope(), "Fwd",
                                           /*byte_size=*/std::nullopt,
                                           /*is_cpp_class=*/false);
  TypedefType *td = context.CreateTypedefType(context.GetGlobalScope(),
                                              "FwdAlias", TypeRef(*r));
  EXPECT_FALSE(td->GetByteSize().has_value());
  context.SetByteSize(*r, 48);
  EXPECT_EQ(r->GetByteSize(), 48u);
  EXPECT_EQ(td->GetByteSize(), 48u);
}

// An explicitly-recorded alignment (DW_AT_alignment) wins over the alignment
// of the members.
TEST_F(ContextTest, ExplicitAlignmentWins) {
  RecordType *r = context.CreateRecordType(context.GetGlobalScope(), "Aligned",
                                           /*byte_size=*/8,
                                           /*is_cpp_class=*/false);
  context.SetExplicitAlignmentInBits(*r, 1024);
  EXPECT_EQ(r->GetExplicitAlignmentInBits(), std::optional<uint64_t>(1024));
  EXPECT_EQ(r->GetAlignmentInBits(), std::optional<uint64_t>(1024));
}

// An explicitly-recorded zero alignment is ignored, not reported.
TEST_F(ContextTest, ExplicitZeroAlignmentIgnored) {
  RecordType *r = context.CreateRecordType(
      context.GetGlobalScope(), "Unaligned", /*byte_size=*/std::nullopt,
      /*is_cpp_class=*/false);
  context.SetExplicitAlignmentInBits(*r, 0);
  EXPECT_FALSE(r->GetAlignmentInBits().has_value());
}

// Without an explicit alignment, a record is aligned like its most aligned
// member. Unnamed bitfields and members with an unknown alignment don't
// contribute. An incomplete record has no known alignment.
TEST_F(ContextTest, RecordAlignmentFromMembers) {
  Type *c = context.GetBuiltinType(BuiltinKind::Char);
  Type *i = context.GetBuiltinType(BuiltinKind::Int);
  Type *ld = context.GetBuiltinType(BuiltinKind::LongDouble);

  RecordType *r =
      context.CreateRecordType(context.GetGlobalScope(), "R", /*byte_size=*/32,
                               /*is_cpp_class=*/false);
  EXPECT_FALSE(r->GetAlignmentInBits().has_value());
  context.AddField(*r, context.GetIdentifier("c"), TypeRef(*c), 0);
  context.AddField(*r, context.GetIdentifier("ld"), TypeRef(*ld), 16);
  context.SetComplete(*r);
  EXPECT_EQ(r->GetAlignmentInBits(), 128u);

  RecordType *bits = context.CreateRecordType(context.GetGlobalScope(), "Bits",
                                              /*byte_size=*/2,
                                              /*is_cpp_class=*/false);
  context.AddField(*bits, context.GetIdentifier("c"), TypeRef(*c), 0);
  context.AddField(*bits, context.GetIdentifier(""), TypeRef(*i), 0,
                   /*bitfield_bit_size=*/3, /*bitfield_bit_offset=*/8);
  BuiltinType *unknown = context.GetBuiltinType(
      "unknown", 2, lldb::eEncodingVector, lldb::eFormatHex);
  context.AddField(*bits, context.GetIdentifier("u"), TypeRef(*unknown), 0);
  context.SetComplete(*bits);
  EXPECT_EQ(bits->GetAlignmentInBits(), 8u);

  RecordType *empty = context.CreateRecordType(context.GetGlobalScope(),
                                               "Empty", /*byte_size=*/1,
                                               /*is_cpp_class=*/false);
  context.SetComplete(*empty);
  EXPECT_EQ(empty->GetAlignmentInBits(), 8u);
}

// A C++ class is also at least aligned like its base classes and, if it is
// polymorphic, like its vtable pointer.
TEST_F(ContextTest, ClassAlignment) {
  Type *c = context.GetBuiltinType(BuiltinKind::Char);
  Type *ld = context.GetBuiltinType(BuiltinKind::LongDouble);

  auto *base = llvm::cast<ClassType>(context.CreateRecordType(
      context.GetGlobalScope(), "Base", /*byte_size=*/16,
      /*is_cpp_class=*/true));
  context.AddField(*base, context.GetIdentifier("ld"), TypeRef(*ld), 0);
  context.SetComplete(*base);
  auto *derived = llvm::cast<ClassType>(context.CreateRecordType(
      context.GetGlobalScope(), "Derived", /*byte_size=*/32,
      /*is_cpp_class=*/true));
  context.AddBaseClass(*derived, TypeRef(*base), 0);
  context.AddField(*derived, context.GetIdentifier("c"), TypeRef(*c), 16);
  context.SetComplete(*derived);
  EXPECT_EQ(derived->GetAlignmentInBits(), 128u);

  auto *dynamic = llvm::cast<ClassType>(context.CreateRecordType(
      context.GetGlobalScope(), "Dynamic", /*byte_size=*/16,
      /*is_cpp_class=*/true));
  context.AddField(*dynamic, context.GetIdentifier("c"), TypeRef(*c), 8);
  context.SetPolymorphic(*dynamic);
  context.SetComplete(*dynamic);
  EXPECT_EQ(dynamic->GetAlignmentInBits(), 64u);
}

// A record whose members aren't at a multiple of their alignment, or whose
// size isn't a multiple of its members' alignment, is packed.
TEST_F(ContextTest, PackedRecordAlignment) {
  Type *c = context.GetBuiltinType(BuiltinKind::Char);
  Type *i = context.GetBuiltinType(BuiltinKind::Int);

  RecordType *misaligned =
      context.CreateRecordType(context.GetGlobalScope(), "M", /*byte_size=*/5,
                               /*is_cpp_class=*/false);
  context.AddField(*misaligned, context.GetIdentifier("c"), TypeRef(*c), 0);
  context.AddField(*misaligned, context.GetIdentifier("i"), TypeRef(*i), 1);
  context.SetComplete(*misaligned);
  EXPECT_EQ(misaligned->GetAlignmentInBits(), 8u);

  RecordType *short_size =
      context.CreateRecordType(context.GetGlobalScope(), "S", /*byte_size=*/5,
                               /*is_cpp_class=*/false);
  context.AddField(*short_size, context.GetIdentifier("i"), TypeRef(*i), 0);
  context.AddField(*short_size, context.GetIdentifier("c"), TypeRef(*c), 4);
  context.SetComplete(*short_size);
  EXPECT_EQ(short_size->GetAlignmentInBits(), 8u);
}

// GetBuiltinType by (name, encoding, size) prefers the shared canonical
// instance when the attributes match a known builtin.
TEST_F(ContextTest, GetBuiltinTypeReturnsCanonical) {
  BuiltinType *a = context.GetBuiltinType("int", 4, lldb::eEncodingSint,
                                          lldb::eFormatDecimal);
  BuiltinType *b = context.GetBuiltinType("int", 4, lldb::eEncodingSint,
                                          lldb::eFormatDecimal);
  EXPECT_EQ(a, b);
  EXPECT_EQ(a, context.GetBuiltinType(BuiltinKind::Int));
}

// Attributes that don't match any enumerated builtin fall back to a bespoke,
// Context-owned type (distinct from any canonical instance).
TEST_F(ContextTest, GetBuiltinTypeBespokeFallback) {
  BuiltinType *bespoke = context.GetBuiltinType(
      "unusual_int_type", 4, lldb::eEncodingSint, lldb::eFormatDecimal);
  ASSERT_NE(bespoke, nullptr);
  EXPECT_NE(bespoke, context.GetBuiltinType(BuiltinKind::Int));
  EXPECT_EQ(bespoke->GetName(), "unusual_int_type");
  EXPECT_FALSE(bespoke->GetBuiltinKind().has_value());
}

// The global scope is a declaration context without a parent.
TEST_F(ContextTest, GlobalScope) {
  const DeclarationContext &global = context.GetGlobalScope();
  EXPECT_TRUE(llvm::isa<GlobalScope>(global));
  EXPECT_EQ(global.GetParent(), nullptr);
  // Names declared in the global scope are not qualified.
  EXPECT_EQ(global.GetQualifiedName(), "");
  EXPECT_EQ(QualifyName(&global, "Foo"), "Foo");
  EXPECT_EQ(QualifyName(nullptr, "Foo"), "Foo");
}

// A type without a scope of its own (e.g. a builtin) is declared in the global
// scope of the Context that owns it.
TEST_F(ContextTest, UnscopedTypeIsInGlobalScope) {
  BuiltinType *type = context.GetBuiltinType(BuiltinKind::Int);
  EXPECT_EQ(&type->GetDeclContext(), &context.GetGlobalScope());
}

// Pointer types are uniqued by (pointee, is_block): forming the same pointer
// twice returns the identical instance.
TEST_F(ContextTest, PointerTypesAreUniqued) {
  Type *record =
      context.CreateRecordType(context.GetGlobalScope(), "Foo", 4, false);
  PointerType *p1 = context.CreatePointerType(TypeRef(*record));
  PointerType *p2 = context.CreatePointerType(TypeRef(*record));
  EXPECT_EQ(p1, p2);
  EXPECT_EQ(p1->GetPointeeType(), record);
  EXPECT_EQ(p1->GetByteSize(), 8u);
}

// A block pointer and a plain pointer to the same pointee are distinct types
// (the block pointer is a separate BlockPointerType kind).
TEST_F(ContextTest, BlockPointerDistinctFromPlainPointer) {
  Type *record =
      context.CreateRecordType(context.GetGlobalScope(), "Foo", 4, false);
  PointerType *plain = context.CreatePointerType(TypeRef(*record));
  BlockPointerType *block = context.CreateBlockPointerType(TypeRef(*record));
  EXPECT_NE(static_cast<Type *>(plain), static_cast<Type *>(block));
  EXPECT_TRUE(llvm::isa<BlockPointerType>(block));
  EXPECT_FALSE(llvm::isa<BlockPointerType>(plain));
  // A BlockPointerType is still a PointerType.
  EXPECT_TRUE(llvm::isa<PointerType>(block));
}

// `void *` is a pointer to the `void` builtin, not a pointer to nothing: a
// TypeRef always names a type.
TEST_F(ContextTest, VoidPointer) {
  BuiltinType *void_type = context.GetBuiltinType(BuiltinKind::Void);
  PointerType *p = context.CreatePointerType(TypeRef(*void_type));
  EXPECT_EQ(p->GetPointeeType(), void_type);
  EXPECT_TRUE(p->GetPointeeType()->IsVoid());
  EXPECT_EQ(p->GetByteSize(), 8u);
}

// A typedef inherits the byte size of the type it aliases.
TEST_F(ContextTest, TypedefInheritsByteSize) {
  Type *record =
      context.CreateRecordType(context.GetGlobalScope(), "Foo", 16, false);
  TypedefType *td = context.CreateTypedefType(context.GetGlobalScope(),
                                              "FooAlias", TypeRef(*record));
  EXPECT_EQ(td->GetByteSize(), 16u);
  EXPECT_EQ(td->GetUnderlyingType(), record);
}

// An array's byte size is element size times element count, when both are
// known; an array of unknown bound has no byte size of its own.
TEST_F(ContextTest, ArrayByteSizeComputed) {
  BuiltinType *elem = context.GetBuiltinType("int", 4, lldb::eEncodingSint,
                                             lldb::eFormatDecimal);
  ArrayType *bounded =
      context.CreateArrayType(TypeRef(*elem), /*num_elements=*/10);
  EXPECT_EQ(bounded->GetByteSize(), 40u);

  ArrayType *unbounded = context.CreateArrayType(TypeRef(*elem), std::nullopt);
  EXPECT_FALSE(unbounded->GetByteSize().has_value());
}

// A complex type's byte size is twice its element's.
TEST_F(ContextTest, ComplexByteSizeIsDoubleElement) {
  BuiltinType *elem = context.GetBuiltinType("float", 4, lldb::eEncodingIEEE754,
                                             lldb::eFormatFloat);
  ComplexType *complex = context.CreateComplexType(TypeRef(*elem));
  EXPECT_EQ(complex->GetByteSize(), 8u);
}

// Every type records the Context that created it, including the canonical
// builtins (which KnownBuiltinTypes, not Track, creates).
TEST_F(ContextTest, TypesKnowTheirOwningContext) {
  Type *record = context.CreateRecordType(context.GetGlobalScope(), "Foo", 4,
                                          /*is_cpp_class=*/false);
  EXPECT_EQ(&record->GetOwningContext(), &context);
  Type *pointer = context.CreatePointerType(TypeRef(*record));
  EXPECT_EQ(&pointer->GetOwningContext(), &context);
  Type *builtin = context.GetBuiltinType(BuiltinKind::Int);
  EXPECT_EQ(&builtin->GetOwningContext(), &context);
}

// A type may reference one another Context owns directly: the referenced node
// records its own owner, so nothing has to be interposed to keep that
// recoverable, and type identity stays node identity across Contexts.
TEST_F(ContextTest, ReferenceToAnotherContextsTypeIsDirect) {
  Context other{llvm::cantFail(
      LanguageOpts::Create(llvm::Triple("x86_64-pc-linux-gnu")))};
  Type *foreign_record =
      other.CreateRecordType(other.GetGlobalScope(), "Foo", 4,
                             /*is_cpp_class=*/false);
  EXPECT_EQ(&foreign_record->GetOwningContext(), &other);

  // A pointer created here points straight at it -- no wrapper node, and the
  // pointer is still ours (it takes its width from this Context).
  PointerType *ptr = context.CreatePointerType(TypeRef(*foreign_record));
  EXPECT_EQ(&ptr->GetOwningContext(), &context);
  EXPECT_EQ(ptr->GetPointeeType(), foreign_record);
  EXPECT_EQ(&ptr->GetPointeeType()->GetOwningContext(), &other);

  // The pointee needs no unwrapping to be recognized for what it is.
  EXPECT_TRUE(llvm::isa<RecordType>(ptr->GetPointeeType()));
  EXPECT_EQ(ptr->GetPointeeType()->GetName(), "Foo");
  EXPECT_EQ(ptr->GetPointeeType()->GetByteSize(), 4u);

  // Pointer uniquing keys on the referenced node, so two `Foo *` formed here
  // are still the same instance.
  EXPECT_EQ(context.CreatePointerType(TypeRef(*foreign_record)), ptr);
}

// GetOrCreateDecl deduplicates by payload: the same payload pointer always
// maps to the same Decl, and a different payload -- whether a different
// object of the same alternative (StaticDataMember/MemberFunction) or an
// object of the other alternative -- maps to a distinct one.
TEST_F(ContextTest, DeclInterning) {
  BuiltinType *void_type = context.GetBuiltinType(BuiltinKind::Void);
  FunctionType *fn = context.CreateFunctionType(TypeRef(*void_type), {},
                                                /*is_variadic=*/false);
  MemberFunction payload_a{TypeRef(*fn)};
  MemberFunction payload_b{TypeRef(*fn)};
  const Decl *d1 = context.GetOrCreateDecl(&payload_a);
  const Decl *d2 = context.GetOrCreateDecl(&payload_a);
  EXPECT_EQ(d1, d2);

  const Decl *d3 = context.GetOrCreateDecl(&payload_b);
  EXPECT_NE(d1, d3);

  StaticDataMember payload_c{Identifier(), TypeRef(*void_type), Identifier(),
                             std::nullopt};
  const Decl *d4 = context.GetOrCreateDecl(&payload_c);
  EXPECT_NE(d1, d4);
}

// ForEachRecordType visits every RecordType owned by the Context (in creation
// order), but not non-record types.
TEST_F(ContextTest, ForEachRecordTypeVisitsRecordsOnly) {
  RecordType *r1 =
      context.CreateRecordType(context.GetGlobalScope(), "First", 4, false);
  context.GetBuiltinType("int", 4, lldb::eEncodingSint, lldb::eFormatDecimal);
  RecordType *r2 =
      context.CreateRecordType(context.GetGlobalScope(), "Second", 8, true);

  std::vector<RecordType *> seen;
  context.ForEachRecordType([&](RecordType *r) { seen.push_back(r); });

  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[0], r1);
  EXPECT_EQ(seen[1], r2);
}
