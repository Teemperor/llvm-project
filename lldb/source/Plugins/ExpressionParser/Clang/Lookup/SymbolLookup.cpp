//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "Plugins/LanguageRuntime/ObjC/ObjCLanguageRuntime.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Expression/DiagnosticManager.h"
#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/Symbol.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Target/Process.h"
#include "lldb/Target/StackFrame.h"
#include "lldb/Target/Target.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"

using namespace lldb_private;
using namespace lldb;

bool ClikeExpressionDeclMap::LookupSymbolFunction(
    ConstString name, llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  const Symbol *symbol = FindCallableSymbol(name);
  if (!symbol)
    return false;

  clang::FunctionDecl *fd =
      GetGenerator().GenerateGenericFunction(name.GetStringRef());
  BindFunctionDeclToSymbol(fd, *symbol);
  decls.push_back(fd);
  return true;
}

const Symbol *ClikeExpressionDeclMap::FindCallableSymbol(ConstString name) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return nullptr;

  // Search for a function by name including symbol-table entries; only matches
  // that are symbol-only (no debug-info Function) are of interest.
  SymbolContextList sc_list;
  ModuleFunctionSearchOptions options;
  options.include_inlines = false;
  options.include_symbols = true;
  target->GetImages().FindFunctions(
      name, lldb::eFunctionNameTypeFull | lldb::eFunctionNameTypeBase, options,
      sc_list);

  // Prefer an external symbol over a file-local one, matching the legacy
  // ClangExpressionDeclMap. Resolve re-exported symbols to their target.
  const Symbol *extern_symbol = nullptr;
  const Symbol *non_extern_symbol = nullptr;
  for (const SymbolContext &sc : sc_list) {
    // Skip anything backed by debug info: that path is handled by
    // LookupFunctions and must not be shadowed by a bare symbol here.
    if (sc.function)
      continue;
    Symbol *symbol = sc.symbol;
    if (!symbol)
      continue;
    if (symbol->GetType() == eSymbolTypeReExported) {
      symbol = symbol->ResolveReExportedSymbol(*target);
      if (!symbol)
        continue;
    }
    // Only code (or indirect/resolver) symbols are callable.
    switch (symbol->GetType()) {
    case eSymbolTypeCode:
    case eSymbolTypeResolver:
      break;
    default:
      continue;
    }
    if (symbol->IsExternal())
      extern_symbol = symbol;
    else
      non_extern_symbol = symbol;
  }

  return extern_symbol ? extern_symbol : non_extern_symbol;
}

void ClikeExpressionDeclMap::BindFunctionDeclToSymbol(clang::FunctionDecl *fd,
                                                      const Symbol &symbol) {
  // Bind the decl to the symbol so the materializer resolves the callee to the
  // symbol's load address (the decl carries no asm label).
  auto *entity = new ClangExpressionVariable(
      m_exe_ctx.GetBestExecutionContextScope(), m_byte_order, m_addr_byte_size);
  m_found_entities.AddNewlyConstructedVariable(entity);
  entity->EnableParserVars(GetParserID());
  ClangExpressionVariable::ParserVars *pv =
      entity->GetParserVars(GetParserID());
  pv->m_named_decl = fd;
  pv->m_llvm_value = nullptr;
  pv->m_lldb_sym = &symbol;
}

bool ClikeExpressionDeclMap::LookupGlobalDataSymbol(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Seed the symbol context with the frame's module so a symbol in the current
  // module wins over same-named ones elsewhere, like ClangExpressionDeclMap.
  SymbolContext sym_ctx;
  sym_ctx.target_sp = target->shared_from_this();
  if (StackFrame *frame = m_exe_ctx.GetFramePtr()) {
    SymbolContext frame_sc =
        frame->GetSymbolContext(lldb::eSymbolContextModule);
    sym_ctx.module_sp = frame_sc.module_sp;
  }

  Status error;
  const Symbol *symbol = sym_ctx.FindBestGlobalDataSymbol(name, error);
  // FindBestGlobalDataSymbol reports an ambiguity (e.g. "Multiple internal
  // symbols found") through `error`; surface it as a parser diagnostic so the
  // expression fails with that message rather than an "undeclared identifier".
  if (!error.Success() && m_diagnostics)
    m_diagnostics->AddDiagnostic(error.AsCString(), lldb::eSeverityError,
                                 DiagnosticOrigin::eDiagnosticOriginLLDB);
  if (!symbol)
    return false;

  // A bare data symbol has no debug type; model it as `void *&` (a reference to
  // pointer-sized storage) so the materializer can bind the decl to the
  // symbol's load address, mirroring the legacy AddOneGenericVariable path.
  clang::QualType void_ptr_ref = m_ast_context->getLValueReferenceType(
      m_ast_context->getPointerType(m_ast_context->VoidTy));

  auto *vd = clang::VarDecl::Create(
      *m_ast_context, const_cast<clang::DeclContext *>(dc),
      clang::SourceLocation(), clang::SourceLocation(),
      &m_ast_context->Idents.get(name.GetStringRef()), void_ptr_ref, nullptr,
      clang::SC_Static);
  decls.push_back(vd);

  auto *entity = new ClangExpressionVariable(
      m_exe_ctx.GetBestExecutionContextScope(), m_byte_order, m_addr_byte_size);
  m_found_entities.AddNewlyConstructedVariable(entity);
  entity->EnableParserVars(GetParserID());
  ClangExpressionVariable::ParserVars *pv =
      entity->GetParserVars(GetParserID());
  pv->m_named_decl = vd;
  pv->m_llvm_value = nullptr;
  pv->m_lldb_sym = symbol;
  // The decl is a reference type, so its value is the storage's address.
  entity->m_flags |= ClangExpressionVariable::EVTypeIsReference;
  return true;
}

lldb::addr_t ClikeExpressionDeclMap::GetSymbolAddress(ConstString name,
                                                      lldb::SymbolType type) {
  if (!m_target)
    return LLDB_INVALID_ADDRESS;

  SymbolContextList sc_list;
  m_target->GetImages().FindSymbolsWithNameAndType(name, type, sc_list);
  for (const SymbolContext &sc : sc_list) {
    if (sc.symbol) {
      Address addr = sc.symbol->GetAddress();
      lldb::addr_t load_addr = addr.GetLoadAddress(m_target.get());
      if (load_addr != LLDB_INVALID_ADDRESS)
        return load_addr;
    }
  }
  // Without a symbol table entry (e.g. stripped binary with a dSYM), ask the
  // ObjC runtime, which can resolve ivar offset symbols from class metadata.
  // Mirrors ClangExpressionDeclMap::GetSymbolAddress.
  if (lldb::ProcessSP process_sp = m_exe_ctx.GetProcessSP()) {
    if (ObjCLanguageRuntime *runtime = ObjCLanguageRuntime::Get(*process_sp)) {
      lldb::addr_t runtime_addr = runtime->LookupRuntimeSymbol(name);
      if (runtime_addr != LLDB_INVALID_ADDRESS)
        return runtime_addr;
    }
  }
  return LLDB_INVALID_ADDRESS;
}
