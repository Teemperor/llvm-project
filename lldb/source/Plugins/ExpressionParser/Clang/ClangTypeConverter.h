//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGTYPECONVERTER_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGTYPECONVERTER_H

#include "lldb/Symbol/CompilerType.h"

#include "clang/AST/Type.h"

namespace lldb_private {

class TypeSystemClike;

/// Maps a Clang type from an expression's AST onto a TypeSystemClike type, so
/// an expression's result type can be expressed as a TypeSystemClike type.
///
/// All reconstructed types are created in the target TypeSystemClike (typically
/// the scratch TypeSystemClike that owns expression result/persistent types),
/// which is fixed for the lifetime of the converter.
class ClangTypeConverter {
public:
  /// \param target the TypeSystemClike that owns every reconstructed type.
  explicit ClangTypeConverter(TypeSystemClike &target);

  /// Map \p qt (a Clang type) onto a TypeSystemClike type. Returns an
  /// invalid CompilerType if the type can't be mapped.
  CompilerType Convert(clang::QualType qt);

private:
  /// Map a clang::BuiltinType the parser created on its own (e.g. the result of
  /// `1 + 1` or a `sizeof`) onto the corresponding TypeSystemClike builtin.
  /// Returns an invalid CompilerType for a builtin kind we don't model.
  CompilerType ConvertBuiltin(const clang::BuiltinType *bt);

  TypeSystemClike &m_target;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGTYPECONVERTER_H
