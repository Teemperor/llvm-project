//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "Plugins/ExpressionParser/Clang/ClangTypeConverter.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Target/Process.h"
#include "lldb/Target/Target.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclarationName.h"
#include "clang/Sema/ExternalSemaSource.h"

using namespace lldb_private;
using namespace lldb;

/// clang::ExternalSemaSource proxy that forwards to a ClikeExpressionDeclMap.
/// Mirrors ClangASTSource's proxy: the parser's ASTContext owns the source, so
/// the state-holding decl map is kept separate.
namespace {
class ClikeASTSourceProxy : public clang::ExternalSemaSource {
public:
  explicit ClikeASTSourceProxy(ClikeExpressionDeclMap &map) : m_map(map) {}

  bool FindExternalVisibleDeclsByName(
      const clang::DeclContext *dc, clang::DeclarationName name,
      const clang::DeclContext *original_dc) override {
    llvm::SmallVector<clang::NamedDecl *, 4> decls;
    m_map.FindExternalVisibleDecls(dc, name, decls);
    if (decls.empty()) {
      SetNoExternalVisibleDeclsForName(dc, name);
      return false;
    }
    SetExternalVisibleDeclsForName(dc, name, decls);
    return true;
  }

  void StartTranslationUnit(clang::ASTConsumer *) override {
    m_map.StartTranslationUnit();
  }

private:
  ClikeExpressionDeclMap &m_map;
};
} // namespace

ClikeExpressionDeclMap::ClikeExpressionDeclMap(
    bool keep_result_in_memory,
    Materializer::PersistentVariableDelegate *result_delegate,
    const lldb::TargetSP &target)
    : m_target(target), m_result_delegate(result_delegate),
      m_keep_result_in_memory(keep_result_in_memory) {}

ClikeExpressionDeclMap::~ClikeExpressionDeclMap() = default;

void ClikeExpressionDeclMap::InstallASTContext(clang::ASTContext &ast) {
  m_ast_context = &ast;
}

/// The scratch TypeSystemClike that owns result/persistent types.
static TypeSystemClike *GetScratchClike(Target *target) {
  if (!target)
    return nullptr;
  auto ts_or_err =
      target->GetScratchTypeSystemForLanguage(eLanguageTypeC_plus_plus);
  if (!ts_or_err) {
    llvm::consumeError(ts_or_err.takeError());
    return nullptr;
  }
  return llvm::dyn_cast_or_null<TypeSystemClike>(ts_or_err->get());
}

bool ClikeExpressionDeclMap::WillParse(ExecutionContext &exe_ctx,
                                       Materializer *materializer) {
  m_exe_ctx = exe_ctx;
  m_materializer = materializer;

  Target *target = exe_ctx.GetTargetPtr();
  if (target) {
    Process *process = exe_ctx.GetProcessPtr();
    if (process) {
      m_byte_order = process->GetByteOrder();
      m_addr_byte_size = process->GetAddressByteSize();
    } else {
      m_byte_order = target->GetArchitecture().GetByteOrder();
      m_addr_byte_size = target->GetArchitecture().GetAddressByteSize();
    }
  }
  return true;
}

void ClikeExpressionDeclMap::DidParse() {
  for (size_t i = 0, e = m_found_entities.GetSize(); i != e; ++i) {
    if (ExpressionVariableSP var_sp = m_found_entities.GetVariableAtIndex(i))
      llvm::cast<ClangExpressionVariable>(var_sp.get())
          ->DisableParserVars(GetParserID());
  }
}

void ClikeExpressionDeclMap::InstallDiagnosticManager(
    DiagnosticManager &diag_manager) {
  m_diagnostics = &diag_manager;
}

llvm::IntrusiveRefCntPtr<clang::ExternalASTSource>
ClikeExpressionDeclMap::CreateProxy() {
  return llvm::makeIntrusiveRefCnt<ClikeASTSourceProxy>(*this);
}

CompilerType ClikeExpressionDeclMap::WrapType(clang::QualType qt) {
  if (qt.isNull())
    return {};
  TypeSystemClike *scratch = GetScratchClike(m_exe_ctx.GetTargetPtr());
  if (!scratch)
    return {};
  return ClangTypeConverter(*scratch).Convert(qt);
}

void ClikeExpressionDeclMap::StartTranslationUnit() {
  if (!m_ast_context)
    return;
  m_ast_context->getTranslationUnitDecl()->setHasExternalVisibleStorage();
  m_ast_context->getTranslationUnitDecl()->setHasExternalLexicalStorage();
}

bool ClikeExpressionDeclMap::FindExternalVisibleDecls(
    const clang::DeclContext *dc, clang::DeclarationName name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  // Nothing outside of the expression itself can be referenced yet.
  return false;
}
