//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "ClangTypeConverter.h"

#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Symbol/Symbol.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Target/Process.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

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

void ClikeExpressionDeclMap::InstallCodeGenerator(
    clang::ASTConsumer *code_gen) {
  m_code_gen = code_gen;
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

bool ClikeExpressionDeclMap::AddPersistentVariable(const clang::NamedDecl *decl,
                                                   std::string name,
                                                   TypeFromParser type,
                                                   bool is_result,
                                                   bool is_lvalue) {
  Log *log = GetLog(LLDBLog::Expressions);

  // `type` was produced by WrapType, so it is already a TypeSystemClike type
  // living in the scratch TypeSystemClike.
  if (!type) {
    LLDB_LOG(log, "ClikeEDM: persistent variable type couldn't be mapped to a "
                  "TypeSystemClike type");
    return false;
  }

  if (!is_result || !m_materializer)
    return false;

  // The expression result ($0, $1, ...) is materialized as a result variable in
  // the current expression's struct; the materializer wires up its storage.
  TypeFromUser user_type(type);
  Status err;
  uint32_t offset = m_materializer->AddResultVariable(
      user_type, is_lvalue, m_keep_result_in_memory, m_result_delegate, err);
  if (!err.Success()) {
    LLDB_LOG(log, "ClikeEDM: couldn't add result variable: {0}",
             err.AsCString());
    return false;
  }

  auto *var = new ClangExpressionVariable(
      m_exe_ctx.GetBestExecutionContextScope(), name, user_type, m_byte_order,
      m_addr_byte_size);
  m_found_entities.AddNewlyConstructedVariable(var);
  var->EnableParserVars(GetParserID());
  var->GetParserVars(GetParserID())->m_named_decl = decl;
  var->EnableJITVars(GetParserID());
  var->GetJITVars(GetParserID())->m_offset = offset;
  return true;
}

bool ClikeExpressionDeclMap::AddValueToStruct(const clang::NamedDecl *decl,
                                              ConstString name,
                                              llvm::Value *value, size_t size,
                                              lldb::offset_t alignment) {
  m_struct_laid_out = false;

  if (ClangExpressionVariable::FindVariableInList(m_struct_members, decl,
                                                  GetParserID()))
    return true;

  ClangExpressionVariable *var = ClangExpressionVariable::FindVariableInList(
      m_found_entities, decl, GetParserID());
  if (!var)
    return false;

  ClangExpressionVariable::ParserVars *parser_vars =
      var->GetParserVars(GetParserID());
  parser_vars->m_llvm_value = value;

  var->EnableJITVars(GetParserID());
  ClangExpressionVariable::JITVars *jit_vars = var->GetJITVars(GetParserID());
  jit_vars->m_alignment = alignment;
  jit_vars->m_size = size;

  m_struct_members.AddVariable(var->shared_from_this());

  if (m_materializer) {
    Status err;
    uint32_t member_offset = 0;
    if (parser_vars->m_lldb_sym)
      member_offset = m_materializer->AddSymbol(*parser_vars->m_lldb_sym, err);
    else if (const RegisterInfo *reg_info = var->GetRegisterInfo())
      member_offset = m_materializer->AddRegister(*reg_info, err);
    else if (parser_vars->m_lldb_var)
      member_offset = m_materializer->AddVariable(parser_vars->m_lldb_var, err);
    else if (parser_vars->m_lldb_valobj_provider)
      member_offset = m_materializer->AddValueObject(
          name, parser_vars->m_lldb_valobj_provider, err);
    if (!err.Success())
      return false;
    jit_vars->m_offset = member_offset;
  }
  return true;
}

bool ClikeExpressionDeclMap::DoStructLayout() {
  if (m_struct_laid_out)
    return true;
  if (!m_materializer)
    return false;
  m_struct_alignment = m_materializer->GetStructAlignment();
  m_struct_size = m_materializer->GetStructByteSize();
  m_struct_laid_out = true;
  return true;
}

bool ClikeExpressionDeclMap::GetStructInfo(uint32_t &num_elements, size_t &size,
                                           lldb::offset_t &alignment) {
  if (!m_struct_laid_out)
    return false;
  num_elements = m_struct_members.GetSize();
  size = m_struct_size;
  alignment = m_struct_alignment;
  return true;
}

bool ClikeExpressionDeclMap::GetStructElement(const clang::NamedDecl *&decl,
                                              llvm::Value *&value,
                                              lldb::offset_t &offset,
                                              std::string &name,
                                              uint32_t index) {
  if (!m_struct_laid_out || index >= m_struct_members.GetSize())
    return false;

  ExpressionVariableSP member_sp(m_struct_members.GetVariableAtIndex(index));
  if (!member_sp)
    return false;

  auto *var = llvm::cast<ClangExpressionVariable>(member_sp.get());
  ClangExpressionVariable::ParserVars *parser_vars =
      var->GetParserVars(GetParserID());
  ClangExpressionVariable::JITVars *jit_vars = var->GetJITVars(GetParserID());
  if (!parser_vars || !jit_vars)
    return false;

  decl = parser_vars->m_named_decl;
  value = parser_vars->m_llvm_value;
  offset = jit_vars->m_offset;
  name = member_sp->GetName().str();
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
  return LLDB_INVALID_ADDRESS;
}
