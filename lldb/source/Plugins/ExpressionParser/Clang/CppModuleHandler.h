//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CPPMODULEHANDLER_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CPPMODULEHANDLER_H

#include "llvm/ADT/StringRef.h"

namespace clang {
class DeclContext;
class NamespaceDecl;
} // namespace clang

namespace lldb_private {

/// Lets the TypeSystemClike expression path chain a synthesized namespace
/// (e.g. `std` from debug info) onto one an `@import`ed C++ module already
/// created in the same ASTContext. Two unrelated NamespaceDecls with the same
/// name and parent make Sema report the name as ambiguous.
class CppModuleHandler {
public:
  /// Find a NamespaceDecl named \p name that is a direct child of
  /// \p parent_ctx. Returns null if none exists.
  static clang::NamespaceDecl *
  FindImportedNamespace(const clang::DeclContext *parent_ctx,
                        llvm::StringRef name);
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CPPMODULEHANDLER_H
