//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_DWARFASTPARSERCLIKE_H
#define LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_DWARFASTPARSERCLIKE_H

#include "DWARFASTParser.h"
#include "DWARFDIE.h"

#include "lldb/Utility/ConstString.h"

#include "llvm/ADT/DenseMap.h"

#include <mutex>
#include <utility>
#include <vector>

namespace lldb_private {
class TypeSystemClike;
namespace clike {
class Type;
class RecordType;
class ClassType;
class ObjCInterfaceType;
class DeclarationContext;
class FunctionScope;
class Builder;
} // namespace clike
} // namespace lldb_private

/// Parses DWARF debug info into TypeSystemClike types. This is the
/// TypeSystemClike counterpart of DWARFASTParserClang.
class DWARFASTParserClike
    : public llvm::RTTIExtends<DWARFASTParserClike,
                               lldb_private::plugin::dwarf::DWARFASTParser> {
public:
  DWARFASTParserClike(lldb_private::TypeSystemClike &ts);

  ~DWARFASTParserClike() override;

  // LLVM RTTI support
  static char ID;

  /// Returns a new parser for \p type_system if it is a TypeSystemClike.
  static std::unique_ptr<DWARFASTParser>
  CreateInstance(lldb_private::TypeSystem &type_system);

  // DWARFASTParser interface.
  lldb::TypeSP
  ParseTypeFromDWARF(const lldb_private::SymbolContext &sc,
                     const lldb_private::plugin::dwarf::DWARFDIE &die,
                     bool *type_is_new_ptr) override;

  lldb_private::ConstString ConstructDemangledNameFromDWARF(
      const lldb_private::plugin::dwarf::DWARFDIE &die) override;

  lldb_private::Function *
  ParseFunctionFromDWARF(lldb_private::CompileUnit &comp_unit,
                         const lldb_private::plugin::dwarf::DWARFDIE &die,
                         lldb_private::AddressRanges func_ranges) override;

  bool CompleteTypeFromDWARF(
      const lldb_private::plugin::dwarf::DWARFDIE &die,
      lldb_private::Type *type,
      const lldb_private::CompilerType &compiler_type) override;

  /// Parse the member functions of \p type, which must already have been
  /// completed via CompleteTypeFromDWARF. Member functions are parsed lazily,
  /// separate from record completion. Does nothing for non-record types.
  void CompleteMemberFunctionsFromDWARF(lldb_private::clike::Type &type);

  /// Add the Objective-C methods of \p iface, from both its child method DIEs
  /// and the standalone method definitions found via the ObjC-method index.
  void CompleteObjCMethodsFromDWARF(
      lldb_private::clike::ObjCInterfaceType &iface,
      const lldb_private::plugin::dwarf::DWARFDIE &class_die,
      lldb_private::clike::Builder &ts);

  lldb_private::CompilerDecl GetDeclForUIDFromDWARF(
      const lldb_private::plugin::dwarf::DWARFDIE &die) override {
    return lldb_private::CompilerDecl();
  }

  lldb_private::CompilerDeclContext GetDeclContextForUIDFromDWARF(
      const lldb_private::plugin::dwarf::DWARFDIE &die) override;

  lldb_private::CompilerDeclContext GetDeclContextContainingUIDFromDWARF(
      const lldb_private::plugin::dwarf::DWARFDIE &die) override;

  /// The DIE backing \p block, looking through a debug map to the owning
  /// object file if needed. Returns an invalid DIE if \p block isn't backed by
  /// DWARF.
  static lldb_private::plugin::dwarf::DWARFDIE
  GetDIEForBlock(lldb_private::Block &block);

  /// Collect the namespaces nominated by using-directives
  /// (DW_TAG_imported_module) in scope at \p block_die and its enclosing
  /// scopes up to the compile unit, innermost-first.
  void CollectUsingDirectiveNamespaces(
      const lldb_private::plugin::dwarf::DWARFDIE &block_die,
      std::vector<lldb_private::CompilerDeclContext> &namespaces);

  /// Collect the using-declarations (DW_TAG_imported_declaration) in scope at
  /// \p block_die and its enclosing scopes up to the compile unit,
  /// innermost-first, as pairs of the imported name and the namespace that
  /// declares the entity.
  void CollectUsingDeclarations(
      const lldb_private::plugin::dwarf::DWARFDIE &block_die,
      std::vector<std::pair<lldb_private::ConstString,
                            lldb_private::CompilerDeclContext>> &decls);

  /// If \p function_die is a C++ member function (its semantic parent is a
  /// class/struct/union), return the owning class' CompilerType; otherwise an
  /// invalid CompilerType. Works for static member functions too, which have no
  /// `this` pointer to derive the class from.
  /// Implements TypeSystemClike::DeclContextFindDeclByName for namespaces and
  /// types.
  std::vector<lldb_private::CompilerDecl>
  FindDeclsByName(const lldb_private::clike::DeclarationContext *ctx,
                  llvm::StringRef name, bool ignore_using_decls,
                  lldb_private::CompilerContextKind kinds);

  lldb_private::CompilerType GetOwningClassForFunctionFromDWARF(
      const lldb_private::plugin::dwarf::DWARFDIE &function_die);

  void EnsureAllDIEsInDeclContextHaveBeenParsed(
      lldb_private::CompilerDeclContext decl_context) override {}

  std::string
  GetDIEClassTemplateParams(lldb_private::plugin::dwarf::DWARFDIE die) override;

  // TypeSystemClike doesn't import types from another AST, so it can't complete
  // types that way.
  bool CanCompleteTypeFromImporter(
      const lldb_private::CompilerType &compiler_type) override {
    return false;
  }

  bool CompleteTypeFromImporter(
      const lldb_private::CompilerType &compiler_type) override {
    return false;
  }

  void MapDeclDIEToDefDIE(
      const lldb_private::plugin::dwarf::DWARFDIE &decl_die,
      const lldb_private::plugin::dwarf::DWARFDIE &def_die) override {}

  // TypeSystemClike doesn't track clang decl contexts.
  void *GetCachedDeclContext(
      const lldb_private::plugin::dwarf::DWARFDIE &die) override {
    return nullptr;
  }

  void LinkCachedDeclContextToDIE(
      void *decl_ctx,
      const lldb_private::plugin::dwarf::DWARFDIE &die) override {}

private:
  /// Returns false (warning once per module) for a DIE from a unit older than
  /// DWARF 4. DWARF 2/3 encode things like bitfield offsets differently, and
  /// reading them as DWARF 4 would silently produce wrongly laid out types.
  bool
  IsSupportedDWARFVersion(const lldb_private::plugin::dwarf::DWARFDIE &die);

  /// Warned about an unsupported DWARF version already; see
  /// IsSupportedDWARFVersion.
  std::once_flag m_unsupported_version_warning;

  lldb::TypeSP ParseBaseType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParseUnspecifiedType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParseStructureType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  /// If \p die is nested in a DW_TAG_module (a -gmodules/PCH container), find
  /// and return the type it names in the external module/PCH DWARF -- the
  /// definition of a forward-declared record or enum, or a typedef there. Null
  /// if not applicable.
  lldb::TypeSP FindClangModuleDefinitionType(
      const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP ParseArrayType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParsePointerType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  /// Given the block-literal struct DIE of an Apple "blocks" pointer (the DIE
  /// carrying DW_AT_APPLE_block), return the block's function type by following
  /// its `__FuncPtr` member. Returns an invalid CompilerType if the struct
  /// doesn't have the expected shape.
  lldb_private::CompilerType
  ParseBlockFunctionType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParseReferenceType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParsePointerToMemberType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP ParseTypedef(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParseCVQualifiedType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParsePtrAuthType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParseAtomicType(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP ParseEnum(const lldb_private::plugin::dwarf::DWARFDIE &die);
  lldb::TypeSP
  ParseFunctionType(const lldb_private::plugin::dwarf::DWARFDIE &die);

  /// Resolve a DWARF type reference to its TypeSystemClike node, or nullptr.
  /// May run on a worker thread while completing a record, so it accesses the
  /// type system through TypeSystemClike's lock.
  lldb_private::clike::Type *ResolveReferencedType(
      const lldb_private::plugin::dwarf::DWARFDIE &referencing_die,
      const lldb_private::plugin::dwarf::DWARFDIE &type_die);

  // Helpers of CompleteTypeFromDWARF.
  struct RecordMemberInfo;
  struct RecordChildren;
  struct FieldLayoutState;
  static RecordChildren
  ParseRecordChildren(const lldb_private::plugin::dwarf::DWARFDIE &die,
                      const lldb_private::clike::RecordType &record);
  static void ParseBaseClass(const lldb_private::plugin::dwarf::DWARFDIE &die,
                             RecordChildren &children);
  static void
  ParseTemplateParameter(const lldb_private::plugin::dwarf::DWARFDIE &param,
                         std::vector<RecordMemberInfo> &members);
  static void ParseDataMember(const lldb_private::plugin::dwarf::DWARFDIE &die,
                              RecordChildren &children);
  static void
  ParseStaticDataMember(const lldb_private::plugin::dwarf::DWARFDIE &die,
                        std::vector<RecordMemberInfo> &members);
  std::vector<lldb_private::clike::Type *>
  ResolveMemberTypes(llvm::ArrayRef<RecordMemberInfo> members);
  bool CompleteAndCheckPolymorphic(lldb_private::clike::Type *base);
  bool InheritsPolymorphicBase(
      llvm::ArrayRef<RecordMemberInfo> members,
      llvm::ArrayRef<lldb_private::clike::Type *> member_types);
  bool HasNearlyEmptyPolymorphicBase(
      llvm::ArrayRef<RecordMemberInfo> members,
      llvm::ArrayRef<lldb_private::clike::Type *> member_types,
      uint64_t ptr_bits);
  std::optional<uint64_t> GetBasesExtentInBits(
      llvm::ArrayRef<RecordMemberInfo> members,
      llvm::ArrayRef<lldb_private::clike::Type *> member_types);
  bool CanPadBeforeFirstField(
      llvm::ArrayRef<RecordMemberInfo> members,
      llvm::ArrayRef<lldb_private::clike::Type *> member_types,
      uint64_t &leading_extent_bits);
  static void AddRecordMember(lldb_private::clike::Builder &ts,
                              lldb_private::clike::RecordType &record,
                              const RecordMemberInfo &member,
                              lldb_private::clike::Type *member_type,
                              FieldLayoutState &layout);
  static void AddRecordField(lldb_private::clike::Builder &ts,
                             lldb_private::clike::RecordType &record,
                             const RecordMemberInfo &member,
                             lldb_private::clike::Type &member_type,
                             FieldLayoutState &layout);
  static void AddStaticDataMember(lldb_private::clike::Builder &ts,
                                  lldb_private::clike::ClassType &clike_class,
                                  const RecordMemberInfo &member,
                                  lldb_private::clike::Type &member_type);

  struct FoundDecls;
  void LookupDeclsInScope(const lldb_private::clike::DeclarationContext *scope,
                          llvm::StringRef name, FoundDecls &found);

  lldb_private::TypeSystemClike &m_ts;
  /// The DIE of the function whose body each FunctionScope handed out by
  /// GetDeclContextForUIDFromDWARF is, for the `using` directives in it.
  std::mutex m_function_scope_die_mutex;
  llvm::DenseMap<const lldb_private::clike::FunctionScope *,
                 lldb_private::plugin::dwarf::DWARFDIE>
      m_function_scope_die;

  /// Nonzero inside CompleteTypeFromDWARF/CompleteMemberFunctionsFromDWARF,
  /// i.e. while this thread holds TypeSystemClike's write lock. Call sites
  /// reachable both with and without the lock use this to pick the
  /// "AssumingWriteLocked" entry point instead of deadlocking.
  unsigned m_completion_depth = 0;

  /// Maps each record completed via CompleteTypeFromDWARF to its defining DIE
  /// for CompleteMemberFunctionsFromDWARF. SymbolFileDWARF's forward-decl map
  /// can't be used as it's erased once completion starts.
  llvm::DenseMap<lldb_private::clike::Type *,
                 lldb_private::plugin::dwarf::DWARFDIE>
      m_record_defining_die;
};

#endif // LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_DWARFASTPARSERCLIKE_H
