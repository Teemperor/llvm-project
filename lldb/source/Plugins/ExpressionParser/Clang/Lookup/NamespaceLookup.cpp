//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "LookupInternal.h"
#include "Plugins/ExpressionParser/Clang/CppModuleHandler.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Symbol/Block.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Symbol/SymbolFile.h"
#include "lldb/Target/StackFrame.h"
#include "lldb/Target/Target.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "llvm/ADT/StringSet.h"

#include <functional>

using namespace lldb_private;
using namespace lldb;

bool ClikeExpressionDeclMap::FindVisibleDeclsInNamespace(
    const clang::NamespaceDecl *nsd, llvm::StringRef sname,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  if (nsd->getName() == "$__lldb_local_vars")
    return LookupLocalVariable(nsd, ConstString(sname), decls);
  // A member lookup inside a real C++ namespace. The decl may be one we
  // created for an identifier reference (already registered) or one the
  // generator created while placing a namespace-scoped type; build the
  // routing map on demand for the latter.
  if (EnsureGeneratorNamespaceMap(nsd)) {
    // Placing a generated record into the namespace makes clang look its name
    // up here. Servicing such internal lookups would recurse, and genuine
    // references are resolved outside generation.
    if (IsGeneratingDecls())
      return false;
    return LookupInNamespace(nsd, ConstString(sname), decls);
  }
  return false;
}

const clike::Namespace *
lldb_private::GetFunctionNamespace(const CompilerDeclContext &function_ctx) {
  if (!llvm::isa_and_nonnull<TypeSystemClike>(function_ctx.GetTypeSystem()))
    return nullptr;
  const clike::DeclarationContext *ctx = TypeSystemClike::GetDeclarationContext(
      function_ctx.GetOpaqueDeclContext());
  if (const auto *scope = llvm::dyn_cast_or_null<clike::FunctionScope>(ctx))
    ctx = scope->GetParent();
  return llvm::dyn_cast_or_null<clike::Namespace>(ctx);
}

bool ClikeExpressionDeclMap::LookupNamespace(
    const clang::DeclContext *parent_dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target || !m_ast_context)
    return false;

  // Find the namespace `name` in each module, in the global namespace for a
  // top-level lookup or in each entry of the parent's NamespaceMap.
  NamespaceMap map;

  // A global-qualified `::B` must only find a direct child of the global
  // namespace, never a nested `A::B`. Mirrors ClangASTSource::FillNamespaceMap.
  const bool qualified_lookup = IsInQualifiedLookup(parent_dc);

  auto add_from_module = [&](const lldb::ModuleSP &module_sp,
                             const CompilerDeclContext &parent_ctx,
                             bool top_level) {
    if (!module_sp)
      return;
    SymbolFile *sf = module_sp->GetSymbolFile();
    if (!sf)
      return;
    CompilerDeclContext found;
    if (top_level) {
      // Always prefer a root (directly top-level) namespace, so an
      // unqualified `NS2` doesn't spuriously pick up a nested `NS1::NS2` when
      // a root `NS2` also exists (TestNamespace).
      found = sf->FindNamespace(name, CompilerDeclContext(),
                                /*only_root_namespaces=*/true);
      // A global-qualified `::B` stops here: no root namespace named `B`
      // means `::B` doesn't exist, full stop.
      if (!found.IsValid() && !qualified_lookup) {
        // Otherwise accept the first namespace with this name anywhere, as LLDB
        // always has (e.g. `B::other_var` resolving to `A::B`).
        found = sf->FindNamespace(name, CompilerDeclContext());
      }
    } else {
      found = sf->FindNamespace(name, parent_ctx);
    }
    // Only namespaces owned by a TypeSystemClike participate in this path.
    if (found.IsValid() &&
        llvm::isa_and_nonnull<TypeSystemClike>(found.GetTypeSystem()))
      map.emplace_back(module_sp, found);
  };

  const NamespaceMap *parent_map = nullptr;
  const auto *parent_nsd = llvm::dyn_cast<clang::NamespaceDecl>(parent_dc);
  if (parent_nsd) {
    auto it = m_namespace_maps.find(parent_nsd);
    if (it == m_namespace_maps.end())
      return false;
    parent_map = &it->second;
  }

  if (parent_map) {
    // Nested: look for `name` in each module's copy of the parent namespace.
    for (const auto &entry : *parent_map)
      add_from_module(entry.first, entry.second, /*top_level=*/false);
  } else {
    // Top level (parent is the global namespace): search every module.
    for (const lldb::ModuleSP &module_sp : target->GetImages().Modules())
      add_from_module(module_sp, CompilerDeclContext(), /*top_level=*/true);
  }

  if (map.empty())
    return false;

  return MaterializeNamespaceMap(name, std::move(map), decls);
}

bool ClikeExpressionDeclMap::MaterializeNamespaceMap(
    ConstString name, NamespaceMap map,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  // The representative clike namespace (first module's decl context) this clang
  // NamespaceDecl stands for. Used both to reuse a decl the generator already
  // made and to register the mapping for future type generation.
  const auto *clike_ns =
      llvm::cast<clike::Namespace>(TypeSystemClike::GetDeclarationContext(
          map.front().second.GetOpaqueDeclContext()));

  // Reuse the generator's NamespaceDecl if it has one. A second decl would form
  // a redeclaration chain whose primary context lacks external visible storage,
  // so lookups (e.g. `A::operator<`) wouldn't reach us.
  clang::ASTContext &ast = *m_ast_context;
  if (clang::NamespaceDecl *nsd =
          GetGenerator().GetRegisteredNamespace(*clike_ns)) {
    clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
    m_namespace_maps.try_emplace(nsd, std::move(map));
    decls.push_back(nsd);
    return true;
  }

  // Register the decl before adding it to its parent, which triggers a
  // reentrant lookup. Use its actual parent rather than the context of the
  // lookup: an unqualified `B` can resolve to `A::B`, which must not become
  // reachable as `::B`.
  clang::DeclContext *real_parent =
      GetGenerator().GetDeclContextForNamespace(clike_ns->GetParent());

  // Reuse a namespace an imported C++ module created (e.g. `std`), see
  // CppModuleHandler.
  if (clang::NamespaceDecl *existing = CppModuleHandler::FindImportedNamespace(
          real_parent, name.GetStringRef())) {
    clang::Decl::castToDeclContext(existing)->setHasExternalVisibleStorage(
        true);
    GetGenerator().RegisterNamespace(*clike_ns, existing);
    m_namespace_maps.try_emplace(existing, std::move(map));
    decls.push_back(existing);
    return true;
  }

  auto *nsd = clang::NamespaceDecl::Create(
      ast, real_parent, /*Inline=*/false, clang::SourceLocation(),
      clang::SourceLocation(), &ast.Idents.get(name.GetStringRef()),
      /*PrevDecl=*/nullptr,
      /*Nested=*/false);
  clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
  GetGenerator().RegisterNamespace(*clike_ns, nsd);
  m_namespace_maps.insert({nsd, std::move(map)});
  real_parent->addDecl(nsd);

  decls.push_back(nsd);
  return true;
}

bool ClikeExpressionDeclMap::EnsureGeneratorNamespaceMap(
    const clang::NamespaceDecl *nsd) {
  if (m_namespace_maps.count(nsd))
    return true;

  // Only a namespace decl the generator materialized itself (while placing a
  // namespace-scoped type) can be recovered this way; a decl the identifier
  // path created is already registered.
  const clike::Namespace *clike_ns = GetGenerator().GetNamespaceForDecl(nsd);
  if (!clike_ns)
    return false;

  Target *target = m_exe_ctx.GetTargetPtr();
  if (!target)
    return false;

  // Resolve, per module, the CompilerDeclContext whose clike namespace is
  // exactly `clike_ns`. FindNamespace matches by name within a parent scope, so
  // walk the parent chain (outermost-first) to build that scope, and confirm
  // identity by comparing the opaque clike namespace pointer.
  std::function<CompilerDeclContext(SymbolFile *, const clike::Namespace *)>
      resolve = [&](SymbolFile *sf,
                    const clike::Namespace *ns) -> CompilerDeclContext {
    if (!ns)
      return CompilerDeclContext();
    CompilerDeclContext parent = resolve(sf, ns->GetParent());
    // A parent that exists but couldn't be resolved means this chain isn't in
    // this module.
    if (ns->GetParent() && !parent.IsValid())
      return CompilerDeclContext();
    ConstString name(ns->GetName().GetName());
    CompilerDeclContext found = sf->FindNamespace(name, parent);
    if (found.IsValid() &&
        llvm::isa_and_nonnull<TypeSystemClike>(found.GetTypeSystem()) &&
        TypeSystemClike::GetDeclarationContext(found.GetOpaqueDeclContext()) ==
            ns)
      return found;
    return CompilerDeclContext();
  };

  NamespaceMap map;
  for (const lldb::ModuleSP &module_sp : target->GetImages().Modules()) {
    if (!module_sp)
      continue;
    SymbolFile *sf = module_sp->GetSymbolFile();
    if (!sf)
      continue;
    CompilerDeclContext found = resolve(sf, clike_ns);
    if (found.IsValid())
      map.emplace_back(module_sp, found);
  }

  if (map.empty())
    return false;

  m_namespace_maps.insert({nsd, std::move(map)});
  return true;
}

bool ClikeExpressionDeclMap::LookupInNamespace(
    const clang::NamespaceDecl *nsd, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  auto it = m_namespace_maps.find(nsd);
  if (it == m_namespace_maps.end())
    return false;
  const NamespaceMap &map = it->second;
  auto *dc = const_cast<clang::NamespaceDecl *>(nsd);

  // A name inside a namespace can be a nested namespace, a type, a variable or
  // a function. Try a nested namespace first (so a qualified `A::B::x` keeps
  // descending), then the value/type entities. Fan the search out over every
  // module that has this namespace.
  if (LookupNamespace(dc, name, decls))
    return true;

  bool added = false;
  for (const auto &entry : map) {
    const lldb::ModuleSP &module_sp = entry.first;
    const CompilerDeclContext &scope = entry.second;
    // Prefer a variable, then a function, then a type (matching the TU-scope
    // ordering), but collect across modules.
    if (LookupGlobalVariable(dc, name, module_sp, scope, decls)) {
      added = true;
      break;
    }
    if (LookupFunctions(dc, name, module_sp, scope, decls))
      added = true;
    if (!added && LookupType(dc, name, module_sp, scope, decls)) {
      added = true;
      break;
    }
  }

  // TypeSystemClang merges same-named namespaces, so `B::func()` can find
  // `A::B::func` even if the resolved `B` has no `func`. Emulate that on a
  // miss.
  if (!added)
    added = LookupFunctions(dc, name, /*module=*/nullptr, CompilerDeclContext(),
                            decls, /*shared_seen=*/nullptr,
                            /*require_ns_name=*/nsd->getName());
  return added;
}

bool ClikeExpressionDeclMap::LookupInFrameNamespaces(
    const clang::DeclContext *dc, ConstString name,
    llvm::SmallVectorImpl<clang::NamedDecl *> &decls) {
  StackFrame *frame = m_exe_ctx.GetFramePtr();
  if (!frame)
    return false;

  SymbolContext sc = frame->GetSymbolContext(lldb::eSymbolContextFunction |
                                             lldb::eSymbolContextBlock);
  Block *function_block = sc.GetFunctionBlock();
  if (!function_block || !sc.module_sp)
    return false;
  lldb::ModuleSP module = sc.module_sp;

  // The frame's TypeSystemClike (owns the namespaces of the module the frame is
  // in). Used both to resolve the frame's own namespace scope and its active
  // using-directives.
  auto ts_or_err =
      module->GetTypeSystemForLanguage(lldb::eLanguageTypeC_plus_plus);
  if (!ts_or_err) {
    llvm::consumeError(ts_or_err.takeError());
    return false;
  }
  auto *ts = llvm::dyn_cast_or_null<TypeSystemClike>(ts_or_err->get());
  if (!ts)
    return false;

  // A `using` declaration in scope at the PC takes precedence over
  // using-directives.
  Block *pc_block = sc.block ? sc.block : function_block;
  for (const auto &decl : ts->GetUsingDeclarations(*pc_block)) {
    if (decl.first != name || !decl.second.IsValid())
      continue;
    if (LookupGlobalVariable(dc, name, module, decl.second, decls))
      return true;
    if (LookupFunctions(dc, name, module, decl.second, decls))
      return true;
    if (LookupType(dc, name, module, decl.second, decls))
      return true;
  }

  // Then honor the `using namespace` directives lexically in scope at the
  // current PC: a `using namespace ns2;` makes an unqualified `value` resolve
  // to `ns2::value`. Search the innermost block containing the PC (falling back
  // to the function block).
  for (const CompilerDeclContext &used :
       ts->GetUsingDirectiveNamespaces(*pc_block)) {
    if (!used.IsValid())
      continue;
    if (LookupGlobalVariable(dc, name, module, used, decls))
      return true;
    if (LookupFunctions(dc, name, module, used, decls))
      return true;
    if (LookupType(dc, name, module, used, decls))
      return true;
  }

  // Then honor the frame's enclosing namespace scope: walk the namespaces the
  // frame function is declared in, innermost-first, doing a scoped lookup in
  // each. Members of the frame's own namespace shadow those of its parents.
  CompilerDeclContext frame_ctx = function_block->GetDeclContext();
  if (!frame_ctx ||
      !llvm::isa_and_nonnull<TypeSystemClike>(frame_ctx.GetTypeSystem()))
    return false;
  // Collect functions from every enclosing scope, deviating from C++ name
  // hiding and deduping only identical signatures. Variables and types are
  // hidden by the innermost declaration.
  llvm::StringSet<> fn_seen;
  bool found_function = false;
  for (const clike::Namespace *ns = GetFunctionNamespace(frame_ctx); ns;
       ns = ns->GetParent()) {
    CompilerDeclContext scope = ts->GetCompilerDeclContext(ns);
    if (!found_function && LookupGlobalVariable(dc, name, module, scope, decls))
      return true;
    if (LookupFunctions(dc, name, module, scope, decls, &fn_seen))
      found_function = true;
    if (!found_function && LookupType(dc, name, module, scope, decls))
      return true;
  }
  return found_function;
}
