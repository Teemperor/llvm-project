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

#include "clang/AST/Decl.h"
#include "llvm/ADT/StringSet.h"

using namespace lldb_private;
using namespace lldb;

bool ClikeExpressionDeclMap::LookupFunctions(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  SymbolContextList sc_list;
  ModuleFunctionSearchOptions options;
  options.include_inlines = false;
  options.include_symbols = true;
  target->GetImages().FindFunctions(
      name, lldb::eFunctionNameTypeFull | lldb::eFunctionNameTypeBase, options,
      sc_list);

  // A target-wide search can return, alongside a global `::func()`, a
  // file-local `static func()` from another translation unit that has the same
  // signature. In C++ a file-static function in the current translation unit
  // hides the global one, so when the frame's own compile unit declares a
  // matching function, prefer it: order those candidates first so the signature
  // dedup below keeps the frame-CU-local one rather than an arbitrary
  // same-signature duplicate.
  std::vector<SymbolContext> ordered(sc_list.begin(), sc_list.end());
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

  bool added = false;
  // FindFunctions can return the same underlying function more than once (e.g.
  // matched both by base and full name, or once per module), and a name can
  // resolve to several distinct functions that share an identical signature
  // (e.g. a file-local `static` function defined in several translation units).
  // Both cases would synthesize identical-signature FunctionDecls, which clang
  // then reports as an ambiguous call. Genuine overloads differ in signature
  // and must remain distinct, so dedup by the function's type signature.
  llvm::StringSet<> seen_signatures;
  for (const SymbolContext &sc : ordered) {
    Function *function = sc.function;
    if (!function)
      continue;
    Type *func_type = function->GetType();
    if (!func_type)
      continue;
    CompilerType func_clike_type = func_type->GetFullCompilerType();
    if (!func_clike_type || !func_clike_type.GetTypeSystem<TypeSystemClike>())
      continue;

    if (!seen_signatures.insert(func_clike_type.GetTypeName()).second)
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

    if (clang::FunctionDecl *fd = GetGenerator().GenerateFunction(
            name.GetStringRef(), func_clike_type, label)) {
      decls.push_back(fd);
      added = true;
    }
  }
  return added;
}
