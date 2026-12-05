//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeRecordParser.h"

#include "ClikeDWARFUtils.h"
#include "ClikeDeclContext.h"
#include "DWARFASTParserClike.h"

#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"
#include "Plugins/SymbolFile/DWARF/DWARFDefines.h"
#include "Plugins/SymbolFile/DWARF/SymbolFileDWARF.h"
#include "Plugins/SymbolFile/DWARF/SymbolFileDWARFDebugMap.h"

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Declaration.h"
#include "lldb/Symbol/CompilerType.h"
#include "lldb/Symbol/Type.h"

#include <algorithm>
#include <vector>

using namespace lldb;
using namespace lldb_private;
using namespace lldb_private::plugin::dwarf;
using namespace llvm::dwarf;
using namespace lldb_private::plugin::dwarf::clike_dwarf;

ClikeRecordParser::ClikeRecordParser(DWARFASTParserClike &parser,
                                     TypeSystemClike &ts)
    : m_parser(parser), m_ts(ts) {}

/// True if the record \p die is an anonymous struct/union, i.e. an unnamed
/// record that is the type of an unnamed, non-bitfield member of its parent
/// record (unlike `struct { int x; } m;`).
static bool IsAnonymousStructOrUnion(const DWARFDIE &die) {
  if (die.GetName())
    return false;
  DWARFDIE parent = die.GetParent();
  switch (parent.Tag()) {
  case DW_TAG_structure_type:
  case DW_TAG_class_type:
  case DW_TAG_union_type:
    break;
  default:
    return false;
  }
  for (DWARFDIE child : parent.children())
    if (child.Tag() == DW_TAG_member && !child.GetName() &&
        !child.GetAttributeValueAsOptionalUnsigned(DW_AT_bit_size) &&
        child.GetReferencedDIE(DW_AT_type) == die)
      return true;
  return false;
}

TypeSP ClikeRecordParser::ParseStructureType(const DWARFDIE &die) {
  // A record forward-declared inside a DW_TAG_module has its definition in
  // the external module/PCH DWARF. Use that so the record is completable
  // outside the expression evaluator too.
  if (die.GetAttributeValueAsUnsigned(DW_AT_declaration, 0))
    if (TypeSP module_def = m_parser.FindClangModuleDefinitionType(die))
      return module_def;

  SymbolFileDWARF *dwarf = die.GetDWARF();

  // Record the fully-qualified, template-argument-bearing spelling of the type
  // (e.g. the instantiation "Wrapper<int>" or "std::__1::vector<int, ...>")
  // rather than the bare DW_AT_name ("Wrapper" / "vector").
  std::string name = GetDIEQualifiedName(die);
  std::optional<uint64_t> byte_size =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size);

  // An Objective-C class (`@interface`) carries DW_AT_APPLE_runtime_class. It
  // is modeled by a dedicated ObjCInterfaceType (ivars are added as fields)
  // rather than a C/C++ record.
  const bool is_objc_class =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_APPLE_runtime_class)
          .has_value();
  if (is_objc_class) {
    // A CU that only uses an ObjC class emits an incomplete stub without
    // ivars. Return the complete definition from the implementing CU instead.
    const bool is_complete_objc_class =
        die.GetAttributeValueAsUnsigned(DW_AT_APPLE_objc_complete_type, 0) != 0;
    if (!is_complete_objc_class && !name.empty()) {
      TypeSP complete = dwarf->FindCompleteObjCDefinitionTypeForDIE(
          die, ConstString(name), true);
      if (!complete)
        if (SymbolFileDWARFDebugMap *debug_map = dwarf->GetDebugMapSymfile())
          complete = debug_map->FindCompleteObjCDefinitionTypeForDIE(
              die, ConstString(name), true);
      if (complete)
        return complete;
    }

    CompilerType compiler_type;
    {
      clike::Builder builder(m_ts);
      compiler_type = builder.CreateObjCInterfaceType(
          BuildTypeDeclContext(die, builder), GetDIEUnqualifiedName(die),
          byte_size);
    }

    Declaration decl = GetDIEDeclaration(die);
    TypeSP type_sp = dwarf->MakeType(
        die.GetID(), name, byte_size, /*context=*/nullptr, LLDB_INVALID_UID,
        Type::eEncodingIsUID, decl, compiler_type, Type::ResolveState::Forward);
    if (std::optional<DIERef> die_ref = die.GetDIERef())
      dwarf->GetForwardDeclCompilerTypeToDIE().insert_or_assign(
          compiler_type.GetOpaqueQualType(), *die_ref);
    return type_sp;
  }

  bool is_union = die.Tag() == DW_TAG_union_type;
  // Both `struct` and `class` are modeled by the same record type, so remember
  // the source keyword to reproduce it in display names (e.g. for an unnamed
  // record: "(unnamed struct)" vs "(unnamed class)").
  bool is_class_keyword = die.Tag() == DW_TAG_class_type;

  CompilerType compiler_type;
  {
    clike::Builder builder(m_ts);
    compiler_type = builder.CreateRecordType(
        BuildTypeDeclContext(die, builder), GetDIEUnqualifiedName(die),
        byte_size, is_union, is_class_keyword, IsAnonymousStructOrUnion(die));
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
  uint32_t bit_size = 0; // DW_AT_bit_size of a bitfield member (0 if none).
  // DW_AT_data_bit_offset of a bitfield member, or UINT64_MAX if absent.
  uint64_t data_bit_offset = UINT64_MAX;
};

/// Compilers omit unnamed bitfields from DWARF. To make the gaps between
/// bitfields visible, track where the previous field ended and synthesize a
/// padding member whenever a bitfield starts past that point.
struct ClikeRecordParser::FieldLayoutState {
  clike::Type *padding_type = nullptr;
  // State of the previous field, in absolute bits from the start of the record.
  uint64_t last_field_end = 0;
  bool seen_field = false;
  // Whether `last_field_end` is known. After a member whose type has no known
  // size yet, the gap before a following bitfield can't be computed, and
  // padding derived from it would be bogusly wide.
  bool last_field_end_known = true;

  // Advance the running field-end used for gap detection. A field with a
  // known end that reaches past everything seen so far makes the running end
  // trustworthy again; an unsized one leaves it unknown.
  void Advance(uint64_t end, bool end_known) {
    if (end > last_field_end || !seen_field) {
      last_field_end = end;
      last_field_end_known = end_known;
    } else if (!end_known) {
      last_field_end_known = false;
    }
    seen_field = true;
  }
};

/// The synthetic padding member is an `int` (matching TypeSystemClang, which
/// uses a signed word-width builtin).
static constexpr uint64_t kPaddingWordWidth = 32;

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
  std::optional<uint64_t> data_bit_offset =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_data_bit_offset);
  members.push_back({RecordMemberInfo::Kind::Field, die.GetName(),
                     data_member_location.value_or(0), die,
                     die.GetAttributeValueAsReferenceDIE(DW_AT_type),
                     /*bit_size=*/
                     static_cast<uint32_t>(
                         die.GetAttributeValueAsUnsigned(DW_AT_bit_size, 0)),
                     data_bit_offset.value_or(UINT64_MAX)});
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

/// Fill the gap [gap_start, gap_end) (in bits) in \p record with synthetic
/// unnamed bitfields of type \p padding_type.
static void AddPaddingBitfields(clike::Builder &ts, clike::RecordType &record,
                                clike::Type &padding_type, uint64_t gap_start,
                                uint64_t gap_end) {
  // Emit the padding one storage unit at a time: a gap can be wider than the
  // padding type, and a bitfield wider than its storage unit can neither be
  // laid out nor extracted.
  for (uint64_t pad_pos = gap_start; pad_pos < gap_end;) {
    uint32_t pad_bit_in_word =
        static_cast<uint32_t>(pad_pos % kPaddingWordWidth);
    uint64_t pad_bits = std::min<uint64_t>(gap_end - pad_pos,
                                           kPaddingWordWidth - pad_bit_in_word);
    ts.AddField(record, ts.GetIdentifier(llvm::StringRef()), &padding_type,
                (pad_pos - pad_bit_in_word) / 8,
                static_cast<uint32_t>(pad_bits), pad_bit_in_word);
    pad_pos += pad_bits;
  }
}

void ClikeRecordParser::AddRecordField(clike::Builder &ts,
                                       clike::RecordType &record,
                                       const RecordMemberInfo &member,
                                       clike::Type &member_type,
                                       FieldLayoutState &layout) {
  // For a bitfield, translate the DWARF bit position into the storage unit's
  // byte offset plus the bit offset within it (mirroring TypeSystemClang and
  // what GetChildAtIndex expects).
  uint64_t byte_offset = member.byte_offset;
  uint32_t bitfield_bit_size = 0;
  uint32_t bitfield_bit_offset = 0;
  // Absolute bit offset/end of this field within the record, used to detect
  // unnamed-bitfield gaps.
  uint64_t abs_bit_offset;
  uint64_t this_bit_size;
  // Whether this field's end (offset + size) is known; see
  // `FieldLayoutState::last_field_end_known`.
  bool this_field_end_known = true;
  const bool is_bitfield = member.bit_size > 0;
  if (is_bitfield) {
    bitfield_bit_size = member.bit_size;
    abs_bit_offset = member.data_bit_offset != UINT64_MAX
                         ? member.data_bit_offset
                         : member.byte_offset * 8;
    this_bit_size = member.bit_size;
    uint64_t storage_bits = member_type.GetByteSize().value_or(0) * 8;
    if (storage_bits) {
      bitfield_bit_offset = abs_bit_offset % storage_bits;
      byte_offset = (abs_bit_offset - bitfield_bit_offset) / 8;
    } else {
      byte_offset = abs_bit_offset / 8;
    }
  } else {
    abs_bit_offset = member.byte_offset * 8;
    std::optional<uint64_t> member_byte_size = member_type.GetByteSize();
    this_bit_size = member_byte_size.value_or(0) * 8;
    this_field_end_known = member_byte_size.has_value();
  }

  // Fill any gap before a bitfield with a synthetic unnamed bitfield.
  if (is_bitfield && layout.last_field_end_known) {
    // Both ends of the gap are exact DWARF-derived values, so don't round the
    // previous field's end up to a word boundary. Itanium bitfields can start
    // at non-byte-aligned offsets after a narrower gap, which rounding would
    // miss.
    uint64_t gap_start = layout.last_field_end;

    if (abs_bit_offset > gap_start)
      AddPaddingBitfields(ts, record, *layout.padding_type, gap_start,
                          abs_bit_offset);
  }

  // Intern the member name through the type system's Context so its storage
  // is owned alongside the types (rather than pointing into DWARF data).
  ts.AddField(record, ts.GetIdentifier(member.name), &member_type, byte_offset,
              bitfield_bit_size, bitfield_bit_offset);

  // An anonymous struct/union (see IsAnonymousStructOrUnion) is named with
  // this record as its scope, e.g. "MySock::(anonymous union)".
  if (!is_bitfield && member.name.empty())
    if (auto *field_record = llvm::dyn_cast<clike::RecordType>(&member_type))
      if (field_record->IsAnonymousStructOrUnion())
        ts.SetRecordAnonymousParent(*field_record, record);

  layout.Advance(abs_bit_offset + this_bit_size, this_field_end_known);
}

void ClikeRecordParser::AddRecordMember(clike::Builder &ts,
                                        clike::RecordType &record,
                                        const RecordMemberInfo &member,
                                        clike::Type *member_type,
                                        FieldLayoutState &layout) {
  switch (member.kind) {
  case RecordMemberInfo::Kind::Field:
    if (member_type)
      AddRecordField(ts, record, member, *member_type, layout);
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

  FieldLayoutState layout;
  layout.padding_type = static_cast<clike::Type *>(
      ts.GetBuiltinType("int", kPaddingWordWidth / 8, lldb::eEncodingSint,
                        lldb::eFormatDecimal)
          .GetOpaqueQualType());

  for (size_t i = 0; i < members.size(); ++i)
    AddRecordMember(ts, record, members[i], member_types[i], layout);

  return true;
}
