//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPE_NAME_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPE_NAME_H

#include <string>

#include "llvm/ADT/StringRef.h"

namespace lldb_private {
namespace clike {

class Type;

/// Returns type's display name that is shown to the user.
///
/// \see TypeSystem::GetDisplayTypeName
std::string BuildDisplayName(const Type &t,
                             bool keep_inline_namespaces = false);

/// Render a function signature in C declarator form, placing \p decl (e.g. ""
/// for a plain function, "(*)" for a function pointer, "(^)" for a block
/// pointer) between the return type and the parameter list:
/// `int (*)(const char *)`. \p fn must be a function type (see
/// Type::IsFunction).
std::string BuildFunctionName(const Type &fn, llvm::StringRef decl);

/// The enclosing scopes of the type \p t as a prefix of its name (e.g.
/// `std::`). Inline namespaces are only kept if \p keep_inline_namespaces is
/// set. Anonymous namespaces are elided, except for unnamed types (e.g.
/// "(anonymous namespace)::(unnamed class)").
std::string BuildScopePrefix(const Type &t, bool keep_inline_namespaces);

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPE_NAME_H
