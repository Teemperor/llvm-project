//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATOR_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATOR_H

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

/// Synthesizes a Clang AST from TypeSystemClike types for LLDB's Clang-based
/// expression parser. Unlike the ASTImporter it never copies from another Clang
/// AST and doesn't depend on TypeSystemClang. Records are completed lazily, and
/// generated types are mapped back to their clike origin.
class ClangASTGenerator {
  // Reads the reverse map (m_reverse / m_cross_module_complete) and the
  // ASTContext to map generated Clang types back to their clike origin.
  friend class ClangTypeConverter;

public:
  explicit ClangASTGenerator(clang::ASTContext &ast) : m_ast(ast) {}
  /// Translate \p clike_type (a CompilerType owned by a TypeSystemClike) into a
  /// clang::QualType. Returns a null QualType on failure.
  clang::QualType Generate(const CompilerType &clike_type);

  /// True while this generator is synthesizing decls. Adding decls to the
  /// translation unit triggers reentrant external lookups, which can be
  /// skipped while this is set.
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
  clang::QualType GenerateType(TypeSystemClike &ts, clike::Type &clike_type);

  /// GenerateType for the individual kinds of clike types.
  /// @{
  clang::QualType GeneratePointerType(TypeSystemClike &ts,
                                      clike::PointerType &ptr);
  clang::QualType GenerateReferenceType(TypeSystemClike &ts,
                                        clike::ReferenceType &ref);
  clang::QualType GenerateArrayType(TypeSystemClike &ts, clike::ArrayType &arr);
  clang::QualType GenerateTypedefType(TypeSystemClike &ts,
                                      clike::TypedefType &td,
                                      clang::DeclContext *decl_ctx);
  clang::QualType GenerateCVQualifiedType(TypeSystemClike &ts,
                                          clike::CVQualifiedType &cv);
  clang::QualType GenerateEnumType(TypeSystemClike &ts, clike::EnumType &en,
                                   clang::DeclContext *decl_ctx);
  /// @}

  /// Map a clike builtin type to a Clang builtin QualType.
  clang::QualType GenerateBuiltin(const clike::Type &clike_type);

  clang::ASTContext &m_ast;

  /// Nonzero while inside a public AST-synthesizing entry point. See
  /// IsGenerating() / GenerationGuard.
  unsigned m_generation_depth = 0;

  /// clike::Type -> produced clang QualType (opaque pointer).
  llvm::DenseMap<clike::Type *, void *> m_generated;
  /// Reverse map: opaque QualType (quals included) -> originating
  /// clike::Type, so cv-qualified variants stay distinct.
  llvm::DenseMap<void *, clike::Type *> m_reverse;

  /// The TypeSystemClike owning each clike::Type in m_reverse, which holds its
  /// completion state (the scratch one has no SymbolFile).
  llvm::DenseMap<clike::Type *, TypeSystemClike *> m_type_owner;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATOR_H
