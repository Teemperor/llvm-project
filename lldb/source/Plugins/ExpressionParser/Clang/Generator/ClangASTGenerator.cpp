//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "ClangASTGeneratorInternal.h"
#include "Plugins/TypeSystem/Clike/C/ElaboratedType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"

using namespace lldb_private;
namespace ct = clike;

clang::DeclContext *
ClangASTGenerator::GetDeclContextFor(TypeSystemClike &ts,
                                     const ct::DeclarationContext &clike_ctx) {
  if (llvm::isa<ct::GlobalScope>(clike_ctx))
    return m_ast.getTranslationUnitDecl();
  if (const auto *ns = llvm::dyn_cast<ct::Namespace>(&clike_ctx))
    return GetDeclContextForNamespace(ns);
  if (const auto *record = llvm::dyn_cast<ct::RecordType>(&clike_ctx)) {
    // Generating the record only forward-declares it, so this doesn't complete
    // the record (and can't recurse through a self-referential nested type).
    clang::QualType record_qt =
        GenerateType(ts, const_cast<ct::RecordType &>(*record));
    // Only nest the type in a record decl we generated (and thus complete),
    // not e.g. in a record decl of an imported C++ module.
    if (const auto *rt = record_qt.isNull()
                             ? nullptr
                             : record_qt->getAs<clang::RecordType>())
      if (auto *rd = llvm::dyn_cast<clang::CXXRecordDecl>(rt->getDecl());
          rd && m_records.count(rd))
        return rd;
  }
  return m_ast.getTranslationUnitDecl();
}

void ClangASTGenerator::AddDeclToContext(clang::DeclContext *decl_ctx,
                                         clang::Decl *decl) {
  auto *record = llvm::dyn_cast<clang::CXXRecordDecl>(decl_ctx);
  if (!record) {
    decl_ctx->addDecl(decl);
    return;
  }
  if (!record->hasDefinition()) {
    m_pending_nested_decls[record].push_back(decl);
    return;
  }
  AddNestedDecl(record, decl);
}

void ClangASTGenerator::AddNestedDecl(clang::CXXRecordDecl *record,
                                      clang::Decl *decl) {
  // A generated record has external visible storage (see PopulateRecord), and
  // addDecl would query the external source for the name of \p decl, which
  // resolves nested types via LookupNestedType -- and thus would generate the
  // type \p decl is being generated for a second time (it is not cached yet).
  record->addDeclInternal(decl);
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
  // This is the type directly requested by the expression parser, so build a
  // full template specialization decl for it if it is a template-id (needed for
  // template-id name lookup). Everything reached transitively from here stays
  // lazy (build_template_spec defaults to false).
  return GenerateType(*ts, *type, /*build_template_spec=*/true);
}

clang::QualType ClangASTGenerator::GenerateType(TypeSystemClike &ts,
                                                ct::Type &clike_type,
                                                bool build_template_spec) {
  // Return the cached translation if we already generated this type.
  auto cached = m_generated.find(&clike_type);
  if (cached != m_generated.end())
    return clang::QualType::getFromOpaquePtr(cached->second);

  Log *log = GetLog(LLDBLog::Expressions);
  clang::QualType result;

  // Place named types in the NamespaceDecl or CXXRecordDecl matching their
  // clike declaration context, so they mangle correctly and qualified lookups
  // resolve. They are declared under their unqualified name.
  clang::DeclContext *decl_ctx =
      GetDeclContextFor(ts, clike_type.GetDeclContext());

  // Objective-C interfaces and records register the type they generate
  // themselves.
  if (auto *iface = llvm::dyn_cast<ct::ObjCInterfaceType>(&clike_type))
    return GenerateObjCInterfaceType(ts, *iface, decl_ctx);
  if (auto *rec = llvm::dyn_cast<ct::RecordType>(&clike_type))
    return GenerateRecordType(ts, *rec, decl_ctx, build_template_spec);

  if (auto *ptr = llvm::dyn_cast<ct::PointerType>(&clike_type)) {
    result = GeneratePointerType(ts, *ptr);
  } else if (auto *ref = llvm::dyn_cast<ct::ReferenceType>(&clike_type)) {
    result = GenerateReferenceType(ts, *ref);
  } else if (auto *arr = llvm::dyn_cast<ct::ArrayType>(&clike_type)) {
    result = GenerateArrayType(ts, *arr);
  } else if (auto *td = llvm::dyn_cast<ct::TypedefType>(&clike_type)) {
    // DWARF describes `id` as a typedef of `objc_object *`, but clang's ObjC
    // semantics (implicit conversions, message sends) only apply to the builtin
    // `id`. `Class` and `SEL` stay typedefs, as mapping them breaks
    // reverse-mapping the `_cmd`/`self` locals.
    if (m_ast.getLangOpts().ObjC && unqualifiedName(*td) == "id")
      return m_ast.getObjCIdType();
    result = GenerateTypedefType(ts, *td, decl_ctx);
  } else if (auto *cv = llvm::dyn_cast<ct::CVQualifiedType>(&clike_type)) {
    result = GenerateCVQualifiedType(ts, *cv);
  } else if (auto *pa = llvm::dyn_cast<ct::PtrAuthType>(&clike_type)) {
    result = GeneratePtrAuthType(ts, *pa);
  } else if (auto *elab = llvm::dyn_cast<ct::ElaboratedType>(&clike_type)) {
    // ElaboratedType is display sugar that is transparent to codegen.
    result = GenerateType(ts, elab->GetUnderlyingType());
  } else if (auto *en = llvm::dyn_cast<ct::EnumType>(&clike_type)) {
    result = GenerateEnumType(ts, *en, decl_ctx);
  } else if (auto *fn = llvm::dyn_cast<ct::FunctionType>(&clike_type)) {
    result = GenerateFunctionType(ts, *fn);
  } else if (auto *cx = llvm::dyn_cast<ct::ComplexType>(&clike_type)) {
    result = GenerateComplexType(ts, *cx);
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

void ClangASTGenerator::EnsureComplete(clang::QualType qt) {
  if (qt.isNull())
    return;
  // Peel array element types (embedded by value); pointers/references stop the
  // recursion because they only need a forward declaration.
  const clang::Type *type = qt.getCanonicalType().getTypePtr();
  while (const clang::ArrayType *at =
             m_ast.getAsArrayType(clang::QualType(type, 0)))
    type = at->getElementType().getCanonicalType().getTypePtr();
  if (auto *rd = type->getAsCXXRecordDecl()) {
    CompleteRecord(rd);
    // Records embedded by value must be complete for clang's layout, so give
    // one with no definition anywhere (e.g. due to -flimit-debug-info) an empty
    // one, like SetDeclIsForcefullyCompleted. A complete clike record means we
    // re-entered while populating it, so leave it alone.
    auto info_it = m_records.find(rd);
    if (info_it != m_records.end() && !rd->isCompleteDefinition() &&
        !info_it->second->clike_record->IsComplete()) {
      auto *mrd = const_cast<clang::CXXRecordDecl *>(rd);
      mrd->startDefinition();
      mrd->completeDefinition();
      mrd->setHasExternalLexicalStorage(false);
      mrd->setHasExternalVisibleStorage(false);
    }
  }
}
