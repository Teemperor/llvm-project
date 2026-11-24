//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_DECLARATIONCONTEXT_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_DECLARATIONCONTEXT_H

#include "llvm/Support/ExtensibleRTTI.h"

namespace lldb_private {
namespace clike {

/// A scope that declarations can be declared in.
///
/// Contexts form a chain via GetParent from the innermost scope towards the
/// global scope.
class DeclarationContext
    : public llvm::RTTIExtends<DeclarationContext, llvm::RTTIRoot> {
public:
  static char ID;

  ~DeclarationContext() override;

  /// The enclosing declaration context, or null if this is the context is declared in
  /// the global scope.
  virtual const DeclarationContext *GetParent() const = 0;
};

/// The global scope, i.e. the declaration context of declarations that are
/// not nested in any namespace, record or function.
class GlobalScope : public llvm::RTTIExtends<GlobalScope, DeclarationContext> {
public:
  static char ID;

  /// The global scope is the outermost scope, so it has no parent.
  const DeclarationContext *GetParent() const override;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_DECLARATIONCONTEXT_H
