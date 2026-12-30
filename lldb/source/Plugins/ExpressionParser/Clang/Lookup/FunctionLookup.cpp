//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Target/StackFrame.h"
#include "lldb/Target/Target.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "llvm/ADT/StringSet.h"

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
      CompilerDeclContext fn_ctx = function->GetDeclContext();
      if (!fn_ctx || fn_ctx.GetName() != require_ns_name)
        continue;
    }
    Type *func_type = function->GetType();
    if (!func_type)
      continue;
    CompilerType func_clike_type = func_type->GetFullCompilerType();
    if (!func_clike_type || !func_clike_type.GetTypeSystem<TypeSystemClike>())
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
