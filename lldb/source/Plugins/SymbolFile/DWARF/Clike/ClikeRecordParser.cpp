//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeRecordParser.h"

#include "ClikeDWARFUtils.h"
#include "DWARFASTParserClike.h"

#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"
#include "Plugins/SymbolFile/DWARF/DWARFDefines.h"
#include "Plugins/SymbolFile/DWARF/SymbolFileDWARF.h"

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Declaration.h"
#include "lldb/Symbol/CompilerType.h"
#include "lldb/Symbol/Type.h"

#include <vector>

using namespace lldb;
using namespace lldb_private;
using namespace lldb_private::plugin::dwarf;
using namespace llvm::dwarf;
using namespace lldb_private::plugin::dwarf::clike_dwarf;

ClikeRecordParser::ClikeRecordParser(DWARFASTParserClike &parser,
                                     TypeSystemClike &ts)
    : m_parser(parser), m_ts(ts) {}

TypeSP ClikeRecordParser::ParseStructureType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  // Record the fully-qualified, template-argument-bearing spelling of the type
  // (e.g. the instantiation "Wrapper<int>" or "std::__1::vector<int, ...>")
  // rather than the bare DW_AT_name ("Wrapper" / "vector").
  std::string name = GetDIEQualifiedName(die);
  std::optional<uint64_t> byte_size =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size);

  bool is_union = die.Tag() == DW_TAG_union_type;
  // Both `struct` and `class` are modeled by the same record type, so remember
  // the source keyword to reproduce it in display names (e.g. for an unnamed
  // record: "(unnamed struct)" vs "(unnamed class)").
  bool is_class_keyword = die.Tag() == DW_TAG_class_type;

  CompilerType compiler_type;
  {
    clike::Builder builder(m_ts);
    compiler_type = builder.CreateRecordType(
        builder.GetGlobalScope(), GetDIEUnqualifiedName(die), byte_size,
        is_union, is_class_keyword);
  }

  Declaration decl = GetDIEDeclaration(die);
  // Unlike the clike::Type, the lldb_private::Type is named with the bare
  // DW_AT_name (e.g. "valarray"), matching TypeSystemClang.
  TypeSP type_sp = dwarf->MakeType(
      die.GetID(), GetDIEUnqualifiedName(die), byte_size,
      /*context=*/nullptr, LLDB_INVALID_UID, Type::eEncodingIsUID, decl,
      compiler_type, Type::ResolveState::Forward);

  // Remember which DIE backs this (so far incomplete) record so that
  // SymbolFileDWARF::CompleteType can find it and call back into
  // CompleteTypeFromDWARF when the members are needed.
  if (std::optional<DIERef> die_ref = die.GetDIERef())
    dwarf->GetForwardDeclCompilerTypeToDIE().insert_or_assign(
        compiler_type.GetOpaqueQualType(), *die_ref);

  return type_sp;
}

/// A member or nested type of a record DIE, along with the DWARF reference to
/// its type.
struct ClikeRecordParser::RecordMemberInfo {
  enum class Kind { Field, NestedType } kind;
  llvm::StringRef name; // Field/nested-type name; else empty.
  uint64_t byte_offset = 0;
  DWARFDIE referencing_die;
  DWARFDIE type_die;
};

/// How a record is passed and returned by value according to its
/// DW_AT_calling_convention, or nullopt if it doesn't say.
static std::optional<clike::RecordType::ArgPassingKind>
GetArgPassingKind(const DWARFDIE &die) {
  switch (die.GetAttributeValueAsUnsigned(DW_AT_calling_convention,
                                          llvm::dwarf::DW_CC_normal)) {
  case llvm::dwarf::DW_CC_pass_by_value:
    return clike::RecordType::ArgPassingKind::PassByValue;
  case llvm::dwarf::DW_CC_pass_by_reference:
    return clike::RecordType::ArgPassingKind::CannotPassInRegs;
  default:
    return std::nullopt;
  }
}

void ClikeRecordParser::ParseDataMember(
    const DWARFDIE &die, std::vector<RecordMemberInfo> &members) {
  std::optional<uint64_t> data_member_location =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_data_member_location);
  members.push_back({RecordMemberInfo::Kind::Field, die.GetName(),
                     data_member_location.value_or(0), die,
                     die.GetAttributeValueAsReferenceDIE(DW_AT_type)});
}

/// Collect the members of the record \p die in declaration order, along with
/// the DWARF reference to each one's type. Only the (heavier) type resolution
/// in ResolveMemberTypes is structured to be spread out; this DWARF traversal
/// is not.
std::vector<ClikeRecordParser::RecordMemberInfo>
ClikeRecordParser::ParseRecordChildren(const DWARFDIE &die) {
  std::vector<RecordMemberInfo> members;
  for (DWARFDIE child : die.children()) {
    const dw_tag_t tag = child.Tag();
    if (tag == DW_TAG_member) {
      ParseDataMember(child, members);
    } else if (tag == DW_TAG_typedef || tag == DW_TAG_structure_type ||
               tag == DW_TAG_union_type || tag == DW_TAG_enumeration_type) {
      // A type declared inside this record. Resolving the child DIE itself
      // yields the nested type; data formatters look these up by name. Skip
      // anonymous ones.
      const char *nested_name = child.GetName();
      if (nested_name && nested_name[0])
        members.push_back({RecordMemberInfo::Kind::NestedType, nested_name,
                           /*byte_offset=*/0, die, child});
    }
  }
  return members;
}

std::vector<clike::Type *> ClikeRecordParser::ResolveMemberTypes(
    llvm::ArrayRef<RecordMemberInfo> members) {
  std::vector<clike::Type *> member_types;
  member_types.reserve(members.size());
  for (const RecordMemberInfo &member : members)
    member_types.push_back(m_parser.ResolveReferencedType(
        member.referencing_die, member.type_die));
  return member_types;
}

void ClikeRecordParser::AddRecordMember(clike::Builder &ts,
                                        clike::RecordType &record,
                                        const RecordMemberInfo &member,
                                        clike::Type *member_type) {
  switch (member.kind) {
  case RecordMemberInfo::Kind::Field:
    // Intern the member name through the type system's Context so its
    // storage is owned alongside the types (rather than pointing into DWARF
    // data).
    if (member_type)
      ts.AddField(record, ts.GetIdentifier(member.name), member_type,
                  member.byte_offset);
    break;
  case RecordMemberInfo::Kind::NestedType:
    if (member_type)
      ts.AddNestedType(record, ts.GetIdentifier(member.name), *member_type);
    break;
  }
}

bool ClikeRecordParser::CompleteTypeFromDWARF(
    const DWARFDIE &die, Type *type, const CompilerType &compiler_type) {
  if (!die)
    return false;

  if (!m_parser.IsSupportedDWARFVersion(die))
    return false;

  // A DW_TAG_structure/class/union DIE is always backed by a RecordType.
  clike::Type *clike_type =
      TypeSystemClike::GetClikeType(compiler_type.GetOpaqueQualType());
  if (!clike_type || !clike_type->IsAggregate())
    return false;
  auto &record = static_cast<clike::RecordType &>(*clike_type);

  // SymbolFileDWARF::CompleteType falls back to the declaration DIE if no
  // definition exists. Leave such a record incomplete so that e.g.
  // SBType::IsTypeComplete reports it correctly.
  if (die.GetAttributeValueAsUnsigned(DW_AT_declaration, 0))
    return false;

  // Mark complete up front so that a member whose type (indirectly) refers back
  // to this record doesn't recurse forever, and so that a re-entrant completion
  // of the same record bails out here.
  {
    clike::Builder ts(m_ts);
    if (record.IsComplete())
      return true;
    // A record created from a forward declaration has no size yet, so take it
    // from the definition DIE.
    if (!record.GetByteSize())
      if (std::optional<uint64_t> byte_size =
              die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size))
        ts.SetRecordByteSize(record, *byte_size);
    // An explicit `DW_AT_alignment` (e.g. from `alignas(...)`) cannot be
    // recovered from the size, so record it.
    if (std::optional<uint64_t> align =
            die.GetAttributeValueAsOptionalUnsigned(DW_AT_alignment))
      ts.SetRecordExplicitAlignmentInBits(record, *align * 8);
    ts.SetRecordComplete(record);

    // DW_AT_calling_convention says how the record is passed and returned by
    // value.
    if (std::optional<clike::RecordType::ArgPassingKind> kind =
            GetArgPassingKind(die))
      ts.SetRecordArgPassingKind(record, *kind);
  }

  std::vector<RecordMemberInfo> members = ParseRecordChildren(die);
  std::vector<clike::Type *> member_types = ResolveMemberTypes(members);

  // Integrate the resolved members into the record, in declaration order.
  clike::Builder ts(m_ts);
  for (size_t i = 0; i < members.size(); ++i)
    AddRecordMember(ts, record, members[i], member_types[i]);

  return true;
}
