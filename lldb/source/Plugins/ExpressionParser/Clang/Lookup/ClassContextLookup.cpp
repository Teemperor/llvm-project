//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "Plugins/Language/ObjC/ObjCLanguage.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Expression/ExpressionVariable.h"
#include "lldb/Symbol/Block.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/Variable.h"
#include "lldb/Symbol/VariableList.h"
#include "lldb/Target/StackFrame.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"
#include "lldb/ValueObject/ValueObjectVariable.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/DeclarationName.h"

using namespace lldb_private;
using namespace lldb;

/// The type of the object an expression is evaluated against: the context
/// object, or the pointee of the frame's `this`. Returns an invalid type if
/// there is none.
CompilerType ClikeExpressionDeclMap::GetLldbClassType() {
  // For a context-object evaluation, `this` is the context object, so
  // unqualified names resolve to its members. Mirrors
  // ClangExpressionDeclMap::LookUpLldbClass.
  if (m_ctx_obj) {
    // `this` is bound to the context object's address. A computed rvalue has
    // none, so fail like ClangExpressionDeclMap does when `AddressOf` fails.
    Status status;
    lldb::ValueObjectSP ctx_obj_ptr = m_ctx_obj->AddressOf(status);
    if (!ctx_obj_ptr || status.Fail())
      return CompilerType();
    return m_ctx_obj->GetCompilerType();
  }

  StackFrame *frame = m_exe_ctx.GetFramePtr();
  if (!frame)
    return CompilerType();

  // The enclosing method's object type is the pointee of the frame's `this`.
  VariableListSP vars = frame->GetInScopeVariableList(true);
  VariableSP this_var =
      vars ? vars->FindVariable(ConstString("this")) : VariableSP();
  if (!this_var)
    return CompilerType();
  Type *this_type = this_var->GetType();
  if (!this_type)
    return CompilerType();
  CompilerType class_clike_type =
      this_type->GetForwardCompilerType().GetPointeeType();

  // In a lambda that captured `this`, use the class of the captured `this`
  // member (`__this` for CodeView) rather than the closure type.
  if (ValueObjectSP this_valobj =
          ValueObjectVariable::Create(frame, this_var)) {
    ValueObjectSP captured = this_valobj->GetChildMemberWithName("this");
    if (!captured)
      captured = this_valobj->GetChildMemberWithName("__this");
    if (captured) {
      CompilerType captured_pointee =
          captured->GetCompilerType().GetPointeeType();
      if (captured_pointee)
        class_clike_type = captured_pointee;
    }
  }
  return class_clike_type;
}

/// Declare `void $__lldb_expr(void *)` in \p record so the wrapper's
/// out-of-line `$__lldb_class::$__lldb_expr` definition has a matching
/// declaration (and thus an implicit `this`). Mirror the cv-qualifiers of the
/// frame's actual method so the implicit `this` is `const`/`volatile` too.
static void AddLldbExprMethod(clang::ASTContext &ast,
                              clang::CXXRecordDecl *record, bool this_is_const,
                              bool this_is_volatile) {
  clang::FunctionProtoType::ExtProtoInfo epi;
  if (this_is_const || this_is_volatile) {
    clang::Qualifiers quals = epi.TypeQuals;
    if (this_is_const)
      quals.addConst();
    if (this_is_volatile)
      quals.addVolatile();
    epi.TypeQuals = quals;
  }
  clang::QualType param_types[] = {ast.VoidPtrTy};
  clang::QualType method_qt = ast.getFunctionType(ast.VoidTy, param_types, epi);
  auto *method =
      clang::CXXMethodDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  method->setDeclContext(record);
  method->setDeclName(&ast.Idents.get("$__lldb_expr"));
  method->setType(method_qt);
  method->setStorageClass(clang::SC_None);
  method->setConstexprKind(clang::ConstexprSpecKind::Unspecified);
  method->setAccess(clang::AS_public);
  method->addAttr(clang::UsedAttr::CreateImplicit(ast));
  auto *param =
      clang::ParmVarDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  param->setDeclContext(method);
  param->setType(ast.VoidPtrTy);
  param->setStorageClass(clang::SC_None);
  method->setParams({param});
  record->addDecl(method);
}

void ClikeExpressionDeclMap::LookUpLldbClass(
    clang::DeclarationName name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  CompilerType class_clike_type = GetLldbClassType();
  if (!class_clike_type || !class_clike_type.GetTypeSystem<TypeSystemClike>())
    return;

  // The injected `$__lldb_expr` method must have the cv-qualifiers of the
  // frame's `this` so overload resolution and const checks work. Strip them
  // from the class type itself.
  bool this_is_const = false;
  bool this_is_volatile = false;
  // `--c++-ignore-context-qualifiers` drops the method's cv-qualifiers so
  // members can be mutated; the wrapper's out-of-line definition is then
  // emitted unqualified too (see ClangExpressionSourceCode), so keep them in
  // sync here.
  if (!m_ignore_context_qualifiers) {
    unsigned quals = class_clike_type.GetTypeQualifiers();
    this_is_const = (quals & 0x1) != 0;
    this_is_volatile = (quals & 0x4) != 0;
  }
  class_clike_type =
      class_clike_type.GetTypeSystem<TypeSystemClike>()->GetCompilerType(
          TypeSystemClike::GetClikeType(class_clike_type.GetOpaqueQualType())
              ->StripCVQualifiers());

  clang::QualType class_qt = GetGenerator().Generate(class_clike_type);
  if (class_qt.isNull())
    return;

  clang::ASTContext &ast = *m_ast_context;

  // Only records can host the injected method. For other context objects only
  // emit the typedef, so the wrapper fails to compile like it does with
  // TypeSystemClang.
  auto *record = class_qt->getAsCXXRecordDecl();
  if (record) {
    // Make sure members are available for unqualified lookup.
    GetGenerator().CompleteRecord(record);
    // A record with no definition anywhere (e.g. -flimit-debug-info) stays a
    // forward declaration, and adding a member to it asserts. Skip the method
    // so the wrapper fails with an "incomplete type" error, like
    // ClangExpressionDeclMap::AddContextClassType.
    if (!record->hasDefinition()) {
      LLDB_LOG(GetLog(LLDBLog::Expressions),
               "ClikeEDM: $__lldb_class type {0} has no definition; not "
               "injecting $__lldb_expr",
               record->getQualifiedNameAsString());
      record = nullptr;
    }
  }
  if (record)
    AddLldbExprMethod(ast, record, this_is_const, this_is_volatile);

  // Provide the `$__lldb_class` typedef the wrapper names.
  clang::TypeSourceInfo *ti = ast.getTrivialTypeSourceInfo(class_qt);
  auto *td = clang::TypedefDecl::Create(
      ast, ast.getTranslationUnitDecl(), clang::SourceLocation(),
      clang::SourceLocation(), name.getAsIdentifierInfo(), ti);
  decls.push_back(td);
}

void ClikeExpressionDeclMap::LookUpLldbObjCClass(
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  CompilerType class_clike_type;

  // For a context-object evaluation, use the object's interface so the injected
  // method's `self` has its type.
  if (m_ctx_obj) {
    // A computed rvalue has no live address to bind `self` to; refuse so the
    // wrapper fails to compile rather than silently evaluating.
    Status status;
    lldb::ValueObjectSP ctx_obj_ptr = m_ctx_obj->AddressOf(status);
    if (!ctx_obj_ptr || status.Fail())
      return;
    // The context object is the ObjC object itself; its type is the interface
    // (or a pointer to it). Take the pointee when it is a pointer.
    CompilerType ctx_type = m_ctx_obj->GetCompilerType();
    class_clike_type =
        ctx_type.IsPointerType(nullptr) ? ctx_type.GetPointeeType() : ctx_type;
  } else {
    StackFrame *frame = m_exe_ctx.GetFramePtr();
    if (!frame)
      return;

    // In a class method `self` is a `Class`, so the interface can't be
    // recovered from it. Look it up by the name in `+[Class sel]` instead,
    // which also handles classes only known to the ObjC runtime.
    SymbolContext sym_ctx =
        frame->GetSymbolContext(lldb::eSymbolContextFunction);
    llvm::StringRef fname = sym_ctx.function
                                ? sym_ctx.function->GetName().GetStringRef()
                                : llvm::StringRef();
    std::optional<ObjCLanguage::ObjCMethodName> method_name =
        ObjCLanguage::ObjCMethodName::Create(fname, /*strict=*/true);
    if (method_name && method_name->IsClassMethod()) {
      llvm::StringRef class_name = method_name->GetClassName();
      if (class_name.empty())
        return;
      llvm::SmallVector<clang::NamedDecl *, 1> type_decls;
      if (!LookupType(m_ast_context->getTranslationUnitDecl(),
                      ConstString(class_name), /*module=*/nullptr,
                      CompilerDeclContext(), type_decls))
        return;
      for (clang::NamedDecl *type_decl : type_decls) {
        if (auto *iface_decl =
                llvm::dyn_cast<clang::ObjCInterfaceDecl>(type_decl)) {
          decls.push_back(iface_decl);
          return;
        }
      }
      return;
    }

    // In an instance method the interface is the pointee of `self`, so
    // unqualified ivar names resolve as accesses on `self`.
    VariableListSP vars = frame->GetInScopeVariableList(true);
    VariableSP self_var =
        vars ? vars->FindVariable(ConstString("self")) : VariableSP();
    if (!self_var)
      return;
    Type *self_type = self_var->GetType();
    if (!self_type)
      return;

    CompilerType self_clike_type = self_type->GetForwardCompilerType();
    // `self` is a pointer to the interface (an ObjC object pointer); the class
    // is its pointee.
    class_clike_type = self_clike_type.GetPointeeType();
  }
  if (!class_clike_type || !class_clike_type.GetTypeSystem<TypeSystemClike>())
    return;

  clang::QualType class_qt = GetGenerator().Generate(class_clike_type);
  if (class_qt.isNull())
    return;

  // The generated type for an ObjCInterfaceType is an ObjCInterfaceType (an
  // ObjCObjectType); pull out its ObjCInterfaceDecl and make its ivars
  // available for unqualified lookup through `self`.
  clang::ObjCInterfaceDecl *iface_decl = nullptr;
  if (const auto *obj_type = class_qt->getAs<clang::ObjCObjectType>())
    iface_decl = obj_type->getInterface();
  if (!iface_decl)
    return;
  GetGenerator().CompleteObjCInterface(iface_decl);

  // Hand clang the real interface decl as the answer for `$__lldb_objc_class`.
  // The wrapper declares `@interface $__lldb_objc_class (...)`; clang tolerates
  // the returned interface carrying its true name (e.g. `A`), mirroring the
  // legacy NameSearchContext::AddTypeDecl ObjC path.
  decls.push_back(iface_decl);
}

bool ClikeExpressionDeclMap::LookupInFrameClass(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  StackFrame *frame = m_exe_ctx.GetFramePtr();
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!frame || !target)
    return false;

  SymbolContext sc = frame->GetSymbolContext(lldb::eSymbolContextFunction |
                                             lldb::eSymbolContextBlock);
  Block *function_block = sc.GetFunctionBlock();
  if (!function_block || !sc.module_sp)
    return false;

  auto ts_or_err =
      sc.module_sp->GetTypeSystemForLanguage(lldb::eLanguageTypeC_plus_plus);
  if (!ts_or_err) {
    llvm::consumeError(ts_or_err.takeError());
    return false;
  }
  auto *ts = llvm::dyn_cast_or_null<TypeSystemClike>(ts_or_err->get());
  if (!ts)
    return false;

  // The class the frame function is a member of (if any). Derived from the
  // function itself, so this also covers static member functions (no `this`).
  CompilerType class_type = ts->GetOwningClassForFunction(*function_block);
  if (!class_type)
    return false;

  // A static data member of `Class` is emitted as a global whose qualified name
  // is `Class::member` (e.g. `A<int>::s_a`). Build that spelling to match it.
  std::string class_name = class_type.GetTypeName();
  if (class_name.empty())
    return false;
  std::string qualified = class_name;
  qualified += "::";
  qualified += name.GetStringRef();
  ConstString qualified_name(qualified);

  VariableList vars;
  target->GetImages().FindGlobalVariables(name, -1, vars);
  for (size_t i = 0, e = vars.GetSize(); i != e; ++i) {
    VariableSP var = vars.GetVariableAtIndex(i);
    // Only a static data member of exactly this class (matched by its
    // fully-qualified name) resolves for an unqualified reference here.
    if (!var || !var->IsStaticMember() || var->GetName() != qualified_name)
      continue;
    if (var->GetUnqualifiedName() != name)
      continue;

    Type *var_type = var->GetType();
    if (!var_type)
      continue;
    CompilerType var_clike_type = var_type->GetFullCompilerType();
    if (!var_clike_type || !var_clike_type.GetTypeSystem<TypeSystemClike>())
      continue;

    clang::QualType qt = GetGenerator().Generate(var_clike_type);
    if (qt.isNull()) {
      LLDB_LOG(
          log,
          "ClikeEDM: couldn't generate a parser type for static member {0}",
          qualified_name);
      continue;
    }

    // Represented by a reference to its storage (unless already a reference),
    // like the global-variable path, so the materializer binds it to the
    // member's load address.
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
