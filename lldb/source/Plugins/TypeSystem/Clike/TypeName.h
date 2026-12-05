//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Rendering a clike type back to its source spelling. Two names are
// produced, mirroring the CompilerType API:
//
//   Type::GetName -- the raw DWARF spelling, keeping inline namespaces.
//     Data formatters match against exactly this, so it must reproduce what
//     the compiler emitted.
//
//   BuildDisplayName -- the user-facing spelling: inline namespaces are
//     dropped.
//
// Each type kind renders itself by overriding Type::GetDisplayName and
// Type::GetName. This file holds the entry points and the kind-independent
// helpers the overrides share.
//
// This is a pure function of the type model -- nothing here needs the
// TypeSystem.
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPE_NAME_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPE_NAME_H

#include <string>

#include "llvm/ADT/StringRef.h"

namespace lldb_private {
namespace clike {

class Type;

/// The type's display name: like Type::GetName but dropping inline
/// namespaces. Also the form used for the C-declarator spellings
/// (`int (*)(const char *)`), which have no "raw DWARF name" to preserve.
std::string BuildDisplayName(Type *t, bool keep_inline_namespaces = false);

/// Render function type \p fn in C declarator form with \p decl (e.g. "(*)")
/// between the return type and parameters: `int (*)(const char *)`.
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
