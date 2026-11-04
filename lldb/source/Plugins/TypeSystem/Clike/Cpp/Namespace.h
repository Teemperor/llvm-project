//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_NAMESPACE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_NAMESPACE_H

#include "Plugins/TypeSystem/Clike/DeclarationContext.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"

namespace lldb_private {
namespace clike {

/// A C++ namespace that a type is declared in. Namespaces form a chain up to
/// the global namespace (a null parent). An inline namespace (e.g. libc++'s
/// `std::__1`) is transparent: it is skipped when building a type's qualified
/// name, so `std::__1::string` prints as `std::string`.
class Namespace : public llvm::RTTIExtends<Namespace, DeclarationContext> {
public:
  static char ID;

  Identifier GetName() const { return m_name; }
  /// The enclosing namespace, or null if this is a top-level namespace. A
  /// namespace can only be declared in another namespace.
  const Namespace *GetParent() const override;
  /// Keeps inline namespaces (`std::__1`) and spells an anonymous namespace as
  /// `(anonymous namespace)`, like the qualified names in debug info.
  std::string GetQualifiedName() const override;
  bool IsInline() const { return m_is_inline; }
  /// True for an unnamed namespace, which has no DW_AT_name and so an empty
  /// name. Like in clang, it is elided from display names (`Bar`, not `::Bar`).
  bool IsAnonymous() const { return m_name.GetName().empty(); }

private:
  // Only Context creates and owns Namespaces (see Context::GetNamespace).
  friend class Context;
  Namespace(Identifier name, const Namespace *parent, bool is_inline)
      : m_name(name), m_parent(parent), m_is_inline(is_inline) {}

  Identifier m_name;
  const Namespace *m_parent = nullptr;
  bool m_is_inline = false;
};

/// The innermost namespace enclosing \p ctx (looking through any enclosing
/// records and functions), or \p ctx itself if it is a namespace. Null if
/// \p ctx is only enclosed by the global namespace.
const Namespace *GetEnclosingNamespace(const DeclarationContext *ctx);

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_NAMESPACE_H
