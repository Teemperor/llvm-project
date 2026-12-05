//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SCOPEDTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SCOPEDTYPE_H

#include <string>
#include <utility>

#include "DeclarationContext.h"
#include "FunctionScope.h"
#include "Identifier.h"
#include "NamedType.h"
#include "Type.h"

namespace lldb_private {
namespace clike {

/// A named type declared in a scope. Its qualified name is not stored but
/// built from the scope and NamedType's unqualified name.
///
/// \see DeclarationContext
template <typename Base> class ScopedType : public NamedType<Base> {
public:
  /// \p unqualified_name The name without the enclosing scopes.
  /// \p decl_context The scope the type is declared in.
  /// Any remaining arguments are forwarded to \p Base.
  template <typename... Args>
  ScopedType(Identifier unqualified_name,
             const DeclarationContext &decl_context, Args &&...args)
      : NamedType<Base>(unqualified_name, std::forward<Args>(args)...),
        m_decl_context(decl_context) {}

  /// The unqualified name qualified with the scope the type is declared in.
  /// Like in clang, a type declared directly in a function body is not
  /// qualified, and an unnamed type has an empty name.
  std::string GetName() const override {
    llvm::StringRef name = this->GetUnqualifiedName().GetName();
    if (name.empty() || llvm::isa<FunctionScope>(m_decl_context))
      return name.str();
    return QualifyName(&m_decl_context, name);
  }
  const DeclarationContext &GetDeclContext() const override {
    return m_decl_context;
  }

  /// True if this type has no name at all, e.g. an unnamed
  /// `enum { ... } x;`.
  bool IsUnnamed() const {
    return this->GetUnqualifiedName().GetName().empty();
  }

private:
  const DeclarationContext &m_decl_context;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SCOPEDTYPE_H
