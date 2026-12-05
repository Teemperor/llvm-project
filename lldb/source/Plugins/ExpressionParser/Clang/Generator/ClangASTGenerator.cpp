//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"

using namespace lldb_private;
namespace ct = clike;

/// Record the clang type -> clike type mapping, keyed by the opaque QualType so
/// cv-qualified variants stay distinct and sugared types (e.g. `int32_t`) don't
/// claim their canonical type. Also record \p clike_type's owning \p ts.
static void noteReverse(llvm::DenseMap<void *, ct::Type *> &reverse,
                        llvm::DenseMap<ct::Type *, TypeSystemClike *> &owner,
                        TypeSystemClike &ts, clang::QualType qt,
                        ct::Type &clike_type) {
  if (qt.isNull())
    return;
  reverse[qt.getAsOpaquePtr()] = &clike_type;
  owner[&clike_type] = &ts;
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
  return GenerateType(*ts, *type);
}

clang::QualType ClangASTGenerator::GenerateType(TypeSystemClike &ts,
                                                ct::Type &clike_type) {
  // Return the cached translation if we already generated this type.
  auto cached = m_generated.find(&clike_type);
  if (cached != m_generated.end())
    return clang::QualType::getFromOpaquePtr(cached->second);

  Log *log = GetLog(LLDBLog::Expressions);
  clang::QualType result;

  // A named type (typedef/enum) is declared in the translation unit under its
  // unqualified spelling.
  clang::DeclContext *decl_ctx = m_ast.getTranslationUnitDecl();

  if (auto *ptr = llvm::dyn_cast<ct::PointerType>(&clike_type)) {
    result = GeneratePointerType(ts, *ptr);
  } else if (auto *ref = llvm::dyn_cast<ct::ReferenceType>(&clike_type)) {
    result = GenerateReferenceType(ts, *ref);
  } else if (auto *arr = llvm::dyn_cast<ct::ArrayType>(&clike_type)) {
    result = GenerateArrayType(ts, *arr);
  } else if (auto *td = llvm::dyn_cast<ct::TypedefType>(&clike_type)) {
    result = GenerateTypedefType(ts, *td, decl_ctx);
  } else if (auto *cv = llvm::dyn_cast<ct::CVQualifiedType>(&clike_type)) {
    result = GenerateCVQualifiedType(ts, *cv);
  } else if (auto *en = llvm::dyn_cast<ct::EnumType>(&clike_type)) {
    result = GenerateEnumType(ts, *en, decl_ctx);
  } else {
    result = GenerateBuiltin(clike_type);
  }

  if (result.isNull()) {
    LLDB_LOG(log, "ClangASTGenerator: failed to translate clike type '{0}'",
             clike_type.GetName());
    return {};
  }

  m_generated[&clike_type] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, clike_type);
  return result;
}
