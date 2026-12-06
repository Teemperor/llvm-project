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

namespace clang {
class CXXMethodDecl;
}

namespace lldb_private {

/// Record the clang type -> clike type mapping, keyed by the opaque QualType so
/// cv-qualified variants stay distinct and sugared types (e.g. `int32_t`) don't
/// claim their canonical type. Also record \p clike_type's owning \p ts.
inline void noteReverse(llvm::DenseMap<void *, clike::Type *> &reverse,
                        llvm::DenseMap<clike::Type *, TypeSystemClike *> &owner,
                        TypeSystemClike &ts, clang::QualType qt,
                        clike::Type &clike_type) {
  if (qt.isNull())
    return;
  reverse[qt.getAsOpaquePtr()] = &clike_type;
  owner[&clike_type] = &ts;
}

/// The name a type is declared under in its clang DeclContext (empty for an
/// unnamed type).
inline llvm::StringRef unqualifiedName(const clike::Type &t) {
  if (t.IsUnnamed())
    return {};
  return t.GetUnqualifiedName().GetName();
}

/// If \p decl is virtual, record the base methods it overrides. IRGen needs
/// this to reuse the base method's vtable slot; without it virtual calls go
/// through the wrong slot. Mirrors TypeSystemClang::addOverridesForMethod.
void AddOverridesForMethod(clang::CXXMethodDecl *decl);

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATORINTERNAL_H
