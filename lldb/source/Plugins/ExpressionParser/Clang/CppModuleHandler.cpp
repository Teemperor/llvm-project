//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/ExpressionParser/Clang/CppModuleHandler.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclBase.h"

using namespace lldb_private;
using namespace clang;

NamespaceDecl *
CppModuleHandler::FindImportedNamespace(const DeclContext *parent_ctx,
                                        llvm::StringRef name) {
  ASTContext &ast = parent_ctx->getParentASTContext();
  IdentifierInfo &ident = ast.Idents.get(name);
  DeclarationName decl_name(&ident);
  auto *mutable_ctx = const_cast<DeclContext *>(parent_ctx);

  // A module's namespaces stay undeserialized until a real lookup, so
  // noload_lookup can miss them. A real lookup can reenter
  // ClikeExpressionDeclMap, so only do it when modules are enabled; then the
  // module's ASTReader is consulted first and the lookup never reaches us.
  if (ast.getLangOpts().Modules) {
    for (NamedDecl *decl : mutable_ctx->lookup(decl_name))
      if (auto *nsd = dyn_cast<NamespaceDecl>(decl))
        return nsd;
    return nullptr;
  }

  for (NamedDecl *decl : mutable_ctx->noload_lookup(decl_name))
    if (auto *nsd = dyn_cast<NamespaceDecl>(decl))
      return nsd;
  return nullptr;
}
