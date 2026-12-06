//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclarationName.h"
#include "clang/Basic/Specifiers.h"

using namespace lldb_private;
namespace ct = clike;
using ct::Desugar;

void ClangASTGenerator::BuildParams(clang::FunctionDecl *func,
                                    clang::QualType function_qt,
                                    const clike::FunctionType *clike_fn) {
  const auto *proto = function_qt->getAs<clang::FunctionProtoType>();
  if (!proto)
    return;
  llvm::SmallVector<clang::ParmVarDecl *, 4> params;
  for (unsigned i = 0; i < proto->getNumParams(); ++i) {
    auto *param =
        clang::ParmVarDecl::CreateDeserialized(m_ast, clang::GlobalDeclID());
    param->setDeclContext(func);
    param->setType(proto->getParamType(i));
    param->setStorageClass(clang::SC_None);
    // Carry the parameter's declared name (if any) so clang diagnostics can
    // refer to it by name.
    if (clike_fn) {
      llvm::StringRef pname = clike_fn->GetParameterNameAtIndex(i);
      if (!pname.empty())
        param->setDeclName(&m_ast.Idents.get(pname));
    }
    params.push_back(param);
  }
  func->setParams(params);
}

clang::FunctionDecl *ClangASTGenerator::GenerateFunction(
    llvm::StringRef name, const CompilerType &function_clike_type,
    llvm::StringRef asm_label, bool is_extern_c) {
  GenerationGuard guard(*this);
  clang::QualType function_qt = Generate(function_clike_type);
  if (function_qt.isNull() || !function_qt->getAs<clang::FunctionProtoType>())
    return nullptr;
  clang::ASTContext &ast = m_ast;
  auto *clike_fn = llvm::dyn_cast_or_null<ct::FunctionType>(Desugar(
      TypeSystemClike::GetClikeType(function_clike_type.GetOpaqueQualType())));
  return BuildFunction(clang::DeclarationName(&ast.Idents.get(name)),
                       function_qt, asm_label, is_extern_c, clike_fn);
}

clang::FunctionDecl *
ClangASTGenerator::GenerateFunction(clang::DeclarationName name,
                                    const CompilerType &function_clike_type,
                                    llvm::StringRef asm_label) {
  GenerationGuard guard(*this);
  clang::QualType function_qt = Generate(function_clike_type);
  if (function_qt.isNull() || !function_qt->getAs<clang::FunctionProtoType>())
    return nullptr;
  auto *clike_fn = llvm::dyn_cast_or_null<ct::FunctionType>(Desugar(
      TypeSystemClike::GetClikeType(function_clike_type.GetOpaqueQualType())));
  return BuildFunction(name, function_qt, asm_label, /*is_extern_c=*/false,
                       clike_fn);
}

clang::FunctionDecl *
ClangASTGenerator::GenerateGenericFunction(llvm::StringRef name) {
  // Held while we synthesize (and add) the decl: adding a named decl to the
  // external-visible TU makes clang look that same name up again, which would
  // recurse forever without IsGenerating() set.
  GenerationGuard guard(*this);
  clang::ASTContext &ast = m_ast;
  // A variadic function returning `__unknown_anytype`, mirroring
  // NameSearchContext::AddGenericFunDecl for symbol-only callees. The
  // expression must cast the result to a concrete type; the JIT binds the
  // callee to the symbol's materialized address (no asm label).
  clang::FunctionProtoType::ExtProtoInfo epi;
  epi.Variadic = true;
  clang::QualType func_qt = ast.getFunctionType(
      ast.UnknownAnyTy, llvm::ArrayRef<clang::QualType>(), epi);
  return BuildFunction(clang::DeclarationName(&ast.Idents.get(name)), func_qt,
                       /*asm_label=*/{});
}

clang::DeclContext *ClangASTGenerator::GetOrCreateExternCContext() {
  clang::ASTContext &ast = m_ast;
  if (!m_extern_c_decl) {
    m_extern_c_decl = clang::LinkageSpecDecl::Create(
        ast, ast.getTranslationUnitDecl(), clang::SourceLocation(),
        clang::SourceLocation(), clang::LinkageSpecLanguageIDs::C,
        /*HasBraces=*/true);
    ast.getTranslationUnitDecl()->addDecl(m_extern_c_decl);
  }
  return m_extern_c_decl;
}

clang::FunctionDecl *
ClangASTGenerator::BuildFunction(clang::DeclarationName name,
                                 clang::QualType function_qt,
                                 llvm::StringRef asm_label, bool is_extern_c,
                                 const clike::FunctionType *clike_fn) {
  clang::ASTContext &ast = m_ast;
  clang::DeclContext *dc =
      is_extern_c ? GetOrCreateExternCContext() : ast.getTranslationUnitDecl();
  auto *fd =
      clang::FunctionDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  fd->setDeclContext(dc);
  fd->setDeclName(name);
  fd->setType(function_qt);
  fd->setStorageClass(clang::SC_Extern);
  fd->setConstexprKind(clang::ConstexprSpecKind::Unspecified);
  if (!asm_label.empty())
    fd->addAttr(clang::AsmLabelAttr::CreateImplicit(ast, asm_label));
  BuildParams(fd, function_qt, clike_fn);
  dc->addDecl(fd);
  return fd;
}
