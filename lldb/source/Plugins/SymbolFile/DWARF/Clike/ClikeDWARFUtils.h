//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKEDWARFUTILS_H
#define LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKEDWARFUTILS_H

#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"

#include "lldb/Core/Declaration.h"

#include <string>

namespace lldb_private::plugin::dwarf {
class DWARFFormValue;
} // namespace lldb_private::plugin::dwarf

namespace lldb_private::plugin::dwarf::clike_dwarf {

/// Build the Declaration for \p die. Uses the flattened attribute list, which
/// follows DW_AT_specification/DW_AT_abstract_origin, and resolves
/// DW_AT_decl_file against the CU the attribute came from, which can differ
/// from \p die's CU with DW_FORM_ref_addr.
Declaration GetDIEDeclaration(const DWARFDIE &die);

} // namespace lldb_private::plugin::dwarf::clike_dwarf

#endif // LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKEDWARFUTILS_H
