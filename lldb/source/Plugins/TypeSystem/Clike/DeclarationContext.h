//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_DECLARATIONCONTEXT_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_DECLARATIONCONTEXT_H

#include <cstdint>

namespace lldb_private {
namespace clike {

/// A scope that declarations can be declared in. Contexts form a chain via
/// GetParent from the innermost scope outwards; the chain excludes the
/// GlobalScope, so a context declared at global scope has a null parent. Uses
/// LLVM-style RTTI (see GetKind).
class DeclarationContext {
public:
  /// The kinds of scopes a declaration can be in.
  enum class Kind : uint8_t {
    /// A (possibly inline or anonymous) namespace.
    Namespace,
    /// A struct, class or union.
    Record,
    /// The body of a function (for function-local declarations).
    Function,
    /// The global scope (see GlobalScope).
    Global,
  };

  virtual ~DeclarationContext();

  Kind GetKind() const { return m_kind; }

  /// The enclosing declaration context, or null if this context is declared in
  /// the global scope.
  virtual const DeclarationContext *GetParent() const = 0;

protected:
  explicit DeclarationContext(Kind kind) : m_kind(kind) {}

private:
  Kind m_kind;
};

/// The global scope, i.e. the declaration context of declarations that are
/// not nested in any namespace, record or function.
class GlobalScope : public DeclarationContext {
public:
  static bool classof(const DeclarationContext *ctx) {
    return ctx->GetKind() == Kind::Global;
  }

  GlobalScope() : DeclarationContext(Kind::Global) {}

  /// The global scope is the outermost scope, so it has no parent.
  const DeclarationContext *GetParent() const override;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_DECLARATIONCONTEXT_H
