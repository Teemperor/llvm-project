//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGASTGENERATOR_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGASTGENERATOR_H

#include "lldb/Symbol/CompilerType.h"
#include "lldb/lldb-forward.h"

#include "clang/AST/Type.h"
#include "llvm/ADT/DenseMap.h"

namespace clang {
class ASTContext;
class DeclContext;
} // namespace clang

namespace lldb_private {

class TypeSystemClike;

namespace clike {
class Type;
class PointerType;
class ReferenceType;
class CVQualifiedType;
class TypedefType;
class EnumType;
class ArrayType;
} // namespace clike

/// Translates types from the module-level TypeSystemClike (see the
/// clike::Type hierarchy) into a Clang AST, so that LLDB's Clang-based
/// expression parser can reason about them.
///
/// This is the TypeSystemClike counterpart of what the ASTImporter does for the
/// Clang module type system: it materializes clang::Decls/QualTypes for the
/// entities referenced by an expression. Unlike the importer, it never copies
/// from another Clang AST; it synthesizes the AST from scratch out of the
/// (Clang-AST-free) clike description, writing directly into a
/// clang::ASTContext. It intentionally does not depend on TypeSystemClang.
///
/// The generator also keeps the reverse mapping (generated Clang type ->
/// originating clike type) so an expression's result type can be
/// mapped back onto a TypeSystemClike type without ever translating Clang types
/// back.
class ClangASTGenerator {
  // Reads the reverse map (m_reverse) and the ASTContext to map generated
  // Clang types back to their clike origin.
  friend class ClangTypeConverter;

public:
  explicit ClangASTGenerator(clang::ASTContext &ast) : m_ast(ast) {}
  /// Translate \p clike_type (a CompilerType owned by a TypeSystemClike) into a
  /// clang::QualType. Returns a null QualType on failure.
  clang::QualType Generate(const CompilerType &clike_type);

  /// True while this generator is actively synthesizing clang decls. Adding a
  /// named decl to the (external-visible) translation unit makes clang
  /// reconcile that name against the external source; those reentrant lookups
  /// are internal bookkeeping, not genuine references from the expression, so
  /// callers use this to skip expensive global searches while it is set. See
  /// ClikeExpressionDeclMap::FindExternalVisibleDecls.
  bool IsGenerating() const { return m_generation_depth != 0; }

private:
  /// RAII marker for IsGenerating(): held for the duration of each public
  /// AST-synthesizing entry point (so nested/recursive generation stays
  /// "generating" until the outermost call returns).
  class GenerationGuard {
  public:
    explicit GenerationGuard(ClangASTGenerator &gen) : m_gen(gen) {
      ++m_gen.m_generation_depth;
    }
    ~GenerationGuard() { --m_gen.m_generation_depth; }
    GenerationGuard(const GenerationGuard &) = delete;
    GenerationGuard &operator=(const GenerationGuard &) = delete;

  private:
    ClangASTGenerator &m_gen;
  };

  /// Generate the clang type for \p clike_type, which is owned by \p ts.
  clang::QualType GenerateType(TypeSystemClike &ts, clike::Type *clike_type);

  /// GenerateType for the individual kinds of clike types.
  /// @{
  clang::QualType GeneratePointerType(TypeSystemClike &ts,
                                      clike::PointerType *ptr);
  clang::QualType GenerateReferenceType(TypeSystemClike &ts,
                                        clike::ReferenceType *ref);
  clang::QualType GenerateArrayType(TypeSystemClike &ts, clike::ArrayType *arr);
  clang::QualType GenerateTypedefType(TypeSystemClike &ts,
                                      clike::TypedefType *td,
                                      clang::DeclContext *decl_ctx);
  clang::QualType GenerateCVQualifiedType(TypeSystemClike &ts,
                                          clike::CVQualifiedType *cv);
  clang::QualType GenerateEnumType(TypeSystemClike &ts, clike::EnumType *en,
                                   clang::DeclContext *decl_ctx);
  /// @}

  /// Map a clike builtin type to a Clang builtin QualType.
  clang::QualType GenerateBuiltin(clike::Type *clike_type);

  clang::ASTContext &m_ast;

  /// Nonzero while inside a public AST-synthesizing entry point. See
  /// IsGenerating() / GenerationGuard.
  unsigned m_generation_depth = 0;

  /// clike::Type -> produced clang QualType (opaque pointer).
  llvm::DenseMap<clike::Type *, void *> m_generated;
  /// Reverse map: opaque QualType (quals included) -> originating
  /// clike::Type, so cv-qualified variants stay distinct.
  llvm::DenseMap<void *, clike::Type *> m_reverse;

  /// The TypeSystemClike that actually owns each clike::Type reachable
  /// through m_reverse (i.e. the `ts` GenerateType was called with for it).
  /// ConvertViaReverseMap must build the returned CompilerType against this
  /// TypeSystem rather than always m_target: a type that merely passed through
  /// the expression (e.g. the plain DeclRefExpr type of a local variable) keeps
  /// pointing at the same clike::Type node its owning module parsed,
  /// and that node's completion state lives in that module's TypeSystemClike
  /// (SymbolFile, forward-decl map, etc.) -- tagging it with m_target instead
  /// would silently make it uncompletable (m_target, the scratch
  /// TypeSystemClike, has no SymbolFile of its own). Only a type the parser or
  /// this generator actually synthesized into the scratch TS (ConvertRecord et
  /// al., which don't go through this map) should carry m_target.
  llvm::DenseMap<clike::Type *, TypeSystemClike *> m_type_owner;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGASTGENERATOR_H
