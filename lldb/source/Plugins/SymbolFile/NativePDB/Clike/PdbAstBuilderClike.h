//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_SYMBOLFILE_NATIVEPDB_CLIKE_PDBASTBUILDERCLIKE_H
#define LLDB_SOURCE_PLUGINS_SYMBOLFILE_NATIVEPDB_CLIKE_PDBASTBUILDERCLIKE_H

#include "Plugins/SymbolFile/NativePDB/PdbAstBuilder.h"
#include "Plugins/TypeSystem/Clike/SymbolFileParser.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/DebugInfo/CodeView/CodeView.h"
#include "llvm/DebugInfo/CodeView/TypeIndex.h"

#include <string>
#include <utility>

namespace llvm::codeview {
class AliasRecord;
class ArrayRecord;
class EnumRecord;
class ModifierRecord;
class PointerRecord;
class TagRecord;
} // namespace llvm::codeview

namespace lldb_private {
class TypeSystemClike;

namespace clike {
class Builder;
class ClassType;
class DeclarationContext;
class Namespace;
class RecordType;
} // namespace clike

namespace npdb {
struct CVTagRecord;
class PdbIndex;
class SymbolFileNativePDB;

/// Builds TypeSystemClike types from PDB.
class PdbAstBuilderClike
    : public llvm::RTTIExtends<PdbAstBuilderClike, PdbAstBuilder>,
      public clike::SymbolFileParser {
public:
  // LLVM RTTI support
  static char ID;

  explicit PdbAstBuilderClike(TypeSystemClike &ts);
  ~PdbAstBuilderClike() override;

  /// Returns a new builder for \p type_system if it is a TypeSystemClike.
  static std::unique_ptr<PdbAstBuilder> CreateInstance(TypeSystem &type_system);

  // PdbAstBuilder interface.
  CompilerDecl GetOrCreateDeclForUid(PdbSymUid uid) override;
  CompilerDeclContext GetOrCreateDeclContextForUid(PdbSymUid uid) override;
  CompilerDeclContext GetParentDeclContext(PdbSymUid uid) override;

  // TypeSystemClike has no decls for functions, blocks and variables.
  void EnsureFunction(PdbCompilandSymId func_id) override {}
  void EnsureInlinedFunction(PdbCompilandSymId inlinesite_id) override {}
  void EnsureBlock(PdbCompilandSymId block_id) override {}
  void EnsureVariable(PdbCompilandSymId scope_id,
                      PdbCompilandSymId var_id) override {}
  void EnsureVariable(PdbGlobalSymId var_id) override {}

  CompilerType GetOrCreateType(PdbTypeSymId type) override;
  CompilerType GetOrCreateTypedefType(PdbGlobalSymId id) override;
  bool CompleteType(CompilerType ct) override;

  void ParseDeclsForContext(CompilerDeclContext context) override {}

  CompilerDeclContext FindNamespaceDecl(CompilerDeclContext parent_ctx,
                                        llvm::StringRef name) override;

  std::string GetQualifiedName(llvm::StringRef name) override;

  void Dump(Stream &stream, llvm::StringRef filter, bool show_color) override;

  // clike::SymbolFileParser interface.
  void CompleteMemberFunctions(clike::Type &type) override {}
  /// CodeView doesn't describe using-directives and declarations.
  std::vector<CompilerDeclContext>
  GetUsingDirectiveNamespaces(Block &block) override {
    return {};
  }
  std::vector<std::pair<ConstString, CompilerDeclContext>>
  GetUsingDeclarations(Block &block) override {
    return {};
  }
  clike::UsingDecls GetUsingDecls(const clike::FunctionScope &function_scope,
                                  llvm::StringRef name) override {
    return {};
  }
  CompilerType GetOwningClassForFunction(Block &function_block) override {
    return {};
  }

private:
  using DeclInfo = std::pair<const clike::DeclarationContext *, std::string>;

  SymbolFileNativePDB &GetPdb();
  PdbIndex &GetIndex();

  CompilerType CreateType(PdbTypeSymId type);
  CompilerType CreateSimpleType(llvm::codeview::TypeIndex ti);
  CompilerType CreatePointerType(const llvm::codeview::PointerRecord &pointer);
  CompilerType
  CreateModifierType(const llvm::codeview::ModifierRecord &modifier);
  CompilerType CreateArrayType(const llvm::codeview::ArrayRecord &array);
  CompilerType CreateAliasType(const llvm::codeview::AliasRecord &alias);
  CompilerType CreateEnumType(PdbTypeSymId id,
                              const llvm::codeview::EnumRecord &record);
  CompilerType CreateRecordType(PdbTypeSymId id, const CVTagRecord &record);
  CompilerType
  CreateFunctionType(llvm::codeview::TypeIndex args_type_idx,
                     llvm::codeview::TypeIndex return_type_idx,
                     llvm::codeview::CallingConvention calling_convention);

  /// The record type \p ti resolves to, or null if it isn't a record.
  clike::RecordType *GetOrCreateRecordType(llvm::codeview::TypeIndex ti);

  /// The scope a tag type is declared in and its name within that scope.
  DeclInfo CreateDeclInfoForType(const llvm::codeview::TagRecord &record,
                                 llvm::codeview::TypeIndex ti);
  /// The scope and the unqualified name of the CodeView qualified name
  /// \p name. A scope that names a known record is that record, otherwise the
  /// scopes are namespaces.
  DeclInfo CreateDeclInfoForUndecoratedName(llvm::StringRef name);
  const clike::Namespace &GetOrCreateNamespace(llvm::StringRef name,
                                               const clike::Namespace *parent);

  /// The scope the function \p func_id is declared in.
  const clike::DeclarationContext *
  GetDeclContextForFunction(PdbCompilandSymId func_id);
  /// The scope of the body of the function, inline site or block \p id.
  const clike::DeclarationContext *GetFunctionScope(PdbCompilandSymId id);
  /// The scope of the body of the function named \p qualified_name, or null
  /// if there is no such function.
  const clike::DeclarationContext *
  FindFunctionScope(llvm::StringRef qualified_name);
  /// The innermost scope \p uid is declared in.
  const clike::DeclarationContext *GetParentScope(PdbSymUid uid);

  bool CompleteRecord(clike::RecordType &record);

  CompilerDeclContext
  ToCompilerDeclContext(const clike::DeclarationContext *ctx);

  TypeSystemClike &m_ts;
  llvm::DenseMap<lldb::user_id_t, CompilerType> m_uid_to_type;
  /// The PDB type each record created from a tag record was created from.
  llvm::DenseMap<const clike::RecordType *, PdbTypeSymId> m_record_to_id;
  /// All namespaces seen, and the namespaces directly in each namespace (null
  /// for the global scope).
  llvm::SetVector<const clike::Namespace *> m_known_namespaces;
  llvm::DenseMap<const clike::Namespace *,
                 llvm::SetVector<const clike::Namespace *>>
      m_child_namespaces;
};

} // namespace npdb
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_SYMBOLFILE_NATIVEPDB_CLIKE_PDBASTBUILDERCLIKE_H
