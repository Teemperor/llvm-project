//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "LookupInternal.h"
#include "Plugins/LanguageRuntime/ObjC/ObjCLanguageRuntime.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Symbol/ObjectFile.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Target/Process.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclObjC.h"

using namespace lldb_private;
using namespace lldb;

bool ClikeExpressionDeclMap::LookupType(
    const clang::DeclContext *dc, ConstString name, lldb::ModuleSP module,
    const CompilerDeclContext &scope,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Search for a type with this (unqualified) name. The legacy
  // ClangExpressionDeclMap gets type lookups from ClangASTSource; the
  // TypeSystemClike path has no such helper, so do it here. A namespace-scoped
  // lookup restricts the query to the namespace (in one module).
  TypeResults results;
  if (scope.IsValid() && module) {
    TypeQuery query(scope, name, TypeQueryOptions::e_find_one);
    module->FindTypes(query, results);
  } else {
    TypeQuery query(name.GetStringRef(), TypeQueryOptions::e_exact_match |
                                             TypeQueryOptions::e_find_one);
    target->GetImages().FindTypes(nullptr, query, results);
  }
  lldb::TypeSP type_sp = results.GetFirstType();
  if (!type_sp) {
    // No debug info defines this name (e.g. an ObjC class built with -g0), so
    // ask the ObjC runtime. Its first class lookup is a nested expression
    // evaluation that corrupted parser state, so only try it in ObjC mode or
    // when an `OBJC_CLASS_$_` symbol exists.
    bool objc_mode = m_ast_context && m_ast_context->getLangOpts().ObjC;
    bool try_runtime = false;
    if (!scope.IsValid()) {
      if (objc_mode) {
        try_runtime = true;
      } else {
        ConstString class_symbol(("OBJC_CLASS_$_" + name.GetStringRef()).str());
        SymbolContextList sc_list;
        target->GetImages().FindSymbolsWithNameAndType(
            class_symbol, lldb::eSymbolTypeObjCClass, sc_list);
        try_runtime = !sc_list.IsEmpty();
      }
    }
    if (try_runtime) {
      if (lldb::ProcessSP process_sp = target->GetProcessSP()) {
        if (ObjCLanguageRuntime *runtime =
                ObjCLanguageRuntime::Get(*process_sp)) {
          if (TypeSystemClike *scratch = GetScratchClike(target)) {
            CompilerType runtime_ct = scratch->CreateRuntimeObjCInterface(
                name, *process_sp, *runtime);
            if (runtime_ct) {
              clang::QualType qt = GetGenerator().Generate(runtime_ct);
              if (!qt.isNull()) {
                if (const auto *obj_type = qt->getAs<clang::ObjCObjectType>()) {
                  if (clang::ObjCInterfaceDecl *iface_decl =
                          obj_type->getInterface()) {
                    GetGenerator().CompleteObjCInterface(iface_decl);
                    decls.push_back(iface_decl);
                    return true;
                  }
                }
              }
            }
          }
        }
      }
    }
    return false;
  }
  // Skip types from JIT'd expression modules. These are LLDB-internal (e.g. the
  // ObjC runtime's `struct ClassInfo`) and would cause spurious redefinition
  // errors.
  if (lldb::ModuleSP module = type_sp->GetModule())
    if (ObjectFile *obj = module->GetObjectFile())
      if (obj->GetType() == ObjectFile::eTypeJIT)
        return false;

  CompilerType type = type_sp->GetFullCompilerType();
  // Only handle types owned by a TypeSystemClike; other language plugins own
  // their own decl-map path.
  if (!type || !type.GetTypeSystem<TypeSystemClike>())
    return false;

  clang::QualType qt = GetGenerator().Generate(type);
  if (qt.isNull()) {
    LLDB_LOG(log, "ClikeEDM: couldn't generate a parser type for type {0}",
             name);
    return false;
  }

  // Return a typedef's own TypedefDecl. getAsTagDecl() would see through it,
  // and returning the tag under the alias name trips a name-mismatch assertion.
  if (const auto *tdt = qt->getAs<clang::TypedefType>()) {
    decls.push_back(tdt->getDecl());
    return true;
  }
  if (clang::TagDecl *tag = qt->getAsTagDecl()) {
    // Likewise, a template-id type like `S<float>` generates a decl named `S`,
    // which can't be returned for the lookup of `S<float>`.
    if (tag->getIdentifier() && tag->getName() != name.GetStringRef())
      return false;
    // Make sure the members are available (e.g. for sizeof or offsetof, which
    // need a complete type).
    if (auto *record = llvm::dyn_cast<clang::RecordDecl>(tag))
      GetGenerator().CompleteRecord(record);
    decls.push_back(tag);
    return true;
  }
  // An Objective-C class (`@interface Foo`) is an ObjCObjectType, not a
  // TagType. Surface its ObjCInterfaceDecl so a bare `Foo` names the class --
  // needed for a class message send (`[Foo sel:...]`) and for casting. Complete
  // it so its methods/ivars are available.
  if (const auto *obj_type = qt->getAs<clang::ObjCObjectType>()) {
    if (clang::ObjCInterfaceDecl *iface_decl = obj_type->getInterface()) {
      GetGenerator().CompleteObjCInterface(iface_decl);
      decls.push_back(iface_decl);
      return true;
    }
  }
  return false;
}

bool ClikeExpressionDeclMap::LookupPersistentType(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Log *log = GetLog(LLDBLog::Expressions);
  if (!m_persistent_vars)
    return false;

  std::optional<CompilerType> pvar_type =
      m_persistent_vars->GetCompilerTypeFromPersistentDecl(name);
  if (!pvar_type || !*pvar_type || !pvar_type->GetTypeSystem<TypeSystemClike>())
    return false;

  // Regenerate a fresh clang type for the current expression's ASTContext --
  // the type was registered by a previous, now-destroyed expression's parse,
  // so any clang type it was originally converted from is long gone. Only the
  // clike CompilerType (which is context-independent) survived.
  clang::QualType qt = GetGenerator().Generate(*pvar_type);
  if (qt.isNull()) {
    LLDB_LOG(log,
             "ClikeEDM: couldn't generate a parser type for persistent "
             "type {0}",
             name);
    return false;
  }

  // A persistent typedef (`$bar`) must surface its own TypedefDecl (whose
  // name is the alias, e.g. `$bar`), not the decl of the type it aliases --
  // mirrors LookupType's handling of a debug-info typedef.
  if (const auto *tdt = qt->getAs<clang::TypedefType>()) {
    decls.push_back(tdt->getDecl());
    return true;
  }
  if (clang::TagDecl *tag = qt->getAsTagDecl()) {
    // Make sure the members are available (e.g. for `$my_foo.a` or sizeof).
    if (auto *record = llvm::dyn_cast<clang::RecordDecl>(tag))
      GetGenerator().CompleteRecord(record);
    decls.push_back(tag);
    return true;
  }
  return false;
}
