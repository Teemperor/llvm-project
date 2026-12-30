//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "LookupInternal.h"
#include "Plugins/ExpressionParser/Clang/ClangModulesDeclVendor.h"
#include "Plugins/ExpressionParser/Clang/ClangPersistentVariables.h"
#include "Plugins/ExpressionParser/Clang/ClangTypeConverter.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/CompilerDecl.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/Symbol.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Target/StackFrame.h"
#include "lldb/Target/Target.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclarationName.h"
#include "clang/Basic/OperatorKinds.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/SaveAndRestore.h"

#include <algorithm>

using namespace lldb_private;
using namespace lldb;

bool ClikeExpressionDeclMap::LookupFunctions(
    const clang::DeclContext *dc, ConstString name, lldb::ModuleSP module,
    const CompilerDeclContext &scope,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls,
    llvm::StringSet<> *shared_seen, llvm::StringRef require_ns_name) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  SymbolContextList sc_list;
  ModuleFunctionSearchOptions options;
  options.include_inlines = false;
  options.include_symbols = true;
  if (scope.IsValid() && module && require_ns_name.empty()) {
    // A namespace-scoped lookup: restrict to functions declared in that
    // namespace, matching only the basename.
    module->FindFunctions(name, scope, lldb::eFunctionNameTypeBase, options,
                          sc_list);
  } else {
    target->GetImages().FindFunctions(
        name, lldb::eFunctionNameTypeFull | lldb::eFunctionNameTypeBase,
        options, sc_list);
  }

  // A file-local `static` function in the frame's CU hides same-signature
  // functions from other CUs, so order those first for the signature dedup
  // below.
  std::vector<SymbolContext> ordered(sc_list.begin(), sc_list.end());
  if (!scope.IsValid()) {
    if (StackFrame *frame = m_exe_ctx.GetFramePtr()) {
      SymbolContext frame_sc =
          frame->GetSymbolContext(lldb::eSymbolContextCompUnit);
      if (CompileUnit *frame_cu = frame_sc.comp_unit)
        std::stable_sort(
            ordered.begin(), ordered.end(),
            [frame_cu](const SymbolContext &a, const SymbolContext &b) {
              return (a.comp_unit == frame_cu) && (b.comp_unit != frame_cu);
            });
    }
  }

  clang::ASTContext &ast = *m_ast_context;
  bool added = false;
  // FindFunctions can return the same function several times, and distinct
  // functions can share a signature (e.g. a `static` function in several CUs).
  // Identical FunctionDecls would make the call ambiguous, so dedup by
  // signature. A shared set lets an inner scope's overload hide an outer one.
  llvm::StringSet<> local_seen;
  llvm::StringSet<> &seen_signatures = shared_seen ? *shared_seen : local_seen;
  for (const SymbolContext &sc : ordered) {
    Function *function = sc.function;
    if (!function)
      continue;
    // When restricting to a named namespace (the lumping fallback), keep only
    // functions whose immediate enclosing namespace has that basename, e.g.
    // `A::B::func` for `require_ns_name == "B"`.
    if (!require_ns_name.empty()) {
      const clike::Namespace *fn_ns =
          GetFunctionNamespace(function->GetDeclContext());
      if (!fn_ns || fn_ns->GetName().GetName() != require_ns_name)
        continue;
    }
    Type *func_type = function->GetType();
    if (!func_type)
      continue;
    CompilerType func_clike_type = func_type->GetFullCompilerType();
    auto ts = func_clike_type.GetTypeSystem<TypeSystemClike>();
    if (!ts)
      continue;
    // Some symbol files also index member functions by their base name. These
    // are found via their class instead.
    if (ts->GetOwningClassForFunction(function->GetBlock(true)))
      continue;

    if (!seen_signatures.insert(func_clike_type.GetTypeName()).second)
      continue;

    // The same target function can be reached by more than one lookup for a
    // single call (ordinary unqualified lookup plus argument-dependent lookup);
    // reuse the FunctionDecl generated the first time so the two lookups do not
    // produce two identical-signature decls (which clang reports as ambiguous).
    if (clang::FunctionDecl *cached =
            m_generated_functions.lookup(function->GetID())) {
      decls.push_back(cached);
      added = true;
      continue;
    }

    // Build the asm label the JIT resolves the call through.
    ConstString mangled = function->GetMangled().GetMangledName();
    if (!mangled)
      mangled = function->GetMangled().GetDemangledName();
    lldb::user_id_t module_id =
        sc.module_sp ? sc.module_sp->GetID() : LLDB_INVALID_UID;
    std::string label =
        FunctionCallLabel{/*discriminator=*/{}, module_id, function->GetID(),
                          mangled.GetStringRef()}
            .toString();

    if (clang::FunctionDecl *fd = GetGenerator().GenerateFunction(
            name.GetStringRef(), func_clike_type, label)) {
      // Register the decl before placing it: placing it makes clang look the
      // name up again, and that reentrant lookup must reuse this decl rather
      // than create an identical one.
      m_generated_functions[function->GetID()] = fd;
      // A namespace-scoped function must live in the namespace decl so its
      // (mangled) qualified name is correct and clang finds it there.
      if (dc && dc != ast.getTranslationUnitDecl()) {
        fd->setDeclContext(const_cast<clang::DeclContext *>(dc));
        const_cast<clang::DeclContext *>(dc)->addDecl(fd);
      }
      decls.push_back(fd);
      added = true;
    }
  }
  return added;
}

bool ClikeExpressionDeclMap::LookupModuleFunctions(
    ConstString name, llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  auto *persistent = llvm::dyn_cast_or_null<ClangPersistentVariables>(
      target->GetPersistentExpressionStateForLanguage(eLanguageTypeC));
  if (!persistent)
    return false;
  std::shared_ptr<ClangModulesDeclVendor> vendor =
      persistent->GetClangModulesDeclVendor();
  if (!vendor)
    return false;

  std::vector<CompilerDecl> found;
  if (!vendor->FindDecls(name, /*append=*/false, /*max_matches=*/UINT32_MAX,
                         found))
    return false;

  TypeSystemClike *scratch = GetScratchClike(target);
  if (!scratch)
    return false;

  // The call is lowered through the target symbol (like LookupSymbolFunction);
  // a module function with no loadable symbol can't be called.
  const Symbol *symbol = FindCallableSymbol(name);
  if (!symbol)
    return false;

  bool added = false;
  llvm::StringSet<> seen_signatures;
  for (const CompilerDecl &cd : found) {
    auto *fn = llvm::dyn_cast_or_null<clang::FunctionDecl>(
        static_cast<clang::Decl *>(cd.GetOpaqueDecl()));
    if (!fn)
      continue;
    // Translate the module's clang FunctionDecl type back into a clike
    // FunctionType. The type lives in the vendor's own ASTContext, so drive the
    // converter over that context (its reconstruction paths query layout/sugar
    // there); the reconstructed type is owned by the scratch TypeSystemClike.
    ClangTypeConverter converter(GetGenerator(), *scratch,
                                 &fn->getASTContext());
    CompilerType func_clike_type = converter.Convert(fn->getType());
    if (!func_clike_type)
      continue;

    // Distinct overloads must stay distinct, but FindDecls / redeclarations can
    // surface the same signature twice; dedup so clang doesn't see an ambiguous
    // set.
    if (!seen_signatures.insert(func_clike_type.GetTypeName()).second)
      continue;

    clang::FunctionDecl *fd = GetGenerator().GenerateFunction(
        name.GetStringRef(), func_clike_type, /*asm_label=*/{},
        /*is_extern_c=*/fn->isExternC());
    if (!fd)
      continue;
    BindFunctionDeclToSymbol(fd, *symbol);
    decls.push_back(fd);
    added = true;
  }
  return added;
}

bool ClikeExpressionDeclMap::LookupOperatorFunctions(
    const clang::DeclContext *dc, clang::DeclarationName name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls,
    const clang::NamespaceDecl *scope_ns) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Guard against the reentrant operator lookup clang runs while we add a
  // generated operator decl into its external-visible namespace below.
  llvm::SaveAndRestore<bool> resolving(m_resolving_operators, true);

  // Reconstruct the `operator<X>` spelling used by debug info. Word operators
  // need a space (`operator new`).
  clang::OverloadedOperatorKind oo = name.getCXXOverloadedOperator();
  llvm::StringRef spelling_ref(clang::getOperatorSpelling(oo));
  const char *sep = llvm::isAlpha(spelling_ref.front()) ? " " : "";
  ConstString search_name((llvm::Twine("operator") + sep + spelling_ref).str());

  SymbolContextList sc_list;
  ModuleFunctionSearchOptions options;
  options.include_inlines = false;
  options.include_symbols = true;
  target->GetImages().FindFunctions(
      search_name, lldb::eFunctionNameTypeFull | lldb::eFunctionNameTypeBase,
      options, sc_list);

  bool added = false;
  for (const SymbolContext &sc : sc_list) {
    Function *function = sc.function;
    if (!function)
      continue;
    Type *func_type = function->GetType();
    if (!func_type)
      continue;
    CompilerType func_clike_type = func_type->GetFullCompilerType();
    auto ts = func_clike_type.GetTypeSystem<TypeSystemClike>();
    if (!ts)
      continue;
    // Some symbol files also index member functions by their base name. These
    // are found via their class instead.
    if (ts->GetOwningClassForFunction(function->GetBlock(true)))
      continue;

    // A qualified lookup (`A::operator<`) must only surface operators that
    // actually live in the requested namespace; skip any operator declared
    // elsewhere (including global scope).
    clang::DeclContext *op_dc = GetOperatorDeclContext(*function);
    if (scope_ns && op_dc != static_cast<const clang::DeclContext *>(scope_ns))
      continue;

    // Build the asm label the JIT resolves the call through.
    ConstString mangled = function->GetMangled().GetMangledName();
    if (!mangled)
      mangled = function->GetMangled().GetDemangledName();
    lldb::user_id_t module_id =
        sc.module_sp ? sc.module_sp->GetID() : LLDB_INVALID_UID;
    std::string label =
        FunctionCallLabel{/*discriminator=*/{}, module_id, function->GetID(),
                          mangled.GetStringRef()}
            .toString();

    // Name the generated decl with the operator DeclarationName so operator
    // syntax (`a == b`) and the explicit `operator==(a, b)` spelling both bind
    // to it during overload resolution.
    clang::FunctionDecl *fd =
        GetGenerator().GenerateFunction(name, func_clike_type, label);
    if (!fd)
      continue;

    // Place a namespace-scoped operator (e.g. `A::operator<`) in its namespace
    // so ADL finds it for `b < b`, and so it gets the right mangled name.
    if (op_dc && op_dc != m_ast_context->getTranslationUnitDecl()) {
      m_ast_context->getTranslationUnitDecl()->removeDecl(fd);
      fd->setDeclContext(op_dc);
      fd->setLexicalDeclContext(op_dc);
      op_dc->addDecl(fd);
    }
    decls.push_back(fd);
    added = true;
  }
  return added;
}

clang::DeclContext *
ClikeExpressionDeclMap::GetOperatorDeclContext(Function &function) {
  // A free operator declared directly at global scope has no enclosing
  // TypeSystemClike namespace; keep it at translation-unit scope.
  const clike::Namespace *clike_ns =
      GetFunctionNamespace(function.GetDeclContext());
  if (!clike_ns)
    return nullptr;
  return GetGenerator().GetDeclContextForNamespace(clike_ns);
}
