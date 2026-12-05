//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "Plugins/TypeSystem/Clike/C/ArrayType.h"
#include "Plugins/TypeSystem/Clike/C/CVQualifiedType.h"
#include "Plugins/TypeSystem/Clike/C/EnumType.h"
#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Cpp/ReferenceType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "llvm/ADT/StringSwitch.h"

using namespace lldb_private;
using namespace lldb;
namespace ct = clike;

/// Records a (clang type -> cpp type) mapping so the type can later be mapped
/// back onto a TypeSystemClike type (e.g. an expression result type). The key
/// is the opaque QualType so cv-qualified variants (const int vs int) stay
/// distinct. Also register the canonical type as a fallback so a desugared
/// variant the parser formed still maps back -- but only when the type is
/// itself canonical (unsugared). Registering the canonical alias for a sugared
/// type would be wrong: a generated typedef (e.g. `int32_t`, whose canonical
/// type is `int`) would claim the canonical `int` mapping, and an unrelated
/// `int` result would then be reported as `int32_t`.
///
/// Also records \p clike_type's true owning TypeSystemClike (\p ts, the same
/// one GenerateType was called with for it) in \p owner, so
/// ConvertViaReverseMap can later rebuild the CompilerType against the
/// TypeSystem that can actually complete it, instead of always the scratch
/// TypeSystemClike that owns expression result types.
static void noteReverse(llvm::DenseMap<void *, ct::Type *> &reverse,
                        llvm::DenseMap<ct::Type *, TypeSystemClike *> &owner,
                        TypeSystemClike &ts, clang::QualType qt,
                        ct::Type *clike_type) {
  if (qt.isNull())
    return;
  reverse[qt.getAsOpaquePtr()] = clike_type;
  owner[clike_type] = &ts;
  clang::QualType canonical = qt.getCanonicalType();
  if (canonical.getAsOpaquePtr() == qt.getAsOpaquePtr())
    reverse[canonical.getAsOpaquePtr()] = clike_type;
}

/// The name a named type is declared under in its clang DeclContext.
static llvm::StringRef unqualifiedName(ct::Type *t) {
  llvm::StringRef n = t->GetUnqualifiedName().GetName();
  return n.empty() ? t->GetName().GetName() : n;
}

clang::QualType ClangASTGenerator::Generate(const CompilerType &clike_type) {
  GenerationGuard guard(*this);
  if (!clike_type)
    return {};
  auto ts = clike_type.GetTypeSystem<TypeSystemClike>();
  if (!ts)
    return {};
  auto *type = static_cast<ct::Type *>(clike_type.GetOpaqueQualType());
  if (!type)
    return {};
  return GenerateType(*ts, type);
}

clang::QualType ClangASTGenerator::GenerateBuiltin(ct::Type *clike_type) {
  clang::ASTContext &ast = m_ast;
  llvm::StringRef name = clike_type->GetName().GetName();

  // Match well-known spellings first so that same-sized types (e.g. `long` vs
  // `long long`) map to the right Clang builtin.
  clang::QualType by_name =
      llvm::StringSwitch<clang::QualType>(name)
          .Case("void", ast.VoidTy)
          .Case("bool", ast.BoolTy)
          .Case("char", ast.CharTy)
          .Case("signed char", ast.SignedCharTy)
          .Case("unsigned char", ast.UnsignedCharTy)
          .Case("wchar_t", ast.WCharTy)
          .Case("char8_t", ast.Char8Ty)
          .Case("char16_t", ast.Char16Ty)
          .Case("char32_t", ast.Char32Ty)
          .Case("short", ast.ShortTy)
          .Case("short int", ast.ShortTy)
          .Case("unsigned short", ast.UnsignedShortTy)
          .Case("short unsigned int", ast.UnsignedShortTy)
          .Case("int", ast.IntTy)
          .Case("unsigned int", ast.UnsignedIntTy)
          .Case("unsigned", ast.UnsignedIntTy)
          .Case("long", ast.LongTy)
          .Case("long int", ast.LongTy)
          .Case("unsigned long", ast.UnsignedLongTy)
          .Case("long unsigned int", ast.UnsignedLongTy)
          .Case("long long", ast.LongLongTy)
          .Case("long long int", ast.LongLongTy)
          .Case("unsigned long long", ast.UnsignedLongLongTy)
          .Case("long long unsigned int", ast.UnsignedLongLongTy)
          .Case("float", ast.FloatTy)
          .Case("double", ast.DoubleTy)
          .Case("long double", ast.LongDoubleTy)
          .Case("__int128", ast.Int128Ty)
          .Case("unsigned __int128", ast.UnsignedInt128Ty)
          .Default(clang::QualType());
  if (!by_name.isNull())
    return by_name;

  // Fall back to the encoding + byte size.
  uint64_t bytes = clike_type->GetByteSize().value_or(0);
  switch (clike_type->GetEncoding()) {
  case eEncodingSint:
    if (bytes == 1)
      return ast.SignedCharTy;
    if (bytes == 2)
      return ast.ShortTy;
    if (bytes == 4)
      return ast.IntTy;
    if (bytes == 8)
      return ast.LongLongTy;
    break;
  case eEncodingUint:
    if (bytes == 1)
      return ast.UnsignedCharTy;
    if (bytes == 2)
      return ast.UnsignedShortTy;
    if (bytes == 4)
      return ast.UnsignedIntTy;
    if (bytes == 8)
      return ast.UnsignedLongLongTy;
    break;
  case eEncodingIEEE754:
    if (bytes == 4)
      return ast.FloatTy;
    if (bytes == 8)
      return ast.DoubleTy;
    if (bytes == 16)
      return ast.LongDoubleTy;
    break;
  default:
    break;
  }
  return {};
}

clang::QualType ClangASTGenerator::GenerateType(TypeSystemClike &ts,
                                                ct::Type *clike_type) {
  if (!clike_type)
    return {};

  // Return the cached translation if we already generated this type.
  auto cached = m_generated.find(clike_type);
  if (cached != m_generated.end())
    return clang::QualType::getFromOpaquePtr(cached->second);

  Log *log = GetLog(LLDBLog::Expressions);
  clang::QualType result;

  // A named type (typedef/enum) is declared in the translation unit under its
  // unqualified spelling.
  clang::DeclContext *decl_ctx = m_ast.getTranslationUnitDecl();

  if (auto *ptr = llvm::dyn_cast<ct::PointerType>(clike_type)) {
    result = GeneratePointerType(ts, ptr);
  } else if (auto *ref = llvm::dyn_cast<ct::ReferenceType>(clike_type)) {
    result = GenerateReferenceType(ts, ref);
  } else if (auto *arr = llvm::dyn_cast<ct::ArrayType>(clike_type)) {
    result = GenerateArrayType(ts, arr);
  } else if (auto *td = llvm::dyn_cast<ct::TypedefType>(clike_type)) {
    result = GenerateTypedefType(ts, td, decl_ctx);
  } else if (auto *cv = llvm::dyn_cast<ct::CVQualifiedType>(clike_type)) {
    result = GenerateCVQualifiedType(ts, cv);
  } else if (auto *en = llvm::dyn_cast<ct::EnumType>(clike_type)) {
    result = GenerateEnumType(ts, en, decl_ctx);
  } else {
    result = GenerateBuiltin(clike_type);
  }

  if (result.isNull()) {
    LLDB_LOG(log, "ClangASTGenerator: failed to translate cpp type '{0}'",
             clike_type->GetName().GetName());
    return {};
  }

  m_generated[clike_type] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, clike_type);
  return result;
}

clang::QualType ClangASTGenerator::GeneratePointerType(TypeSystemClike &ts,
                                                       ct::PointerType *ptr) {
  clang::ASTContext &ast = m_ast;
  // A `void *` pointee is the `void` builtin, which maps to ast.VoidTy like
  // any other.
  clang::QualType pointee = GenerateType(ts, ptr->GetPointeeType());
  if (pointee.isNull())
    return {};
  return ast.getPointerType(pointee);
}

clang::QualType
ClangASTGenerator::GenerateReferenceType(TypeSystemClike &ts,
                                         ct::ReferenceType *ref) {
  clang::ASTContext &ast = m_ast;
  clang::QualType pointee = GenerateType(ts, ref->GetPointeeType());
  if (pointee.isNull())
    return {};
  return ref->IsRValue() ? ast.getRValueReferenceType(pointee)
                         : ast.getLValueReferenceType(pointee);
}

clang::QualType ClangASTGenerator::GenerateArrayType(TypeSystemClike &ts,
                                                     ct::ArrayType *arr) {
  clang::ASTContext &ast = m_ast;
  clang::QualType elem = GenerateType(ts, arr->GetElementType());
  if (elem.isNull())
    return {};
  std::optional<uint64_t> n = arr->GetNumElements();
  if (arr->IsVector() && n) {
    // A GCC/Clang vector type (e.g. ext_vector_type) must be reproduced as
    // a clang vector type, not a plain array, so vector-format
    // reinterpretation (e.g. `expr -f int16_t[] -- v`) sees the right
    // number of elements.
    return ast.getExtVectorType(elem, *n);
  }
  if (n)
    return ast.getConstantArrayType(elem, llvm::APInt(64, *n), nullptr,
                                    clang::ArraySizeModifier::Normal, 0);
  return ast.getIncompleteArrayType(elem, clang::ArraySizeModifier::Normal, 0);
}

clang::QualType
ClangASTGenerator::GenerateTypedefType(TypeSystemClike &ts, ct::TypedefType *td,
                                       clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  clang::QualType underlying = GenerateType(ts, td->GetUnderlyingType());
  if (underlying.isNull())
    return {};
  llvm::StringRef name = unqualifiedName(td);
  auto *decl = clang::TypedefDecl::Create(
      ast, decl_ctx, clang::SourceLocation(), clang::SourceLocation(),
      &ast.Idents.get(name), ast.getTrivialTypeSourceInfo(underlying));
  decl->setAccess(clang::AS_public);
  decl_ctx->addDecl(decl);
  return ast.getTypedefType(clang::ElaboratedTypeKeyword::None,
                            /*Qualifier=*/std::nullopt, decl);
}

clang::QualType
ClangASTGenerator::GenerateCVQualifiedType(TypeSystemClike &ts,
                                           ct::CVQualifiedType *cv) {
  clang::QualType underlying = GenerateType(ts, cv->GetUnderlyingType());
  if (underlying.isNull())
    return {};
  if (cv->IsConst())
    underlying.addConst();
  if (cv->IsVolatile())
    underlying.addVolatile();
  return underlying;
}

clang::QualType
ClangASTGenerator::GenerateEnumType(TypeSystemClike &ts, ct::EnumType *en,
                                    clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  // An enum always has an integer type backing it (`int` when the debug
  // info recorded none -- see Builder::CreateEnumType).
  clang::QualType integer = GenerateType(ts, en->GetUnderlyingType());
  if (integer.isNull())
    integer = ast.IntTy;

  auto *decl = clang::EnumDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  decl->setDeclContext(decl_ctx);
  llvm::StringRef name = unqualifiedName(en);
  if (!name.empty())
    decl->setDeclName(&ast.Idents.get(name));
  decl->setScoped(en->IsScoped());
  decl->setScopedUsingClassTag(en->IsScoped());
  decl->setFixed(false);
  decl->setAccess(clang::AS_public);
  decl_ctx->addDecl(decl);
  decl->startDefinition();
  decl->setIntegerType(integer);

  // In C++, an enumerator's type is the enclosing enumeration type (not the
  // underlying integer type). This is what makes `+E::e` apply the enum's
  // integral promotion (via EnumDecl::getPromotionType) rather than leaving
  // the value at the underlying type. Mirror TypeSystemClang here.
  clang::QualType enum_qt = ast.getCanonicalTagType(decl);

  const bool is_signed = en->IsSigned();
  unsigned width = ast.getIntWidth(integer);
  for (const ct::Enumerator &e : en->GetEnumerators()) {
    llvm::APSInt value =
        llvm::APSInt(e.GetValue(), !is_signed).extOrTrunc(width);
    auto *ecd =
        clang::EnumConstantDecl::CreateDeserialized(ast, clang::GlobalDeclID());
    ecd->setDeclContext(decl);
    ecd->setDeclName(&ast.Idents.get(e.GetName().GetName()));
    ecd->setType(enum_qt);
    ecd->setInitVal(ast, value);
    ecd->setAccess(clang::AS_public);
    decl->addDecl(ecd);
  }

  unsigned num_negative = 0, num_positive = 0;
  ast.computeEnumBits(decl->enumerators(), num_negative, num_positive);
  clang::QualType best_type, best_promotion;
  ast.computeBestEnumTypes(/*IsPacked=*/false, num_negative, num_positive,
                           best_type, best_promotion);
  decl->completeDefinition(integer, best_promotion, num_positive, num_negative);
  return ast.getCanonicalTagType(decl);
}
