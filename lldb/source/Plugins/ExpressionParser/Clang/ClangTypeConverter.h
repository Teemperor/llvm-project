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
/// parser-defined records, and simple derived types the parser formed on its
/// own) directly from the Clang type.
///
/// All reconstructed types are created in the target TypeSystemClike (typically
/// the scratch TypeSystemClike that owns expression result/persistent types),
/// which is fixed for the lifetime of the converter.
class ClangTypeConverter {
public:
  /// \param generator the generator whose reverse map (Clang type ->
  /// clike type) is consulted; must outlive this converter.
  /// \param target the TypeSystemClike that owns every reconstructed type.
  ClangTypeConverter(ClangASTGenerator &generator, TypeSystemClike &target);

  /// Map \p qt (a Clang type) back to its clike origin. Returns an
  /// invalid CompilerType if the type can't be mapped.
  ///
  /// A type the expression parser merely *reached* is handed back still owned
  /// by the TypeSystemClike that parsed it, so that its completion state -- the
  /// forward-decl-to-DIE map, the SymbolFile -- stays reachable (see
  /// ConvertViaReverseMap); only types this converter has to *rebuild* are
  /// created in the target. Either can be referenced by a type built in the
  /// target: a reference names a node, and the node records its own owner (see
  /// clike::Type::GetOwningContext).
  CompilerType Convert(clang::QualType qt);

private:
  /// Peel a deduced `auto`/`decltype(auto)` type down to the type deduction
  /// resolved it to; returns \p qt unchanged if it isn't a deduced type. The
  /// result is null if deduction hasn't run yet (an undeduced `auto`).
  clang::QualType Desugar(clang::QualType qt);

  /// Map a `typeof`/`decltype` type to its underlying type, wrapped in an
  /// ElaboratedType that keeps the source spelling.
  CompilerType ConvertTypeOf(clang::QualType qt);

  /// Look up a type the generator synthesized (including cv-qualified variants,
  /// a qualifier-sugared typedef, or the canonical type) in the generator's
  /// reverse map. Sets \p found when \p qt was found there (in which case the
  /// returned type is authoritative, even if invalid); leaves it false to let
  /// Convert fall through to the reconstruction paths below.
  CompilerType ConvertViaReverseMap(clang::QualType qt, bool &found);

  /// Map a clang::BuiltinType the parser created on its own (e.g. the result of
  /// `1 + 1` or a `sizeof`) onto the corresponding TypeSystemClike builtin.
  /// Returns an invalid CompilerType for a builtin kind we don't model.
  CompilerType ConvertBuiltin(const clang::BuiltinType *bt);

  /// Rebuild a record the parser defined itself (a `struct` written directly in
  /// the expression source, so it has no cpp counterpart) in the target
  /// TypeSystemClike from the clang record's layout. A complete definition is
  /// rebuilt with its bases/fields; a forward declaration as an incomplete
  /// record.
  CompilerType ConvertRecord(const clang::RecordType *rt);

  /// Rebuild a typedef the parser defined itself (e.g. a persistent typedef,
  /// `typedef int $bar`, which has no cpp counterpart) as a TypeSystemClike
  /// TypedefType aliasing the recursively-converted underlying type.
  CompilerType ConvertTypedef(const clang::TypedefType *tdt);

  /// Rebuild the `id` / `Class` pseudo-types or an Objective-C class pointer
  /// (`Foo *`) the parser formed, neither of which is in the reverse map.
  CompilerType
  ConvertObjCObjectPointer(const clang::ObjCObjectPointerType *objc_ptr);

  /// Rebuild a simple derived type the parser formed on its own (a reference,
  /// pointer, block pointer, complex, function, vector, or array) from its
  /// recursively-mapped pointee/element.
  CompilerType ConvertDerived(clang::QualType qt);

  /// Rebuild a function type the parser formed from its recursively-mapped
  /// return and parameter types.
  CompilerType ConvertFunctionProto(const clang::FunctionProtoType *fpt);

  ClangASTGenerator &m_generator;
  TypeSystemClike &m_target;
  clang::ASTContext &m_ast;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGTYPECONVERTER_H
