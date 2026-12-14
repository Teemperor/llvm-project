//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeDeclContext.h"

#include "ClikeDWARFUtils.h"

#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"
#include "Plugins/SymbolFile/DWARF/DWARFDefines.h"

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Symbol/CompilerType.h"
#include "lldb/Symbol/Type.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/DebugInfo/DWARF/DWARFTypePrinter.h"

using namespace lldb;
using namespace lldb_private;
using namespace lldb_private::plugin::dwarf;
using namespace llvm::dwarf;
using namespace lldb_private::plugin::dwarf::clike_dwarf;

namespace lldb_private::plugin::dwarf::clike_dwarf {

const clike::Namespace *BuildDeclNamespace(const DWARFDIE &die,
                                           clike::Builder &builder) {
  llvm::SmallVector<DWARFDIE, 4> namespaces;
  for (DWARFDIE parent = die.GetParent(); parent; parent = parent.GetParent()) {
    // Only namespace scopes are modelled here; stop at the CU or any other
    // (e.g. record) scope.
    if (parent.Tag() != DW_TAG_namespace)
      break;
    namespaces.push_back(parent);
  }
  // Build outermost-first so each namespace can reference its parent.
  const clike::Namespace *ns = nullptr;
  for (DWARFDIE ns_die : llvm::reverse(namespaces)) {
    const char *ns_name = ns_die.GetName();
    bool is_inline =
        ns_die.GetAttributeValueAsUnsigned(DW_AT_export_symbols, 0) != 0;
    ns = &builder.GetNamespace(ns_name ? ns_name : "", ns, is_inline);
  }
  return ns;
}

DWARFDIE ResolveNamespaceAliasDIE(DWARFDIE die) {
  // Guard against pathological cycles in the debug info.
  for (unsigned depth = 0; die && depth < 64; ++depth) {
    if (die.Tag() == DW_TAG_namespace)
      return die;
    if (die.Tag() != DW_TAG_imported_declaration)
      return DWARFDIE();
    die = die.GetAttributeValueAsReferenceDIE(DW_AT_import);
  }
  return DWARFDIE();
}

const clike::Namespace *BuildNamespaceForDIE(const DWARFDIE &ns_die,
                                             clike::Builder &builder) {
  DWARFDIE resolved = ResolveNamespaceAliasDIE(ns_die);
  if (!resolved)
    return nullptr;
  const clike::Namespace *parent = BuildDeclNamespace(resolved, builder);
  const char *name = resolved.GetName();
  bool is_inline =
      resolved.GetAttributeValueAsUnsigned(DW_AT_export_symbols, 0) != 0;
  return &builder.GetNamespace(name ? name : "", parent, is_inline);
}

/// The record \p record_die describes, as the declaration context of the types
/// nested in it. Only parses the forward-declared record, not its members.
/// Returns null if it isn't a TypeSystemClike record.
static const clike::RecordType *
ResolveRecordDeclContext(const DWARFDIE &record_die) {
  Type *type = record_die.ResolveTypeUID(record_die);
  if (!type)
    return nullptr;
  CompilerType compiler_type = type->GetForwardCompilerType();
  if (!compiler_type.GetTypeSystem().dyn_cast_or_null<TypeSystemClike>())
    return nullptr;
  return llvm::dyn_cast_or_null<clike::RecordType>(
      TypeSystemClike::GetClikeType(compiler_type.GetOpaqueQualType()));
}

const clike::FunctionScope &BuildFunctionScope(const DWARFDIE &subprogram,
                                               clike::Builder &builder,
                                               unsigned depth) {
  DWARFDIE function = GetFunctionDeclarationDIE(subprogram);
  std::string name;
  llvm::raw_string_ostream os(name);
  llvm::DWARFTypePrinter<DWARFDIE> printer(os);
  AppendFunctionScopeName(printer, os, function);
  return builder.GetFunctionScope(name,
                                  BuildDeclContext(function, builder, depth));
}

const clike::DeclarationContext *
BuildDeclContext(const DWARFDIE &die, clike::Builder &builder, unsigned depth) {
  // Guard against pathological cycles through DW_AT_specification.
  if (depth > 64)
    return nullptr;
  for (DWARFDIE scope = die.GetParent(); scope; scope = scope.GetParent()) {
    switch (scope.Tag()) {
    case DW_TAG_namespace:
      return BuildNamespaceForDIE(scope, builder);
    case DW_TAG_structure_type:
    case DW_TAG_class_type:
    case DW_TAG_union_type:
      if (const clike::RecordType *record = ResolveRecordDeclContext(scope))
        return record;
      // Should the record not be resolvable, use its enclosing scope, which
      // at least keeps the enclosing namespaces of \p die.
      continue;
    case DW_TAG_subprogram:
      return &BuildFunctionScope(scope, builder, depth + 1);
    case DW_TAG_lexical_block:
    case DW_TAG_module:
      continue;
    default:
      return nullptr;
    }
  }
  return nullptr;
}

const clike::DeclarationContext &BuildTypeDeclContext(const DWARFDIE &die,
                                                      clike::Builder &builder) {
  if (const clike::DeclarationContext *ctx = BuildDeclContext(die, builder))
    return *ctx;
  return builder.GetGlobalScope();
}

} // namespace lldb_private::plugin::dwarf::clike_dwarf
