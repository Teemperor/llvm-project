//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "LookupInternal.h"
#include "Plugins/ExpressionParser/Clang/ClangExpressionUtil.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/Variable.h"
#include "lldb/Symbol/VariableList.h"
#include "lldb/Target/RegisterContext.h"
#include "lldb/Target/StackFrame.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"
#include "lldb/ValueObject/ValueObjectVariable.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"

using namespace lldb_private;
using namespace lldb;

/// Whether a variable declared in \p var_ctx can be named unqualified from the
/// global scope, i.e. it is at most nested in inline or anonymous namespaces.
static bool IsReachableFromGlobalScope(const CompilerDeclContext &var_ctx) {
  if (!var_ctx.IsValid())
    return true;
  for (const clike::DeclarationContext *ctx =
           TypeSystemClike::GetDeclarationContext(
               var_ctx.GetOpaqueDeclContext());
       ctx; ctx = ctx->GetParent()) {
    const auto *ns = llvm::dyn_cast<clike::Namespace>(ctx);
    if (!ns || (!ns->IsInline() && !ns->IsAnonymous()))
      return false;
  }
  return true;
}

void ClikeExpressionDeclMap::CreateLocalVarsNamespace(
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  clang::ASTContext &ast = *m_ast_context;
  auto *tu = ast.getTranslationUnitDecl();
  auto *nsd = clang::NamespaceDecl::Create(
      ast, tu, /*Inline=*/false, clang::SourceLocation(),
      clang::SourceLocation(), &ast.Idents.get("$__lldb_local_vars"),
      /*PrevDecl=*/nullptr, /*Nested=*/false);
  // Members (the local variables) are provided on demand.
  clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
  decls.push_back(nsd);
}

bool ClikeExpressionDeclMap::LookupLocalVariable(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  StackFrame *frame = m_exe_ctx.GetFramePtr();
  if (!frame)
    return false;

  VariableListSP vars = frame->GetInScopeVariableList(true);
  if (!vars)
    return false;

  for (size_t i = 0, e = vars->GetSize(); i != e; ++i) {
    VariableSP var = vars->GetVariableAtIndex(i);
    if (!var || var->GetName() != name)
      continue;

    Type *var_type = var->GetType();
    if (!var_type)
      return false;
    CompilerType var_clike_type = var_type->GetFullCompilerType();
    if (!var_clike_type)
      return false;

    clang::QualType qt = GetGenerator().Generate(var_clike_type);
    if (qt.isNull()) {
      LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for {0}", name);
      return false;
    }

    // Locals are represented by a reference to their storage (matching the
    // legacy Clang path), unless the variable is itself a reference.
    clang::QualType var_qt =
        qt->isReferenceType() ? qt : m_ast_context->getLValueReferenceType(qt);

    auto *vd = clang::VarDecl::Create(
        *m_ast_context, const_cast<clang::DeclContext *>(dc),
        clang::SourceLocation(), clang::SourceLocation(),
        name.GetCString() ? &m_ast_context->Idents.get(name.GetStringRef())
                          : nullptr,
        var_qt, nullptr, clang::SC_Static);
    decls.push_back(vd);

    ValueObjectSP valobj = ValueObjectVariable::Create(frame, var);
    auto *entity = new ClangExpressionVariable(valobj);
    m_found_entities.AddNewlyConstructedVariable(entity);
    entity->EnableParserVars(GetParserID());
    ClangExpressionVariable::ParserVars *pv =
        entity->GetParserVars(GetParserID());
    pv->m_named_decl = vd;
    pv->m_llvm_value = nullptr;
    pv->m_lldb_var = var;
    if (var_qt->isReferenceType())
      entity->m_flags |= ClangExpressionVariable::EVTypeIsReference;
    return true;
  }

  // No local matched. Lambda captures are also exposed as locals, so look them
  // up as members of the closure object, like ClangExpressionDeclMap.
  auto find_capture = [](ConstString varname, StackFrame *f) -> ValueObjectSP {
    if (auto lambda = ClangExpressionUtil::GetLambdaValueObject(f))
      return lambda->GetChildMemberWithName(varname);
    return nullptr;
  };
  if (ValueObjectSP capture = find_capture(name, frame)) {
    CompilerType capture_type = capture->GetCompilerType();
    if (!capture_type || !capture_type.GetTypeSystem<TypeSystemClike>())
      return false;
    clang::QualType qt = GetGenerator().Generate(capture_type);
    if (qt.isNull()) {
      LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for capture {0}",
               name);
      return false;
    }
    clang::QualType var_qt =
        qt->isReferenceType() ? qt : m_ast_context->getLValueReferenceType(qt);
    auto *vd = clang::VarDecl::Create(
        *m_ast_context, const_cast<clang::DeclContext *>(dc),
        clang::SourceLocation(), clang::SourceLocation(),
        &m_ast_context->Idents.get(name.GetStringRef()), var_qt, nullptr,
        clang::SC_Static);
    decls.push_back(vd);

    auto *entity = new ClangExpressionVariable(capture);
    m_found_entities.AddNewlyConstructedVariable(entity);
    entity->EnableParserVars(GetParserID());
    ClangExpressionVariable::ParserVars *pv =
        entity->GetParserVars(GetParserID());
    pv->m_named_decl = vd;
    pv->m_llvm_value = nullptr;
    pv->m_lldb_valobj_provider = std::move(find_capture);
    if (var_qt->isReferenceType())
      entity->m_flags |= ClangExpressionVariable::EVTypeIsReference;
    return true;
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupGlobalVariable(
    const clang::DeclContext *dc, ConstString name, lldb::ModuleSP module,
    const CompilerDeclContext &scope,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Search for a global (or file-static) variable by name, either restricted to
  // a namespace (in one module) or across the whole target.
  VariableList vars;
  if (scope.IsValid() && module)
    module->FindGlobalVariables(name, scope, -1, vars);
  else
    target->GetImages().FindGlobalVariables(name, -1, vars);

  for (size_t i = 0, e = vars.GetSize(); i != e; ++i) {
    VariableSP var = vars.GetVariableAtIndex(i);
    // A namespace-scoped variable reports its fully-qualified name (e.g.
    // "A::B::j") from GetName(); compare the unqualified spelling.
    if (!var || (var->GetName() != name && var->GetUnqualifiedName() != name))
      continue;

    // An unqualified global lookup must not let a namespace-scoped `NN::a`
    // shadow `::a`, but FindGlobalVariables doesn't filter by scope.
    if (!scope.IsValid()) {
      // A static class member like `A::a` reports a global decl context but
      // isn't reachable as `a` or `::a`.
      if (var->IsStaticMember())
        continue;
      if (!IsReachableFromGlobalScope(var->GetDeclContext()))
        continue;
    }

    Type *var_type = var->GetType();
    if (!var_type)
      continue;
    CompilerType var_clike_type = var_type->GetFullCompilerType();
    // Only handle variables whose type is described by a TypeSystemClike; other
    // language plugins own their own decl-map path.
    if (!var_clike_type || !var_clike_type.GetTypeSystem<TypeSystemClike>())
      continue;

    clang::QualType qt = GetGenerator().Generate(var_clike_type);
    if (qt.isNull()) {
      LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for global {0}",
               name);
      continue;
    }

    // Like locals, globals are represented by a reference to their storage
    // (unless the variable is itself a reference), so the materializer can bind
    // the decl to the variable's load address.
    clang::QualType var_qt =
        qt->isReferenceType() ? qt : m_ast_context->getLValueReferenceType(qt);

    auto *vd = clang::VarDecl::Create(
        *m_ast_context, const_cast<clang::DeclContext *>(dc),
        clang::SourceLocation(), clang::SourceLocation(),
        &m_ast_context->Idents.get(name.GetStringRef()), var_qt, nullptr,
        clang::SC_Static);
    decls.push_back(vd);

    ValueObjectSP valobj = ValueObjectVariable::Create(
        m_exe_ctx.GetBestExecutionContextScope(), var);
    auto *entity = new ClangExpressionVariable(valobj);
    m_found_entities.AddNewlyConstructedVariable(entity);
    entity->EnableParserVars(GetParserID());
    ClangExpressionVariable::ParserVars *pv =
        entity->GetParserVars(GetParserID());
    pv->m_named_decl = vd;
    pv->m_llvm_value = nullptr;
    pv->m_lldb_var = var;
    if (var_qt->isReferenceType())
      entity->m_flags |= ClangExpressionVariable::EVTypeIsReference;
    return true;
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupPersistentVariable(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  if (!m_persistent_vars)
    return false;

  lldb::ExpressionVariableSP pvar_sp = m_persistent_vars->GetVariable(name);
  if (!pvar_sp)
    return false;
  auto *pvar = llvm::dyn_cast<ClangExpressionVariable>(pvar_sp.get());
  if (!pvar)
    return false;

  CompilerType pvar_type = pvar->GetCompilerType();
  if (!pvar_type || !pvar_type.GetTypeSystem<TypeSystemClike>())
    return false;

  clang::QualType qt = GetGenerator().Generate(pvar_type);
  if (qt.isNull()) {
    LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for pvar {0}",
             name);
    return false;
  }

  // Persistent variables are referenced through their storage, so hand out a
  // reference-typed VarDecl (unless the variable is itself a reference).
  clang::QualType var_qt =
      qt->isReferenceType() ? qt : m_ast_context->getLValueReferenceType(qt);
  auto *vd = clang::VarDecl::Create(
      *m_ast_context, const_cast<clang::DeclContext *>(dc),
      clang::SourceLocation(), clang::SourceLocation(),
      &m_ast_context->Idents.get(name.GetStringRef()), var_qt, nullptr,
      clang::SC_Static);
  decls.push_back(vd);

  // Bind the persistent variable (which lives in the persistent state, not in
  // m_found_entities) to this decl.
  pvar->EnableParserVars(GetParserID());
  ClangExpressionVariable::ParserVars *parser_vars =
      pvar->GetParserVars(GetParserID());
  parser_vars->m_named_decl = vd;
  parser_vars->m_llvm_value = nullptr;
  parser_vars->m_lldb_value.Clear();
  return true;
}

bool ClikeExpressionDeclMap::LookupRegister(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);

  RegisterContext *reg_ctx = m_exe_ctx.GetRegisterContext();
  if (!reg_ctx)
    return false;

  assert(name.GetStringRef().starts_with("$"));
  llvm::StringRef reg_name = name.GetStringRef().substr(1);

  const RegisterInfo *reg_info = reg_ctx->GetRegisterInfoByName(reg_name);
  if (!reg_info)
    return false;

  TypeSystemClike *scratch = GetScratchClike(m_exe_ctx.GetTargetPtr());
  if (!scratch)
    return false;

  CompilerType clike_type = scratch->GetBuiltinTypeForEncodingAndBitSize(
      reg_info->encoding, reg_info->byte_size * 8);
  if (!clike_type) {
    LLDB_LOG(log, "ClikeEDM: couldn't get a builtin type for register {0}",
             reg_info->name);
    return false;
  }

  clang::QualType qt = GetGenerator().Generate(clike_type);
  if (qt.isNull()) {
    LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for register {0}",
             reg_info->name);
    return false;
  }

  auto *vd = clang::VarDecl::Create(
      *m_ast_context, const_cast<clang::DeclContext *>(dc),
      clang::SourceLocation(), clang::SourceLocation(),
      &m_ast_context->Idents.get(name.GetStringRef()), qt, nullptr,
      clang::SC_Static);
  decls.push_back(vd);

  auto *entity = new ClangExpressionVariable(
      m_exe_ctx.GetBestExecutionContextScope(), m_byte_order, m_addr_byte_size);
  m_found_entities.AddNewlyConstructedVariable(entity);
  entity->SetName(name.GetString());
  entity->SetRegisterInfo(reg_info);
  entity->EnableParserVars(GetParserID());
  ClangExpressionVariable::ParserVars *parser_vars =
      entity->GetParserVars(GetParserID());
  parser_vars->m_named_decl = vd;
  parser_vars->m_llvm_value = nullptr;
  parser_vars->m_lldb_value.Clear();
  entity->m_flags |= ClangExpressionVariable::EVBareRegister;

  LLDB_LOG(log, "ClikeEDM: Added register {0}", reg_info->name);
  return true;
}
