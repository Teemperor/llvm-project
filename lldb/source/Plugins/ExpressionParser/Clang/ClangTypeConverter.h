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

namespace clang {
class ASTContext;
} // namespace clang

namespace lldb_private {

class ClangASTGenerator;
class TypeSystemClike;

/// Maps a Clang type produced by a ClangASTGenerator back onto its
/// clike origin, so an expression's result type can be expressed as a
/// TypeSystemClike type without ever translating Clang types back "for real".
///
/// This is the inverse direction of ClangASTGenerator (which maps
/// clike -> Clang). It relies on the generator's reverse map (Clang
/// type -> originating clike type) for everything the generator
/// synthesized, and reconstructs the remainder (builtins, cv-qualifiers,
/// parser-defined typedefs, and simple derived types the parser formed on its
/// own) directly from the Clang type.
///
/// All reconstructed types are created in the target TypeSystemClike (typically
/// the scratch TypeSystemClike that owns expression result/persistent types),
/// which is fixed for the lifetime of the converter.
class ClangTypeConverter {
public:
  /// \param generator its reverse map is consulted; must outlive this object.
  /// \param target the TypeSystemClike that owns every reconstructed type.
  ClangTypeConverter(ClangASTGenerator &generator, TypeSystemClike &target);

  /// Map \p qt back to its clike origin, or an invalid CompilerType on failure.
  /// Types the parser merely reached stay owned by the TypeSystemClike that
  /// parsed them so they remain completable; only rebuilt types are created in
  /// the target.
  CompilerType Convert(clang::QualType qt);

private:
  /// Look up \p qt (or its bare typedef or canonical type) in the generator's
  /// reverse map. Sets \p found if it was there, in which case the result is
  /// authoritative even if invalid.
  CompilerType ConvertViaReverseMap(clang::QualType qt, bool &found);

  /// Map a clang::BuiltinType the parser created on its own (e.g. the result of
  /// `1 + 1` or a `sizeof`) onto the corresponding TypeSystemClike builtin.
  /// Returns an invalid CompilerType for a builtin kind we don't model.
  CompilerType ConvertBuiltin(const clang::BuiltinType *bt);

  /// Rebuild a typedef the parser defined itself (e.g. a persistent typedef,
  /// `typedef int $bar`, which has no cpp counterpart) as a TypeSystemClike
  /// TypedefType aliasing the recursively-converted underlying type.
  CompilerType ConvertTypedef(const clang::TypedefType *tdt);

  /// Rebuild a simple derived type the parser formed on its own (a reference,
  /// pointer, vector, or array) from its recursively-mapped pointee/element.
  CompilerType ConvertDerived(clang::QualType qt);

  ClangASTGenerator &m_generator;
  TypeSystemClike &m_target;
  clang::ASTContext &m_ast;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGTYPECONVERTER_H
