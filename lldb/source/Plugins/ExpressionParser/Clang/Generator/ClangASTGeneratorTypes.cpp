//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "ClangASTGeneratorInternal.h"
#include "Plugins/TypeSystem/Clike/C/ArrayType.h"
#include "Plugins/TypeSystem/Clike/C/BlockPointerType.h"
#include "Plugins/TypeSystem/Clike/C/CVQualifiedType.h"
#include "Plugins/TypeSystem/Clike/C/ComplexType.h"
#include "Plugins/TypeSystem/Clike/C/EnumType.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/C/PtrAuthType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Cpp/ReferenceType.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/Basic/Specifiers.h"
#include "llvm/ADT/StringSwitch.h"

using namespace lldb_private;
using namespace lldb;
namespace ct = clike;

clang::QualType ClangASTGenerator::GenerateBuiltin(const ct::Type &clike_type) {
  clang::ASTContext &ast = m_ast;
  std::string name = clike_type.GetName();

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
  uint64_t bytes = clike_type.GetByteSize().value_or(0);
  switch (clike_type.GetEncoding()) {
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

clang::QualType ClangASTGenerator::GeneratePointerType(TypeSystemClike &ts,
                                                       ct::PointerType &ptr) {
  clang::ASTContext &ast = m_ast;
  // A pointee stays a lazy forward declaration: don't force-complete it just
  // to form the pointer type. A `void *` pointee is the `void` builtin, which
  // maps to ast.VoidTy like any other.
  clang::QualType pointee = GenerateType(ts, *ptr.GetPointeeType());
  if (pointee.isNull())
    return {};
  // Pointers to ObjC classes must be ObjCObjectPointerTypes so member access
  // and messaging go through the ObjC path. Desugar so this works through
  // typedefs.
  if (llvm::isa<ct::ObjCInterfaceType>(ptr.GetPointeeType()->Desugar()) &&
      pointee->isObjCObjectType())
    return ast.getObjCObjectPointerType(pointee);
  // An Apple "blocks" pointer (`int (^)(int)`) wraps a function type but
  // must be a real clang BlockPointerType so it stays callable and prints
  // with `^` rather than `*`.
  if (llvm::isa<ct::BlockPointerType>(ptr))
    return ast.getBlockPointerType(pointee);
  return ast.getPointerType(pointee);
}

clang::QualType
ClangASTGenerator::GenerateReferenceType(TypeSystemClike &ts,
                                         ct::ReferenceType &ref) {
  clang::ASTContext &ast = m_ast;
  clang::QualType pointee = GenerateType(ts, *ref.GetPointeeType());
  if (pointee.isNull())
    return {};
  return ref.IsRValueReference() ? ast.getRValueReferenceType(pointee)
                                 : ast.getLValueReferenceType(pointee);
}

clang::QualType ClangASTGenerator::GenerateArrayType(TypeSystemClike &ts,
                                                     ct::ArrayType &arr) {
  clang::ASTContext &ast = m_ast;
  clang::QualType elem = GenerateType(ts, arr.GetElementType());
  if (elem.isNull())
    return {};
  std::optional<uint64_t> n = arr.GetNumElements();
  if (arr.IsVector() && n) {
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
ClangASTGenerator::GenerateTypedefType(TypeSystemClike &ts, ct::TypedefType &td,
                                       clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  clang::QualType underlying = GenerateType(ts, td.GetUnderlyingType());
  if (underlying.isNull())
    return {};
  llvm::StringRef name = unqualifiedName(td);
  auto *decl = clang::TypedefDecl::Create(
      ast, decl_ctx, clang::SourceLocation(), clang::SourceLocation(),
      &ast.Idents.get(name), ast.getTrivialTypeSourceInfo(underlying));
  decl->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, decl);
  return ast.getTypedefType(clang::ElaboratedTypeKeyword::None,
                            /*Qualifier=*/std::nullopt, decl);
}

clang::QualType
ClangASTGenerator::GenerateCVQualifiedType(TypeSystemClike &ts,
                                           ct::CVQualifiedType &cv) {
  clang::QualType underlying = GenerateType(ts, cv.GetUnderlyingType());
  if (underlying.isNull())
    return {};
  if (cv.IsConst())
    underlying.addConst();
  if (cv.IsVolatile())
    underlying.addVolatile();
  return underlying;
}

clang::QualType ClangASTGenerator::GeneratePtrAuthType(TypeSystemClike &ts,
                                                       ct::PtrAuthType &pa) {
  // Re-attach a PointerAuthQualifier (SignAndAuth, as for a source `__ptrauth`)
  // so codegen authenticates the pointer before use. Otherwise the type
  // collapses to an integer and e.g. calling a signed function pointer fails.
  clang::QualType underlying = GenerateType(ts, pa.GetUnderlyingType());
  if (underlying.isNull() || underlying.getPointerAuth())
    return underlying;
  clang::PointerAuthQualifier qual = clang::PointerAuthQualifier::Create(
      pa.GetKey(), pa.IsAddressDiscriminated(), pa.GetExtraDiscriminator(),
      clang::PointerAuthenticationMode::SignAndAuth,
      /*IsIsaPointer=*/false, /*AuthenticatesNullValues=*/false);
  return m_ast.getPointerAuthType(underlying, qual);
}

clang::QualType
ClangASTGenerator::GenerateEnumType(TypeSystemClike &ts, ct::EnumType &en,
                                    clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  // An enum always has an integer type backing it (`int` when the debug
  // info recorded none -- see Builder::CreateEnumType).
  clang::QualType integer = GenerateType(ts, en.GetUnderlyingType());
  if (integer.isNull())
    integer = ast.IntTy;

  auto *decl = clang::EnumDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  decl->setDeclContext(decl_ctx);
  llvm::StringRef name = unqualifiedName(en);
  if (!name.empty())
    decl->setDeclName(&ast.Idents.get(name));
  decl->setScoped(en.IsScoped());
  decl->setScopedUsingClassTag(en.IsScoped());
  decl->setFixed(false);
  decl->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, decl);
  decl->startDefinition();
  decl->setIntegerType(integer);

  // In C++, an enumerator's type is the enclosing enumeration type (not the
  // underlying integer type). This is what makes `+E::e` apply the enum's
  // integral promotion (via EnumDecl::getPromotionType) rather than leaving
  // the value at the underlying type. Mirror TypeSystemClang here.
  clang::QualType enum_qt = ast.getCanonicalTagType(decl);

  const bool is_signed = en.IsSigned();
  unsigned width = ast.getIntWidth(integer);
  for (const ct::Enumerator &e : en.GetEnumerators()) {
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

static clang::CallingConv ToClangCallingConv(ct::CallingConvention cc) {
  switch (cc) {
  case ct::CallingConvention::C:
    return clang::CC_C;
  case ct::CallingConvention::X86StdCall:
    return clang::CC_X86StdCall;
  case ct::CallingConvention::X86FastCall:
    return clang::CC_X86FastCall;
  case ct::CallingConvention::X86ThisCall:
    return clang::CC_X86ThisCall;
  case ct::CallingConvention::X86VectorCall:
    return clang::CC_X86VectorCall;
  case ct::CallingConvention::X86Pascal:
    return clang::CC_X86Pascal;
  case ct::CallingConvention::X86RegCall:
    return clang::CC_X86RegCall;
  case ct::CallingConvention::Win64:
    return clang::CC_Win64;
  case ct::CallingConvention::X86_64SysV:
    return clang::CC_X86_64SysV;
  }
  llvm_unreachable("unknown calling convention");
}

clang::QualType ClangASTGenerator::GenerateFunctionType(TypeSystemClike &ts,
                                                        ct::FunctionType &fn) {
  clang::ASTContext &ast = m_ast;
  clang::QualType ret = GenerateType(ts, *fn.GetReturnType());
  if (ret.isNull())
    return {};
  llvm::SmallVector<clang::QualType, 4> params;
  for (uint32_t i = 0; i < fn.GetNumParameters(); ++i) {
    clang::QualType p = GenerateType(ts, *fn.GetParameterAtIndex(i));
    if (p.isNull())
      return {};
    params.push_back(p);
  }
  clang::FunctionProtoType::ExtProtoInfo epi;
  epi.Variadic = fn.IsVariadic();
  epi.ExtInfo = epi.ExtInfo.withCallingConv(
      ToClangCallingConv(fn.GetCallingConvention()));
  return ast.getFunctionType(ret, params, epi);
}

clang::QualType ClangASTGenerator::GenerateComplexType(TypeSystemClike &ts,
                                                       ct::ComplexType &cx) {
  clang::QualType elem = GenerateType(ts, cx.GetElementType());
  if (elem.isNull())
    return {};
  return m_ast.getComplexType(elem);
}
