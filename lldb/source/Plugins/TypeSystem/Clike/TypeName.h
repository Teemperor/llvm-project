//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Renders a clike type back to its source spelling. The canonical name is the
// DWARF spelling that data formatters match against. The display name drops
// defaulted template arguments and inline namespaces (`std::vector<int>`).
// Each type kind implements Type::GetDisplayName and Type::GetCanonicalName.
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPE_NAME_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPE_NAME_H

#include <string>

#include "llvm/ADT/StringRef.h"

namespace lldb_private {
namespace clike {

class Type;

/// The canonical name as recorded in the debug info, keeping defaulted template
/// arguments and inline namespaces. \p base_only drops the enclosing scopes.
/// Instantiations reachable from \p t must be completed first (see
/// TypeSystemClike::CompleteTemplateInstantiationForName).
std::string BuildCanonicalName(Type *t, bool base_only);

/// The type's display name: like BuildCanonicalName but dropping defaulted
/// template arguments and inline namespaces. Also the form used for the
/// C-declarator spellings (`int (*)(const char *)`), which have no "raw DWARF
/// name" to preserve.
std::string BuildDisplayName(Type *t, bool hide_default_args = true,
                             bool keep_inline_namespaces = false);

/// Render a function signature in C declarator form, placing \p decl (e.g. ""
/// for a plain function, "(*)" for a function pointer, "(&)" for a reference)
/// between the return type and the parameter list: `int (*)(const char *)`.
/// \p fn must be a function type (see Type::IsFunction).
std::string BuildFunctionName(Type *fn, llvm::StringRef decl,
                              bool keep_inline_namespaces = false);

/// The enclosing scopes of the named type \p t as a prefix of its name (e.g.
/// `std::` or `Foo<int>::`). Inline namespaces are only kept if
/// \p keep_inline_namespaces is set; anonymous namespaces are always elided.
std::string BuildScopePrefix(const Type &t, bool keep_inline_namespaces);

/// Like BuildScopePrefix, but for an unnamed tag type (e.g. "(unnamed
/// class)"), which keeps anonymous namespaces as "(anonymous namespace)::".
std::string BuildUnnamedTagScopePrefix(const Type &t,
                                       bool keep_inline_namespaces);

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPE_NAME_H
