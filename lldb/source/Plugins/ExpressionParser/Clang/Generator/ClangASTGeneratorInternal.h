//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATORINTERNAL_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATORINTERNAL_H

#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "clang/AST/Type.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"

namespace lldb_private {

/// The name a type is declared under in its clang DeclContext (empty for an
/// unnamed type).
inline llvm::StringRef unqualifiedName(const clike::Type &t) {
  if (t.IsUnnamed())
    return {};
  return t.GetUnqualifiedName().GetName();
}

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATORINTERNAL_H
