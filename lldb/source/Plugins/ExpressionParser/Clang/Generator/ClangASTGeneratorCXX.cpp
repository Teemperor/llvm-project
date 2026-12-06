//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

using namespace lldb_private;
namespace ct = clike;

void ClangASTGenerator::RegisterNamespace(const ct::Namespace &clike_ns,
                                          clang::NamespaceDecl *clang_ns) {
  m_namespaces[&clike_ns] = clang_ns;
}

clang::NamespaceDecl *
ClangASTGenerator::GetRegisteredNamespace(const ct::Namespace &clike_ns) const {
  auto it = m_namespaces.find(&clike_ns);
  return it != m_namespaces.end() ? it->second : nullptr;
}

const ct::Namespace *ClangASTGenerator::GetNamespaceForDecl(
    const clang::NamespaceDecl *clang_ns) const {
  auto it = m_namespace_decls.find(clang_ns);
  return it != m_namespace_decls.end() ? it->second : nullptr;
}

clang::DeclContext *
ClangASTGenerator::GetDeclContextForNamespace(const ct::Namespace *clike_ns) {
  if (!clike_ns)
    return m_ast.getTranslationUnitDecl();

  auto it = m_namespaces.find(clike_ns);
  if (it != m_namespaces.end())
    return clang::Decl::castToDeclContext(it->second);

  // Materialize the enclosing namespace chain, so a namespace-scoped type isn't
  // put in the translation unit where a lookup of `::Foo` would wrongly find
  // it.
  clang::DeclContext *parent =
      GetDeclContextForNamespace(clike_ns->GetParent());
  clang::IdentifierInfo *ident = nullptr;
  if (!clike_ns->IsAnonymous())
    ident = &m_ast.Idents.get(clike_ns->GetName().GetName());

  auto *nsd = clang::NamespaceDecl::Create(
      m_ast, parent, clike_ns->IsInline(), clang::SourceLocation(),
      clang::SourceLocation(), ident, /*PrevDecl=*/nullptr, /*Nested=*/false);
  // Without external visible storage, qualified lookups like `A::operator<`
  // find nothing, as such members are only resolved lazily through the decl
  // map.
  clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
  parent->addDecl(nsd);
  RegisterNamespace(*clike_ns, nsd);
  m_namespace_decls[nsd] = clike_ns;
  return clang::Decl::castToDeclContext(nsd);
}

clang::NamedDecl *
ClangASTGenerator::LookupNestedType(const clang::RecordDecl *record_decl,
                                    llvm::StringRef name) {
  GenerationGuard guard(*this);
  auto it = m_records.find(record_decl);
  if (it == m_records.end())
    return nullptr;
  RecordInfo &info = *it->second;

  // Reuse a nested type we already resolved and parented into this record.
  if (auto cached = info.nested_types.find(name);
      cached != info.nested_types.end())
    return cached->second;

  ct::RecordType *rec = info.clike_record;
  TypeSystemClike &ts = *info.ts;
  // Make sure the record's members (including nested types) have been parsed
  // from debug info.
  ts.GetCompilerType(rec).GetCompleteType();

  ct::Type *nested = rec->GetNestedTypeWithName(name);
  if (!nested)
    return nullptr;

  // The nested decl is normally already in this record, but not if it was
  // generated via a same-named record (see m_records_by_name), so re-parent it.
  // Generation only creates a forward declaration, so this can't recurse.
  clang::QualType nested_qt = GenerateType(ts, *nested);
  if (nested_qt.isNull())
    return nullptr;
  clang::NamedDecl *nested_decl = nullptr;
  // Check for a typedef first, as getAs<TagType>() sees through a typedef
  // aliasing a record and the lookup must return the TypedefDecl.
  if (const auto *tdt = nested_qt->getAs<clang::TypedefType>())
    nested_decl = tdt->getDecl();
  else if (const auto *tt = nested_qt->getAs<clang::TagType>())
    nested_decl = tt->getDecl();
  if (!nested_decl)
    return nullptr;

  auto *decl = const_cast<clang::CXXRecordDecl *>(info.clang_decl);
  if (!decl->containsDecl(nested_decl)) {
    if (auto *old_ctx = nested_decl->getLexicalDeclContext();
        old_ctx && old_ctx->containsDecl(nested_decl))
      old_ctx->removeDecl(nested_decl);
    nested_decl->setDeclContext(decl);
    nested_decl->setLexicalDeclContext(decl);
    nested_decl->setAccess(clang::AS_public);
    decl->addDecl(nested_decl);
  }
  info.nested_types[name] = nested_decl;
  return nested_decl;
}
