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
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"

namespace clang {
class ASTContext;
class ObjCInterfaceDecl;
class ObjCMethodDecl;
} // namespace clang

namespace lldb_private {

class ClangASTGenerator;
class TypeSystemClike;

namespace clike {
class ObjCInterfaceType;
} // namespace clike

/// Maps Clang types produced by a ClangASTGenerator back to their
/// TypeSystemClike origin using the generator's reverse map. Types the parser
/// formed itself (builtins, cv-qualifiers, records, ...) are reconstructed in
/// the target TypeSystemClike, typically the scratch one.
class ClangTypeConverter {
public:
  /// \param generator its reverse map is consulted; must outlive this object.
  /// \param target the TypeSystemClike that owns every reconstructed type.
  /// \param source_ast the ASTContext the converted types live in. Defaults to
  /// the generator's expression AST.
  ClangTypeConverter(ClangASTGenerator &generator, TypeSystemClike &target,
                     clang::ASTContext *source_ast = nullptr);

  /// Map \p qt back to its clike origin, or an invalid CompilerType on failure.
  /// Types the parser merely reached stay owned by the TypeSystemClike that
  /// parsed them so they remain completable; only rebuilt types are created in
  /// the target.
  CompilerType Convert(clang::QualType qt);

private:
  /// Peel a deduced `auto`/`decltype(auto)` type down to the type deduction
  /// resolved it to; returns \p qt unchanged if it isn't a deduced type. The
  /// result is null if deduction hasn't run yet (an undeduced `auto`).
  clang::QualType Desugar(clang::QualType qt);

  /// Map a `typeof`/`decltype` type to its underlying type, wrapped in an
  /// ElaboratedType that keeps the source spelling.
  CompilerType ConvertTypeOf(clang::QualType qt);

  /// Look up \p qt (or its bare typedef or canonical type) in the generator's
  /// reverse map. Sets \p found if it was there, in which case the result is
  /// authoritative even if invalid.
  CompilerType ConvertViaReverseMap(clang::QualType qt, bool &found);

  /// Map a clang::BuiltinType the parser created on its own (e.g. the result of
  /// `1 + 1` or a `sizeof`) onto the corresponding TypeSystemClike builtin.
  /// Returns an invalid CompilerType for a builtin kind we don't model.
  CompilerType ConvertBuiltin(const clang::BuiltinType *bt);

  /// Rebuild a record the parser defined itself in the target from the clang
  /// record's layout. A forward declaration becomes an incomplete record.
  CompilerType ConvertRecord(const clang::RecordType *rt);

  /// Rebuild a typedef the parser defined itself (e.g. a persistent typedef,
  /// `typedef int $bar`, which has no clike counterpart) as a TypeSystemClike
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

public:
  /// Convert an `@interface` from \p m_ast into an ObjCInterfaceType owned by
  /// the target, cached per decl. If \p complete, also convert the superclass,
  /// ivars and methods with their typedef'd signatures (which the ObjC runtime
  /// loses); otherwise produce a forward declaration.
  CompilerType ConvertObjCInterface(const clang::ObjCInterfaceDecl *decl,
                                    bool complete);

private:
  /// Populate the (already-created, registered) clike interface \p iface_ct
  /// from the complete module interface \p def: superclass, ivars, methods, and
  /// property accessor methods.
  void FillObjCInterface(const clang::ObjCInterfaceDecl *def,
                         CompilerType iface_ct);

  /// Add a single Objective-C method (from a module ObjCMethodDecl) to the
  /// clike interface being built, translating its return/parameter types.
  void AddObjCMethod(clike::ObjCInterfaceType &iface,
                     const clang::ObjCInterfaceDecl *def,
                     const clang::ObjCMethodDecl *method);

  ClangASTGenerator &m_generator;
  TypeSystemClike &m_target;
  clang::ASTContext &m_ast;

  /// Interfaces already created (forward or complete), keyed by definition (or
  /// canonical) decl, so a reference cycle terminates and identity is stable.
  llvm::DenseMap<const clang::ObjCInterfaceDecl *, CompilerType> m_objc_ifaces;
  /// Interfaces already fully populated (a subset of m_objc_ifaces' keys).
  llvm::DenseSet<const clang::ObjCInterfaceDecl *> m_objc_completed;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGTYPECONVERTER_H
