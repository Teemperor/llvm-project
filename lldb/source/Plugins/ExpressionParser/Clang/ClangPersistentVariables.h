//===-- ClangPersistentVariables.h ------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGPERSISTENTVARIABLES_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGPERSISTENTVARIABLES_H

#include "llvm/ADT/StringMap.h"

#include "ClangExpressionVariable.h"
#include "ClangModulesDeclVendor.h"

#include "lldb/Expression/ExpressionVariable.h"
#include <optional>
#include <string>
#include <vector>

namespace lldb_private {

class ClangASTImporter;
class ClangModulesDeclVendor;
class Target;
class TypeSystemClang;

/// \class ClangPersistentVariables ClangPersistentVariables.h
/// "lldb/Expression/ClangPersistentVariables.h" Manages persistent values
/// that need to be preserved between expression invocations.
///
/// A list of variables that can be accessed and updated by any expression.  See
/// ClangPersistentVariable for more discussion.  Also provides an increasing,
/// 0-based counter for naming result variables.
class ClangPersistentVariables
    : public llvm::RTTIExtends<ClangPersistentVariables,
                               PersistentExpressionState> {
public:
  // LLVM RTTI support
  static char ID;

  ClangPersistentVariables(std::shared_ptr<Target> target_sp);

  ~ClangPersistentVariables() override = default;

  std::shared_ptr<ClangASTImporter> GetClangASTImporter();
  std::shared_ptr<ClangModulesDeclVendor> GetClangModulesDeclVendor();

  /// Return the ClangModulesDeclVendor only if a module was already imported
  /// this session. Avoids creating the expensive vendor just to resolve an
  /// ordinary symbol-only function.
  std::shared_ptr<ClangModulesDeclVendor> GetExistingClangModulesDeclVendor() {
    return m_modules_decl_vendor_sp;
  }

  lldb::ExpressionVariableSP
  CreatePersistentVariable(const lldb::ValueObjectSP &valobj_sp) override;

  lldb::ExpressionVariableSP
  CreatePersistentVariable(ExecutionContextScope *exe_scope, std::string name,
                           const CompilerType &compiler_type,
                           lldb::ByteOrder byte_order,
                           uint32_t addr_byte_size) override;

  void RemovePersistentVariable(lldb::ExpressionVariableSP variable) override;

  std::string GetNextPersistentVariableName(bool is_error = false) override;

  /// Returns the next file name that should be used for user expressions.
  std::string GetNextExprFileName() {
    std::string name;
    name.append("<user expression ");
    name.append(std::to_string(m_next_user_file_id++));
    name.append(">");
    return name;
  }

  std::optional<CompilerType>
  GetCompilerTypeFromPersistentDecl(llvm::StringRef type_name) override;

  void RegisterPersistentDecl(llvm::StringRef name, clang::NamedDecl *decl,
                              std::shared_ptr<TypeSystemClang> ctx);

  clang::NamedDecl *GetPersistentDecl(llvm::StringRef name);

  /// Register a user-declared persistent type (e.g. `struct $foo {...};`)
  /// backed by a CompilerType instead of a clang::NamedDecl, since the
  /// TypeSystemClike path has no shared clang::ASTContext to keep a decl alive
  /// across expressions. Checked first by GetCompilerTypeFromPersistentDecl.
  void RegisterPersistentType(llvm::StringRef name, CompilerType type);

  /// Remember the source of a top-level expression that declares the
  /// functions or variables \p names. Unlike types, these can't be stored as a
  /// CompilerType, so the TypeSystemClike path re-injects the source into any
  /// later expression that references one of \p names.
  void RegisterTopLevelSource(std::vector<std::string> names,
                              std::string source, std::string filename);

  /// Return the concatenation, in declaration order, of every stored top-level
  /// source that (transitively) defines an identifier used in \p expr_text.
  /// If \p emit_line_markers is set, each source is preceded by a `#line`
  /// directive restoring its original file and line.
  std::string GetInjectedTopLevelSource(llvm::StringRef expr_text,
                                        bool emit_line_markers = false) const;

  void AddHandLoadedClangModule(ClangModulesDeclVendor::ModuleID module) {
    m_hand_loaded_clang_modules.push_back(module);
  }

  const ClangModulesDeclVendor::ModuleVector &GetHandLoadedClangModules() {
    return m_hand_loaded_clang_modules;
  }

protected:
  llvm::StringRef
  GetPersistentVariablePrefix(bool is_error = false) const override {
    return "$";
  }

private:
  /// The counter used by GetNextExprFileName.
  uint32_t m_next_user_file_id = 0;
  // The counter used by GetNextPersistentVariableName
  uint32_t m_next_persistent_variable_id = 0;

  struct PersistentDecl {
    /// The persistent decl.
    clang::NamedDecl *m_decl = nullptr;
    /// The TypeSystemClang for the ASTContext of m_decl.
    lldb::TypeSystemWP m_context;
  };

  typedef llvm::StringMap<PersistentDecl> PersistentDeclMap;
  PersistentDeclMap
      m_persistent_decls; ///< Persistent entities declared by the user.

  /// Persistent types declared by the user and backed by a CompilerType (the
  /// TypeSystemClike path), keyed by name (e.g. "$foo"). See
  /// RegisterPersistentType.
  llvm::StringMap<CompilerType> m_persistent_types;

  /// A top-level expression's raw source plus the function/variable names it
  /// declares. See RegisterTopLevelSource / GetInjectedTopLevelSource.
  struct TopLevelSource {
    std::vector<std::string> names;
    std::string source;
    /// The synthetic file name this expression was parsed under (e.g.
    /// "<user expression 8>"), restored via `#line` on re-injection.
    std::string filename;
  };
  /// Stored top-level sources, in declaration order (the order the user
  /// declared them, which is the order they must be re-emitted for C).
  std::vector<TopLevelSource> m_top_level_sources;

  ClangModulesDeclVendor::ModuleVector
      m_hand_loaded_clang_modules; ///< These are Clang modules we hand-loaded;
                                   ///these are the highest-
                                   ///< priority source for macros.
  std::shared_ptr<ClangASTImporter> m_ast_importer_sp;
  std::shared_ptr<ClangModulesDeclVendor> m_modules_decl_vendor_sp;
  std::shared_ptr<Target> m_target_sp;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGPERSISTENTVARIABLES_H
