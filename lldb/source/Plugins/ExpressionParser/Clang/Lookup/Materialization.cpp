//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "lldb/Expression/DiagnosticManager.h"
#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Symbol/Variable.h"
#include "lldb/Target/RegisterContext.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/Decl.h"
#include "llvm/Support/FormatVariadic.h"

using namespace lldb_private;
using namespace lldb;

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

  TypeFromUser user_type(type);

  // The expression result ($0, $1, ...) is materialized as a result variable in
  // the current expression's struct; the materializer wires up its storage.
  if (is_result && m_materializer) {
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

  // An explicitly-declared persistent variable ($foo = ...) lives in the
  // persistent expression state so it survives across expression evaluations.
  if (!m_persistent_vars)
    return false;

  // Reject a redefinition rather than silently shadowing the existing one.
  if (m_persistent_vars->GetVariable(name)) {
    if (m_diagnostics) {
      std::string msg =
          llvm::formatv("redefinition of persistent variable '{0}'", name)
              .str();
      m_diagnostics->AddDiagnostic(msg, lldb::eSeverityError,
                                   DiagnosticOrigin::eDiagnosticOriginLLDB);
    }
    return false;
  }

  auto *var = llvm::cast<ClangExpressionVariable>(
      m_persistent_vars
          ->CreatePersistentVariable(m_exe_ctx.GetBestExecutionContextScope(),
                                     name, user_type, m_byte_order,
                                     m_addr_byte_size)
          .get());

  var->m_frozen_sp->SetHasCompleteType();

  if (is_result)
    var->m_flags |= ClangExpressionVariable::EVNeedsFreezeDry;
  else
    // Explicitly-declared persistent variables should persist.
    var->m_flags |= ClangExpressionVariable::EVKeepInTarget;

  if (is_lvalue) {
    var->m_flags |= ClangExpressionVariable::EVIsProgramReference;
  } else {
    var->m_flags |= ClangExpressionVariable::EVIsLLDBAllocated;
    var->m_flags |= ClangExpressionVariable::EVNeedsAllocation;
  }

  if (m_keep_result_in_memory)
    var->m_flags |= ClangExpressionVariable::EVKeepInTarget;

  LLDB_LOG(log, "ClikeEDM: created persistent variable {0} with flags {1:x}",
           name, var->m_flags);

  var->EnableParserVars(GetParserID());
  var->GetParserVars(GetParserID())->m_named_decl = decl;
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
  // A persistent variable ($0, $foo, ...) lives in the persistent state rather
  // than in m_found_entities; look for it there.
  bool is_persistent_variable = false;
  if (!var && m_persistent_vars) {
    var = ClangExpressionVariable::FindVariableInList(*m_persistent_vars, decl,
                                                      GetParserID());
    is_persistent_variable = true;
  }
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
    if (is_persistent_variable) {
      lldb::ExpressionVariableSP var_sp(var->shared_from_this());
      member_offset =
          m_materializer->AddPersistentVariable(var_sp, nullptr, err);
    } else if (parser_vars->m_lldb_sym)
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
