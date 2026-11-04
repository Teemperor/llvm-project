//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeDeclContext.h"

#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"
#include "Plugins/SymbolFile/DWARF/DWARFDefines.h"

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/Type.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"

using namespace lldb;
using namespace lldb_private;
using namespace lldb_private::plugin::dwarf;
using namespace llvm::dwarf;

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

const clike::DeclarationContext &BuildTypeDeclContext(const DWARFDIE &die,
                                                      clike::Builder &builder) {
  if (const clike::Namespace *ns = BuildDeclNamespace(die, builder))
    return *ns;
  return builder.GetGlobalScope();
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

} // namespace lldb_private::plugin::dwarf::clike_dwarf
