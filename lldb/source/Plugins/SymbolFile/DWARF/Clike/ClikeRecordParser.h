//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKERECORDPARSER_H
#define LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKERECORDPARSER_H

#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"

#include "lldb/lldb-forward.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"

#include <cstdint>
#include <optional>
#include <vector>

class DWARFASTParserClike;

namespace lldb_private {
class TypeSystemClike;
namespace clike {
class Builder;
class ClassType;
class ObjCInterfaceType;
class RecordType;
class Type;
} // namespace clike
} // namespace lldb_private

/// Parses the record types of DWARFASTParserClike: C structs and unions, C++
/// classes and Objective-C interfaces. A record is first created from its DIE
/// as a forward declaration and only completed (fields, base classes, template
/// arguments, ...) on demand. Member functions are parsed separately (and
/// lazily) from the rest of the record.
class ClikeRecordParser {
public:
  ClikeRecordParser(DWARFASTParserClike &parser,
                    lldb_private::TypeSystemClike &ts);

  /// Create the (incomplete) record type described by the
  /// DW_TAG_structure_type, DW_TAG_class_type or DW_TAG_union_type
  /// \p die.
  lldb::TypeSP
  ParseStructureType(const lldb_private::plugin::dwarf::DWARFDIE &die);

  /// Complete the record \p compiler_type from its definition \p die.
  bool CompleteTypeFromDWARF(const lldb_private::plugin::dwarf::DWARFDIE &die,
                             lldb_private::Type *type,
                             const lldb_private::CompilerType &compiler_type);

  /// Parse the member functions of \p type, which must already have been
  /// completed via CompleteTypeFromDWARF. Member functions are parsed lazily,
  /// separate from record completion. Does nothing for non-record types.
  void CompleteMemberFunctionsFromDWARF(lldb_private::clike::Type &type);

private:
  /// Add the Objective-C methods of \p iface, from both its child method DIEs
  /// and the standalone method definitions found via the ObjC-method index.
  void CompleteObjCMethodsFromDWARF(
      lldb_private::clike::ObjCInterfaceType &iface,
      const lldb_private::plugin::dwarf::DWARFDIE &class_die,
      lldb_private::clike::Builder &ts);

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

  DWARFASTParserClike &m_parser;
  lldb_private::TypeSystemClike &m_ts;

  /// Maps each record completed via CompleteTypeFromDWARF to its defining DIE
  /// for CompleteMemberFunctionsFromDWARF. SymbolFileDWARF's forward-decl map
  /// can't be used as it's erased once completion starts.
  llvm::DenseMap<lldb_private::clike::Type *,
                 lldb_private::plugin::dwarf::DWARFDIE>
      m_record_defining_die;
};

#endif // LLDB_SOURCE_PLUGINS_SYMBOLFILE_DWARF_CLIKE_CLIKERECORDPARSER_H
