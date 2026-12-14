//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKEDECLCONTEXT_H
#define LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKEDECLCONTEXT_H

#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"

namespace lldb_private::clike {
class Builder;
class DeclarationContext;
class FunctionScope;
class Namespace;
} // namespace lldb_private::clike

namespace lldb_private::plugin::dwarf::clike_dwarf {

/// Build the chain of enclosing namespaces for \p die, marking libc++-style
/// inline namespaces (DWARF's DW_AT_export_symbols) so they can be skipped when
/// printing the type name. Returns the innermost namespace, or null if the type
/// is not (directly) inside a namespace.
const clike::Namespace *BuildDeclNamespace(const DWARFDIE &die,
                                           clike::Builder &builder);

/// Resolve a DW_TAG_imported_declaration namespace alias (e.g.
/// `namespace C = B::C;`), following chains of aliases, to its
/// DW_TAG_namespace DIE. Returns an invalid DIE if \p die doesn't resolve to a
/// namespace.
DWARFDIE ResolveNamespaceAliasDIE(DWARFDIE die);

/// Build the Namespace for the DW_TAG_namespace \p ns_die itself, or for the
/// namespace a DW_TAG_imported_declaration alias refers to. Returns null if
/// \p ns_die is not (or does not alias) a namespace.
const clike::Namespace *BuildNamespaceForDIE(const DWARFDIE &ns_die,
                                             clike::Builder &builder);

/// The scope of the body of the function \p subprogram.
const clike::FunctionScope &BuildFunctionScope(const DWARFDIE &subprogram,
                                               clike::Builder &builder,
                                               unsigned depth = 0);

/// Build the declaration context that \p die is declared in: the innermost
/// enclosing namespace, record or function, or null for the global scope.
/// Walks the same scopes as CollectNameScopes, except that a type in a function
/// is declared in that function.
const clike::DeclarationContext *BuildDeclContext(const DWARFDIE &die,
                                                  clike::Builder &builder,
                                                  unsigned depth = 0);

/// The declaration context of the type described by \p die (see
/// BuildDeclContext), or the global scope if \p die isn't nested in any scope.
const clike::DeclarationContext &BuildTypeDeclContext(const DWARFDIE &die,
                                                      clike::Builder &builder);

} // namespace lldb_private::plugin::dwarf::clike_dwarf

#endif // LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKEDECLCONTEXT_H
