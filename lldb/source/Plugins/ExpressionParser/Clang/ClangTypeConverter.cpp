//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangTypeConverter.h"

#include "ClangASTGenerator.h"

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"

using namespace lldb_private;
using namespace lldb;

ClangTypeConverter::ClangTypeConverter(ClangASTGenerator &generator,
                                       TypeSystemClike &target)
    : m_generator(generator), m_target(target), m_ast(generator.m_ast) {}

CompilerType ClangTypeConverter::Convert(clang::QualType qt) {
  if (qt.isNull())
    return {};

  // Types we generated (including cv-qualified variants) map back directly.
  bool found = false;
  if (CompilerType mapped = ConvertViaReverseMap(qt, found); found)
    return mapped;

  // Preserve cv-qualifiers the parser applied but that we didn't generate
  // ourselves (e.g. the `const` of the `const char *` parameter in a function
  // cast, or a `const` on a parser-defined typedef/record/builtin): map the
  // unqualified type and re-wrap it. Must run before the TypedefType/
  // BuiltinType checks below, both of which use qt->getAs<T>() -- that
  // desugars through (and so silently drops) any local qualifier.
  if (qt.hasLocalQualifiers()) {
    if (CompilerType inner = Convert(qt.getLocalUnqualifiedType()))
      return clike::Builder(m_target).CreateCVQualifiedType(
          inner, qt.isLocalConstQualified(), qt.isLocalVolatileQualified());
    return {};
  }

  // A typedef the parser defined itself (e.g. a persistent typedef, `typedef
  // int $bar`, written directly in the expression source) has no cpp
  // counterpart and so isn't in the reverse map. Rebuild an equivalent cpp
  // typedef aliasing the recursively-converted underlying type. Must be
  // checked before ConvertBuiltin below: qt->getAs<T>() desugars
  // through typedef sugar to find a T underneath (e.g. getAs<BuiltinType>() on
  // a `TypedefType` wrapping `int` succeeds), which would silently drop the
  // typedef and report the aliased type instead.
  if (const auto *tdt = qt->getAs<clang::TypedefType>())
    return ConvertTypedef(tdt);

  // Builtin types (int, unsigned long, bool, ...) the parser created on its own
  // -- e.g. the result type of `1 + 1`, a `sizeof` expression, or a cast -- are
  // never in the reverse map because we didn't generate them. Map them onto the
  // corresponding TypeSystemClike builtin so the result type can be sized.
  if (const auto *bt = qt->getAs<clang::BuiltinType>()) {
    if (CompilerType builtin = ConvertBuiltin(bt))
      return builtin;
  }

  // Simple derived types (a reference or pointer created by the parser itself,
  // e.g. the `T &` VarDecls we synthesize for locals or the result
  // synthesizer's pointer wrappers) aren't in the map. Reconstruct them.
  return ConvertDerived(qt);
}

CompilerType ClangTypeConverter::ConvertViaReverseMap(clang::QualType qt,
                                                      bool &found) {
  found = false;
  auto find = m_generator.m_reverse.find(qt.getAsOpaquePtr());
  // A typedef the user named through a qualifier (e.g. `GlobalTypedef::V`) is
  // sugared with a nested-name-specifier, so its own opaque pointer isn't the
  // bare `TypedefType` we registered. Before falling back to the canonical type
  // (which would lose the typedef and report the aliased type, e.g. `float`),
  // rebuild the bare typedef from the same decl -- the context uniques it, so
  // we get back the exact node we registered -- and look that up.
  if (find == m_generator.m_reverse.end()) {
    if (const auto *tdt = qt->getAs<clang::TypedefType>()) {
      clang::QualType bare =
          m_ast.getTypedefType(clang::ElaboratedTypeKeyword::None,
                               /*Qualifier=*/std::nullopt, tdt->getDecl());
      find = m_generator.m_reverse.find(bare.getAsOpaquePtr());
      // A TypedefType (bare, not through a nested-name-specifier) that isn't
      // itself in the map is a typedef the parser defined on its own (e.g. a
      // persistent typedef, `typedef int $bar`, or a plain `typedef int
      // MyInt;` written in the expression) and has no known cpp origin at
      // all. Falling through to the canonical-type lookup below would find
      // some unrelated cpp type that merely happens to share the same
      // canonical type (e.g. any `int` the generator already produced for
      // this expression) and silently return that instead, discarding the
      // typedef entirely. Bail out here so Convert()'s dedicated TypedefType
      // case (ConvertTypedef) rebuilds it as a proper cpp typedef instead.
      if (find == m_generator.m_reverse.end())
        return {};
    }
  }
  if (find == m_generator.m_reverse.end())
    find = m_generator.m_reverse.find(qt.getCanonicalType().getAsOpaquePtr());
  if (find == m_generator.m_reverse.end())
    return {};

  found = true;

  // Map the recovered type back into the TypeSystemClike that actually owns it
  // (the module it was parsed from), not always m_target (the scratch
  // TypeSystemClike that owns expression result/persistent types). A type that
  // merely passed through the expression unchanged (e.g. the plain
  // DeclRefExpr type of a local variable, or any record/field reachable from
  // it) still needs its completion state -- forward-decl-to-DIE map,
  // SymbolFile -- which lives on its owning module's TypeSystemClike; the
  // scratch TypeSystemClike has no SymbolFile of its own, so tagging the result
  // with it would silently make the type (and everything nested inside it,
  // e.g. a member whose own type is only discovered/completed for the first
  // time via this very access) permanently uncompletable. This does not
  // affect the lazy-completion contract: reusing the module's TypeSystemClike
  // does not force anything complete by itself, it just makes on-demand
  // completion (e.g. GetCompleteType, or a formatter's Cast()+child access)
  // possible when something actually asks for it, exactly as it would be had
  // the value never passed through the expression evaluator. Fall back to
  // m_target for a type the generator doesn't have a recorded owner for
  // (shouldn't normally happen for anything reachable via m_reverse, but stay
  // defensive).
  TypeSystemClike *owner = m_generator.m_type_owner.lookup(find->second);
  return (owner ? *owner : m_target).GetCompilerType(find->second);
}

CompilerType ClangTypeConverter::ConvertBuiltin(const clang::BuiltinType *bt) {
  lldb::BasicType basic = lldb::eBasicTypeInvalid;
  switch (bt->getKind()) {
  case clang::BuiltinType::Void:
    basic = lldb::eBasicTypeVoid;
    break;
  case clang::BuiltinType::Bool:
    basic = lldb::eBasicTypeBool;
    break;
  case clang::BuiltinType::Char_U:
  case clang::BuiltinType::Char_S:
    basic = lldb::eBasicTypeChar;
    break;
  case clang::BuiltinType::UChar:
    basic = lldb::eBasicTypeUnsignedChar;
    break;
  case clang::BuiltinType::SChar:
    basic = lldb::eBasicTypeSignedChar;
    break;
  case clang::BuiltinType::WChar_U:
  case clang::BuiltinType::WChar_S:
    basic = lldb::eBasicTypeWChar;
    break;
  case clang::BuiltinType::Char8:
    basic = lldb::eBasicTypeChar8;
    break;
  case clang::BuiltinType::Char16:
    basic = lldb::eBasicTypeChar16;
    break;
  case clang::BuiltinType::Char32:
    basic = lldb::eBasicTypeChar32;
    break;
  case clang::BuiltinType::Short:
    basic = lldb::eBasicTypeShort;
    break;
  case clang::BuiltinType::UShort:
    basic = lldb::eBasicTypeUnsignedShort;
    break;
  case clang::BuiltinType::Int:
    basic = lldb::eBasicTypeInt;
    break;
  case clang::BuiltinType::UInt:
    basic = lldb::eBasicTypeUnsignedInt;
    break;
  case clang::BuiltinType::Long:
    basic = lldb::eBasicTypeLong;
    break;
  case clang::BuiltinType::ULong:
    basic = lldb::eBasicTypeUnsignedLong;
    break;
  case clang::BuiltinType::LongLong:
    basic = lldb::eBasicTypeLongLong;
    break;
  case clang::BuiltinType::ULongLong:
    basic = lldb::eBasicTypeUnsignedLongLong;
    break;
  case clang::BuiltinType::Int128:
    basic = lldb::eBasicTypeInt128;
    break;
  case clang::BuiltinType::UInt128:
    basic = lldb::eBasicTypeUnsignedInt128;
    break;
  case clang::BuiltinType::Float:
    basic = lldb::eBasicTypeFloat;
    break;
  case clang::BuiltinType::Double:
    basic = lldb::eBasicTypeDouble;
    break;
  case clang::BuiltinType::LongDouble:
    basic = lldb::eBasicTypeLongDouble;
    break;
  default:
    break;
  }
  if (basic != lldb::eBasicTypeInvalid)
    return m_target.GetBasicTypeFromAST(basic);
  return {};
}

CompilerType ClangTypeConverter::ConvertTypedef(const clang::TypedefType *tdt) {
  clang::TypedefNameDecl *decl = tdt->getDecl();
  CompilerType underlying = Convert(decl->getUnderlyingType());
  if (!underlying)
    return {};
  clike::Builder builder(m_target);
  return builder.CreateTypedefType(builder.GetGlobalScope(), decl->getName(),
                                   underlying,
                                   builder.GetIdentifier(decl->getName()));
}

CompilerType ClangTypeConverter::ConvertDerived(clang::QualType qt) {
  if (qt->isReferenceType()) {
    if (CompilerType pointee = Convert(qt->getPointeeType()))
      return clike::Builder(m_target).CreateReferenceType(
          pointee, qt->isRValueReferenceType());
  } else if (qt->isPointerType()) {
    if (CompilerType pointee = Convert(qt->getPointeeType()))
      return clike::Builder(m_target).CreatePointerType(pointee);
  } else if (const clang::VectorType *vt = qt->getAs<clang::VectorType>()) {
    // A vector type (e.g. an ext_vector `float
    // __attribute__((ext_vector_type(4)))` or a vector-format reinterpretation
    // result). Rebuild it as a cpp vector array so it can be sized and
    // formatted as a vector.
    if (CompilerType element = Convert(vt->getElementType())) {
      return clike::Builder(m_target).CreateArrayType(
          element, vt->getNumElements(), /*is_vector=*/true);
    }
  } else if (const clang::ArrayType *at = m_ast.getAsArrayType(qt)) {
    // An array the parser formed (e.g. the `const char16_t[6]` result type of a
    // `u"hello"` string literal). Map the element type recursively and rebuild
    // the array so the result type can be sized. A constant array carries its
    // element count; an incomplete array (`char[]`) has no bound.
    if (CompilerType element = Convert(at->getElementType())) {
      std::optional<uint64_t> num_elements;
      if (const auto *cat = llvm::dyn_cast<clang::ConstantArrayType>(at))
        num_elements = cat->getSize().getZExtValue();
      return clike::Builder(m_target).CreateArrayType(element, num_elements);
    }
  }
  return {};
}
