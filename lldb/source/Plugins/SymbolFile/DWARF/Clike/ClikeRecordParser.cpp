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
#include "Plugins/SymbolFile/DWARF/DWARFFormValue.h"
#include "Plugins/SymbolFile/DWARF/DWARFUnit.h"
#include "Plugins/SymbolFile/DWARF/SymbolFileDWARF.h"
#include "Plugins/SymbolFile/DWARF/SymbolFileDWARFDebugMap.h"

#include "Plugins/Language/ObjC/ObjCLanguage.h"
#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Declaration.h"
#include "lldb/Core/Mangled.h"
#include "lldb/Core/Module.h"
#include "lldb/Symbol/CompilerType.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/ObjectFile.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Target/Language.h"
#include "lldb/Utility/DataExtractor.h"

#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"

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

/// The asm label (a FunctionCallLabel) for the function described by \p die.
/// Mirrors DWARFASTParserClang's MakeLLDBFuncAsmLabel.
static std::string MakeFuncAsmLabel(const DWARFDIE &die) {
  const char *name = die.GetMangledName(/*substitute_name_allowed=*/false);
  if (!name)
    return {};
  SymbolFileDWARF *dwarf = die.GetDWARF();
  if (!dwarf)
    return {};

  auto get_module_id = [&](SymbolFile *sym) -> lldb::user_id_t {
    if (!sym)
      return LLDB_INVALID_UID;
    ObjectFile *obj = sym->GetMainObjectFile();
    if (!obj)
      return LLDB_INVALID_UID;
    lldb::ModuleSP module_sp = obj->GetModule();
    return module_sp ? module_sp->GetID() : LLDB_INVALID_UID;
  };

  lldb::user_id_t module_id = get_module_id(dwarf->GetDebugMapSymfile());
  if (module_id == LLDB_INVALID_UID)
    module_id = get_module_id(dwarf);
  if (module_id == LLDB_INVALID_UID)
    return {};

  const lldb::user_id_t die_id = die.GetID();
  if (die_id == LLDB_INVALID_UID)
    return {};

  return FunctionCallLabel{/*discriminator=*/{}, module_id, die_id, name}
      .toString();
}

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
  // is modeled by a dedicated ObjCInterfaceType (ivars are added as fields, the
  // superclass as its one base class) rather than a C/C++ record.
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

  // In a C++ translation unit even a `struct` may have base classes, so back
  // records with a ClassType (which reserves storage for that C++-only
  // information). Plain C records use the lighter StructType.
  lldb::LanguageType language = SymbolFileDWARF::GetLanguage(*die.GetCU());
  bool is_cpp_class = Language::LanguageIsCPlusPlus(language);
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
        byte_size, is_cpp_class, is_union, is_class_keyword,
        IsAnonymousStructOrUnion(die));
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

/// Under the Itanium ABI, a virtual base's DW_AT_data_member_location is
///   DW_OP_dup DW_OP_deref DW_OP_constu N DW_OP_minus DW_OP_deref DW_OP_plus
/// i.e. the base offset is read from the vtable at -N. Returns N if the
/// expression has exactly that shape, otherwise nullopt.
static std::optional<uint64_t>
ExtractVBaseOffsetOffset(const DWARFDIE &die,
                         const DWARFFormValue &form_value) {
  const uint8_t *block = form_value.BlockData();
  if (!block)
    return std::nullopt;
  const uint64_t block_length = form_value.Unsigned();
  const DWARFDataExtractor &debug_info_data = die.GetData();
  lldb::offset_t block_offset = block - debug_info_data.GetDataStart();
  lldb::offset_t end = block_offset + block_length;

  auto next_op = [&](uint8_t expected) {
    return block_offset < end &&
           debug_info_data.GetU8(&block_offset) == expected;
  };

  if (!next_op(DW_OP_dup) || !next_op(DW_OP_deref))
    return std::nullopt;
  if (block_offset >= end ||
      debug_info_data.GetU8(&block_offset) != DW_OP_constu)
    return std::nullopt;
  uint64_t n = debug_info_data.GetULEB128(&block_offset);
  if (!next_op(DW_OP_minus) || !next_op(DW_OP_deref) || !next_op(DW_OP_plus))
    return std::nullopt;
  // The expression must end here (no trailing opcodes) to match exactly.
  if (block_offset != end)
    return std::nullopt;
  return n;
}

/// A member or nested type of a record DIE, along with the DWARF reference to
/// its type.
struct ClikeRecordParser::RecordMemberInfo {
  enum class Kind {
    Field,
    Base,
    TemplateType,
    TemplateValue,
    TemplateTemplate,
    NestedType,
    StaticDataMember
  } kind;
  llvm::StringRef name; // Field/nested-type/static-member name; else empty.
  uint64_t byte_offset = 0;
  DWARFDIE referencing_die;
  DWARFDIE type_die;
  uint32_t bit_size = 0; // DW_AT_bit_size of a bitfield member (0 if none).
  // DW_AT_data_bit_offset of a bitfield member, or UINT64_MAX if absent.
  uint64_t data_bit_offset = UINT64_MAX;
  // For a template argument: true if it was defaulted (DW_AT_default_value).
  bool is_default = false;
  // For a base class: true if it is a virtual base (DW_AT_virtuality).
  bool is_virtual = false;
  // For a virtual base: the vtable-pointer-relative byte offset extracted
  // from its DW_AT_data_member_location expression (see BaseClass), if
  // recognized.
  std::optional<uint64_t> vbase_offset_offset = std::nullopt;
  // For a static data member or a non-type template argument: its
  // DW_AT_const_value, if present.
  std::optional<DWARFFormValue> const_value = std::nullopt;
};

/// The children of a record DIE, as collected by ParseRecordChildren.
struct ClikeRecordParser::RecordChildren {
  std::vector<RecordMemberInfo> members;
  // The bit offset just past the skipped artificial vtable pointer, so no
  // padding is synthesized between it and the first bitfield.
  uint64_t vtable_ptr_end_bits = 0;
  // True if the record has a vtable pointer or a virtual base. Recorded during
  // completion so dynamic-type detection doesn't force member function parsing.
  bool has_vtable = false;
  // True if any template-parameter DIE was seen. An instantiation over an
  // empty pack (e.g. `TypePack<>`) has no argument DIEs but must still print
  // its `<>`.
  bool is_template = false;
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
  // Whether padding may be synthesized before the first field; see
  // CanPadBeforeFirstField.
  bool can_pad_before_first_field = true;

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

void ClikeRecordParser::ParseDataMember(const DWARFDIE &die,
                                        RecordChildren &children) {
  // Skip the artificial vtable pointer (`_vptr$Class`). It isn't a member of
  // the class, but implied by it being polymorphic.
  if (die.GetAttributeValueAsUnsigned(DW_AT_artificial, 0)) {
    const char *member_name = die.GetName();
    llvm::StringRef member_name_ref(member_name ? member_name : "");
    if (member_name_ref.starts_with("_vptr$") ||
        member_name_ref.starts_with("_vptr.")) {
      // Record where the vtable pointer ends so gap detection does not treat
      // the space it occupies as an unnamed bitfield.
      uint64_t vptr_offset =
          die.GetAttributeValueAsUnsigned(DW_AT_data_member_location, 0);
      children.vtable_ptr_end_bits =
          vptr_offset * 8 + die.GetCU()->GetAddressByteSize() * 8;
      children.has_vtable = true;
      return;
    }
  }
  std::optional<uint64_t> data_member_location =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_data_member_location);
  std::optional<uint64_t> data_bit_offset =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_data_bit_offset);
  // A static data member has no data member location or bit offset and
  // (before DWARF 5) is marked DW_AT_declaration. DWARF 5 emits them as
  // DW_TAG_variable instead, see ParseRecordChildren.
  if (!data_member_location && !data_bit_offset &&
      die.GetAttributeValueAsUnsigned(DW_AT_declaration, 0)) {
    ParseStaticDataMember(die, children.members);
    return;
  }
  children.members.push_back(
      {RecordMemberInfo::Kind::Field, die.GetName(),
       data_member_location.value_or(0), die,
       die.GetAttributeValueAsReferenceDIE(DW_AT_type),
       /*bit_size=*/
       static_cast<uint32_t>(
           die.GetAttributeValueAsUnsigned(DW_AT_bit_size, 0)),
       data_bit_offset.value_or(UINT64_MAX)});
}

void ClikeRecordParser::ParseBaseClass(const DWARFDIE &die,
                                       RecordChildren &children) {
  // A virtual base's DW_AT_data_member_location is an expression, not a
  // constant, so the byte offset read below is meaningless for it.
  const bool base_is_virtual =
      die.GetAttributeValueAsUnsigned(DW_AT_virtuality, 0) != 0;
  // For a virtual base, recover the vtable-pointer-relative offset from its
  // location expression so a live object can be walked to it later.
  std::optional<uint64_t> vbase_offset_offset;
  if (base_is_virtual) {
    if (std::optional<DWARFFormValue> loc =
            die.find(DW_AT_data_member_location))
      vbase_offset_offset = ExtractVBaseOffsetOffset(die, *loc);
  }
  children.members.push_back(
      {RecordMemberInfo::Kind::Base, /*name=*/{},
       die.GetAttributeValueAsUnsigned(DW_AT_data_member_location, 0), die,
       die.GetAttributeValueAsReferenceDIE(DW_AT_type)});
  children.members.back().is_virtual = base_is_virtual;
  children.members.back().vbase_offset_offset = vbase_offset_offset;
  // A virtual base is reached through the vtable (its offset lives in the
  // vtable), so the class is polymorphic.
  if (base_is_virtual)
    children.has_vtable = true;
}

void ClikeRecordParser::ParseStaticDataMember(
    const DWARFDIE &die, std::vector<RecordMemberInfo> &members) {
  const char *member_name = die.GetName();
  if (!member_name || !member_name[0])
    return;
  RecordMemberInfo info{RecordMemberInfo::Kind::StaticDataMember, member_name,
                        /*byte_offset=*/0, die,
                        die.GetAttributeValueAsReferenceDIE(DW_AT_type)};
  info.const_value = die.find(DW_AT_const_value);
  members.push_back(info);
}

/// Add the template argument described by a DW_TAG_template_{type,value}_-
/// parameter DIE.
void ClikeRecordParser::ParseTemplateParameter(
    const DWARFDIE &param, std::vector<RecordMemberInfo> &members) {
  if (param.Tag() == DW_TAG_template_type_parameter) {
    members.push_back({RecordMemberInfo::Kind::TemplateType, param.GetName(),
                       /*byte_offset=*/0, param,
                       param.GetAttributeValueAsReferenceDIE(DW_AT_type)});
  } else if (param.Tag() == DW_TAG_GNU_template_template_param) {
    // A template-template argument (e.g. the `T1` in `C<float, T1>`). It is
    // not a modeled type; only its spelling (DW_AT_GNU_template_name) is kept
    // so the instantiation's name can be reconstructed.
    const char *template_name =
        param.GetAttributeValueAsString(DW_AT_GNU_template_name, nullptr);
    members.push_back({RecordMemberInfo::Kind::TemplateTemplate,
                       llvm::StringRef(template_name ? template_name : ""),
                       /*byte_offset=*/0, param, DWARFDIE()});
  } else {
    members.push_back({RecordMemberInfo::Kind::TemplateValue, param.GetName(),
                       /*byte_offset=*/0, param,
                       param.GetAttributeValueAsReferenceDIE(DW_AT_type)});
    members.back().const_value = param.find(DW_AT_const_value);
  }
  members.back().is_default =
      param.GetAttributeValueAsUnsigned(DW_AT_default_value, 0) != 0;
}

/// Collect the base classes, members and template arguments of the record
/// \p die in declaration order, along with the DWARF reference to each one's
/// type.
ClikeRecordParser::RecordChildren
ClikeRecordParser::ParseRecordChildren(const DWARFDIE &die,
                                       const clike::RecordType &record) {
  RecordChildren children;
  std::vector<RecordMemberInfo> &members = children.members;
  for (DWARFDIE child : die.children()) {
    const dw_tag_t tag = child.Tag();
    if (tag == DW_TAG_inheritance) {
      // Base classes exist on C++ class types; an ObjC interface records its
      // single superclass the same way (integrated via SetObjCSuperClass).
      if (llvm::isa<clike::ClassType, clike::ObjCInterfaceType>(record))
        ParseBaseClass(child, children);
    } else if (tag == DW_TAG_member) {
      ParseDataMember(child, children);
    } else if (tag == DW_TAG_template_type_parameter ||
               tag == DW_TAG_template_value_parameter ||
               tag == DW_TAG_GNU_template_template_param) {
      children.is_template = true;
      ParseTemplateParameter(child, members);
    } else if (tag == DW_TAG_GNU_template_parameter_pack) {
      // A variadic parameter pack has one template parameter child per
      // expanded argument. Even an empty pack marks a template instantiation.
      children.is_template = true;
      for (DWARFDIE pack_param : child.children())
        if (pack_param.Tag() == DW_TAG_template_type_parameter ||
            pack_param.Tag() == DW_TAG_template_value_parameter ||
            pack_param.Tag() == DW_TAG_GNU_template_template_param)
          ParseTemplateParameter(pack_param, members);
    } else if (tag == DW_TAG_typedef || tag == DW_TAG_template_alias ||
               tag == DW_TAG_structure_type || tag == DW_TAG_class_type ||
               tag == DW_TAG_union_type || tag == DW_TAG_enumeration_type) {
      // A type declared inside this record. Resolving the child DIE itself
      // yields the nested type. Skip anonymous ones.
      const char *nested_name = child.GetName();
      if (nested_name && nested_name[0])
        members.push_back({RecordMemberInfo::Kind::NestedType, nested_name,
                           /*byte_offset=*/0, die, child});
    } else if (tag == DW_TAG_variable) {
      // A DW_TAG_variable child of a record is a static data member (DWARFv5;
      // pre-DWARFv5 they appear as declaration-only DW_TAG_member, handled
      // in ParseDataMember). It occupies no storage in the object.
      ParseStaticDataMember(child, members);
    }
  }
  return children;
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

/// An incomplete base doesn't know whether it is polymorphic yet, so complete
/// it first. This recurses into CompleteTypeFromDWARF on the same thread, so
/// it re-enters the Module mutex rather than deadlocking on it.
bool ClikeRecordParser::CompleteAndCheckPolymorphic(clike::Type *base) {
  if (!base)
    return false;
  m_ts.CompleteTypeAssumingWriteLocked(*base);
  return base->IsPolymorphic();
}

/// True if any direct base class is itself a polymorphic C++ class -- i.e.
/// this class is dynamic (dynamic_cast-able etc.) because it inherits
/// virtual functions, regardless of whether that base's vtable pointer ends
/// up shared with this record (see HasNearlyEmptyPolymorphicBase).
bool ClikeRecordParser::InheritsPolymorphicBase(
    llvm::ArrayRef<RecordMemberInfo> members,
    llvm::ArrayRef<clike::Type *> member_types) {
  for (size_t i = 0; i < members.size(); ++i)
    if (members[i].kind == RecordMemberInfo::Kind::Base &&
        CompleteAndCheckPolymorphic(member_types[i]))
      return true;
  return false;
}

/// True if a direct base is polymorphic and nearly empty (no larger than a
/// pointer). Under the Itanium ABI such a base is the primary base and shares
/// its vtable pointer at offset 0, so clang omits this record's `_vptr$`
/// member. Larger primary bases aren't handled as their extent is less clear.
bool ClikeRecordParser::HasNearlyEmptyPolymorphicBase(
    llvm::ArrayRef<RecordMemberInfo> members,
    llvm::ArrayRef<clike::Type *> member_types, uint64_t ptr_bits) {
  for (size_t i = 0; i < members.size(); ++i) {
    const RecordMemberInfo &member = members[i];
    if (member.kind != RecordMemberInfo::Kind::Base)
      continue;
    clike::Type *base = member_types[i];
    if (!CompleteAndCheckPolymorphic(base))
      continue;
    uint64_t base_bits = base->GetByteSize().value_or(0) * 8;
    if (base_bits == 0 || base_bits > ptr_bits)
      continue;
    return true;
  }
  return false;
}

/// The end in bits of the furthest non-virtual base, using each base's full
/// size. Tail-padding reuse can't make a base extend past its own size, so
/// this is a safe upper bound. Returns nullopt if there is no non-virtual base
/// or a base's size is unknown, as it might then occupy more.
std::optional<uint64_t> ClikeRecordParser::GetBasesExtentInBits(
    llvm::ArrayRef<RecordMemberInfo> members,
    llvm::ArrayRef<clike::Type *> member_types) {
  uint64_t bases_extent_bits = 0;
  bool have_nonvirtual_base = false;
  for (size_t i = 0; i < members.size(); ++i) {
    const RecordMemberInfo &member = members[i];
    if (member.kind != RecordMemberInfo::Kind::Base || member.is_virtual)
      continue;
    clike::Type *base = member_types[i];
    if (base)
      m_ts.CompleteTypeAssumingWriteLocked(*base);
    std::optional<uint64_t> base_byte_size =
        base ? base->GetByteSize() : std::nullopt;
    if (!base_byte_size)
      return std::nullopt;
    have_nonvirtual_base = true;
    bases_extent_bits = std::max(bases_extent_bits,
                                 member.byte_offset * 8 + *base_byte_size * 8);
  }
  if (!have_nonvirtual_base)
    return std::nullopt;
  return bases_extent_bits;
}

/// Whether padding may be synthesized before the first field of a record with
/// bases: only if every non-virtual base lies within \p leading_extent_bits
/// (possibly enlarged via GetBasesExtentInBits), else it could overlap a base.
/// Virtual bases have no fixed offset in the object prefix and are ignored.
bool ClikeRecordParser::CanPadBeforeFirstField(
    llvm::ArrayRef<RecordMemberInfo> members,
    llvm::ArrayRef<clike::Type *> member_types, uint64_t &leading_extent_bits) {
  bool have_base = llvm::any_of(members, [](const RecordMemberInfo &member) {
    return member.kind == RecordMemberInfo::Kind::Base;
  });
  if (!have_base)
    return true;
  if (std::optional<uint64_t> bases_extent =
          GetBasesExtentInBits(members, member_types)) {
    leading_extent_bits = std::max(leading_extent_bits, *bases_extent);
    return true;
  }
  if (leading_extent_bits == 0)
    return false;
  for (size_t i = 0; i < members.size(); ++i) {
    const RecordMemberInfo &member = members[i];
    if (member.kind != RecordMemberInfo::Kind::Base || member.is_virtual)
      continue;
    clike::Type *base = member_types[i];
    if (base)
      m_ts.CompleteTypeAssumingWriteLocked(*base);
    uint64_t base_bits = base ? base->GetByteSize().value_or(0) * 8 : 0;
    if (member.byte_offset * 8 + base_bits > leading_extent_bits)
      return false;
  }
  return true;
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

    const bool this_is_first_field = !layout.seen_field;
    // Don't pad before the first field unless CanPadBeforeFirstField confirmed
    // that the bases' storage is accounted for, as a base's tail padding may
    // be reused there.
    if (abs_bit_offset > gap_start &&
        !(this_is_first_field && !layout.can_pad_before_first_field))
      AddPaddingBitfields(ts, record, *layout.padding_type, gap_start,
                          abs_bit_offset);
  }

  // Intern the member name through the type system's Context so its storage
  // is owned alongside the types (rather than pointing into DWARF data).
  ts.AddField(record, ts.GetIdentifier(member.name), &member_type, byte_offset,
              bitfield_bit_size, bitfield_bit_offset);

  layout.Advance(abs_bit_offset + this_bit_size, this_field_end_known);
}

void ClikeRecordParser::AddStaticDataMember(clike::Builder &ts,
                                            clike::ClassType &clike_class,
                                            const RecordMemberInfo &member,
                                            clike::Type &member_type) {
  const char *mangled = member.referencing_die.GetMangledName(
      /*substitute_name_allowed=*/false);
  // Only integral constants are kept; e.g. a floating-point constant has no
  // integer value.
  std::optional<llvm::APSInt> const_value;
  lldb::Encoding encoding = member_type.Desugar()->GetEncoding();
  if (member.const_value &&
      (encoding == lldb::eEncodingSint || encoding == lldb::eEncodingUint))
    const_value = ExtractConstValue(*member.const_value, &member_type);
  ts.AddStaticDataMember(clike_class, member.name, member_type,
                         mangled ? mangled : "", const_value);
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
  case RecordMemberInfo::Kind::Base:
    if (!member_type)
      break;
    // An Objective-C class stores its (single) superclass separately.
    if (auto *objc_interface =
            llvm::dyn_cast<clike::ObjCInterfaceType>(&record))
      ts.SetObjCSuperClass(*objc_interface, *member_type);
    else if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      ts.AddBaseClass(*clike_class, *member_type, member.byte_offset,
                      member.is_virtual, member.vbase_offset_offset);
    break;
  case RecordMemberInfo::Kind::TemplateType:
    // Template arguments, template-template arguments and static data
    // members are C++-only; they only ever appear on a ClassType.
    if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      ts.AddTemplateArgument(*clike_class, lldb::eTemplateArgumentKindType,
                             member_type, llvm::APSInt(), member.is_default);
    break;
  case RecordMemberInfo::Kind::TemplateValue:
    if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      ts.AddTemplateArgument(
          *clike_class, lldb::eTemplateArgumentKindIntegral, member_type,
          member.const_value
              ? ExtractConstValue(*member.const_value, member_type)
              : llvm::APSInt::get(0),
          member.is_default);
    break;
  case RecordMemberInfo::Kind::TemplateTemplate:
    if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      ts.AddTemplateTemplateArgument(*clike_class, member.name,
                                     member.is_default);
    break;
  case RecordMemberInfo::Kind::NestedType:
    if (member_type)
      ts.AddNestedType(record, ts.GetIdentifier(member.name), *member_type);
    break;
  case RecordMemberInfo::Kind::StaticDataMember:
    if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      if (member_type)
        AddStaticDataMember(ts, *clike_class, member, *member_type);
    break;
  }
}

bool ClikeRecordParser::CompleteTypeFromDWARF(
    const DWARFDIE &die, Type *type, const CompilerType &compiler_type) {
  // GetCompleteType already holds the write lock on this thread; see
  // m_completion_depth.
  ++m_parser.m_completion_depth;
  llvm::scope_exit depth_guard([&] { --m_parser.m_completion_depth; });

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

  // Remember the DIE that defines this record so that its member functions can
  // be parsed on demand later. Unlike fields and base classes, member functions
  // are not parsed here; see CompleteMemberFunctionsFromDWARF.
  m_record_defining_die.insert_or_assign(&record, die);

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

  // C++-only information (base classes) is only stored on ClassType.
  auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record);

  RecordChildren children = ParseRecordChildren(die, record);
  std::vector<RecordMemberInfo> &members = children.members;
  std::vector<clike::Type *> member_types = ResolveMemberTypes(members);

  // Integrate the resolved base classes, members and template arguments into
  // the record, in declaration order.
  clike::Builder ts(m_ts);

  // Record whether this is a class-template instantiation (see `is_template`).
  // Only a C++ class can be one, so this is routed through the ClassType.
  if (children.is_template && clike_class)
    ts.SetRecordTemplateInstantiation(*clike_class);

  // Recognize an *implicit* vtable pointer shared with a nearly empty primary
  // base (see HasNearlyEmptyPolymorphicBase).
  if (children.vtable_ptr_end_bits == 0 && clike_class) {
    const uint64_t ptr_bits = die.GetCU()->GetAddressByteSize() * 8;
    if (HasNearlyEmptyPolymorphicBase(members, member_types, ptr_bits)) {
      children.vtable_ptr_end_bits = ptr_bits;
      children.has_vtable = true;
    }
  }

  FieldLayoutState layout;
  // If a vtable pointer was skipped, treat it as the previous (non-bitfield)
  // field so the space it occupies is not mistaken for a gap that needs a
  // synthetic unnamed bitfield.
  layout.last_field_end = children.vtable_ptr_end_bits;
  layout.can_pad_before_first_field =
      CanPadBeforeFirstField(members, member_types, layout.last_field_end);
  layout.padding_type = static_cast<clike::Type *>(
      ts.GetBuiltinType("int", kPaddingWordWidth / 8, lldb::eEncodingSint,
                        lldb::eFormatDecimal)
          .GetOpaqueQualType());

  for (size_t i = 0; i < members.size(); ++i)
    AddRecordMember(ts, record, members[i], member_types[i], layout);

  // Also polymorphic if it inherits from a polymorphic base, even if that
  // base's vtable pointer isn't shared with this record. Recorded now so
  // dynamic-type detection doesn't force member function parsing.
  if (clike_class) {
    if (!children.has_vtable)
      children.has_vtable = InheritsPolymorphicBase(members, member_types);
    if (children.has_vtable)
      ts.SetRecordPolymorphic(*clike_class);
  }

  return true;
}

void ClikeRecordParser::CompleteMemberFunctionsFromDWARF(clike::Type &type) {
  // Only a record has member functions.
  auto *record_ptr = llvm::dyn_cast<clike::RecordType>(&type);
  if (!record_ptr)
    return;
  clike::RecordType &record = *record_ptr;

  // Same reentrancy tracking as CompleteTypeFromDWARF: entering here always
  // means TypeSystemClike::CompleteMemberFunctions already holds the write
  // lock on this same thread.
  ++m_parser.m_completion_depth;
  llvm::scope_exit depth_guard([&] { --m_parser.m_completion_depth; });

  // Parse the member functions at most once (parsing again would append
  // duplicates), so mark them parsed up front.
  clike::Builder ts(m_ts);
  if (record.AreMemberFunctionsParsed())
    return;
  ts.SetRecordMemberFunctionsParsed(record);

  // The defining DIE was recorded when the record was completed. If the record
  // wasn't completed from DWARF (e.g. an expression-synthesized record) there
  // is nothing to parse.
  auto die_it = m_record_defining_die.find(&record);
  if (die_it == m_record_defining_die.end())
    return;
  DWARFDIE die = die_it->second;

  // ObjC methods appear both as child DW_TAG_subprogram declarations and as
  // standalone definitions found via the ObjC-method index.
  if (auto *objc_iface = llvm::dyn_cast<clike::ObjCInterfaceType>(&record)) {
    CompleteObjCMethodsFromDWARF(*objc_iface, die, ts);
    return;
  }

  // Any remaining record with (C++) member functions is a ClassType; a plain C
  // struct has none. Member-function storage lives on ClassType.
  auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record);
  if (!clike_class)
    return;

  // The record's base name without template arguments. A member function with
  // this name is a constructor; one starting with `~` is a destructor.
  llvm::StringRef record_base_name = record.GetUnqualifiedName().GetName();
  record_base_name =
      record_base_name.take_until([](char c) { return c == '<'; });

  // Member functions are the class's DW_TAG_subprogram children.
  for (DWARFDIE child : die.children()) {
    if (child.Tag() != DW_TAG_subprogram)
      continue;
    const char *method_name = child.GetName();
    if (!method_name || !method_name[0])
      continue;
    // Skip implicit special members except destructors. An implicit virtual
    // destructor must be modeled so it joins the override chain; otherwise
    // clang's VTableBuilder asserts on diamond hierarchies.
    llvm::StringRef name_ref(method_name);
    if (child.GetAttributeValueAsUnsigned(DW_AT_artificial, 0) &&
        !name_ref.starts_with("~"))
      continue;

    Type *func_type = die.ResolveTypeUID(child);
    if (!func_type)
      continue;

    const std::string asm_label = MakeFuncAsmLabel(child);
    clike::Builder::MemberFunctionInfo info;
    info.name = name_ref;
    info.function_type = func_type->GetForwardCompilerType();
    info.asm_label = asm_label;
    info.mangled_name = child.GetMangledName(/*substitute_name_allowed=*/false);
    info.is_virtual =
        child.GetAttributeValueAsUnsigned(DW_AT_virtuality, 0) != 0;
    // A class can overload on the ref-qualifier (`&`/`&&`).
    if (child.GetAttributeValueAsUnsigned(DW_AT_rvalue_reference, 0))
      info.ref_qualifier = clike::RefQualifier::RValue;
    else if (child.GetAttributeValueAsUnsigned(DW_AT_reference, 0))
      info.ref_qualifier = clike::RefQualifier::LValue;
    // A non-static method has an artificial `this` parameter; a `const` /
    // `volatile` method has a `this` whose pointee is cv-qualified.
    info.is_static = true;
    for (DWARFDIE param : child.children()) {
      if (param.Tag() != DW_TAG_formal_parameter ||
          !param.GetAttributeValueAsUnsigned(DW_AT_artificial, 0))
        continue;
      info.is_static = false;
      if (DWARFDIE this_die = param.GetAttributeValueAsReferenceDIE(DW_AT_type))
        if (Type *this_type = die.ResolveTypeUID(this_die)) {
          CompilerType pointee =
              this_type->GetForwardCompilerType().GetPointeeType();
          // clang CVR bit layout: Const = 0x1, Volatile = 0x4.
          unsigned quals = pointee.GetTypeQualifiers();
          info.is_const = (quals & 0x1) != 0;
          info.is_volatile = (quals & 0x4) != 0;
        }
      break;
    }
    // Classify constructors/destructors.
    if (name_ref.starts_with("~"))
      info.kind = clike::MemberFunctionKind::Destructor;
    else if (!record_base_name.empty() && name_ref == record_base_name)
      info.kind = clike::MemberFunctionKind::Constructor;

    ts.AddMemberFunction(*clike_class, info);
  }
}

void ClikeRecordParser::CompleteObjCMethodsFromDWARF(
    clike::ObjCInterfaceType &iface, const DWARFDIE &class_die,
    clike::Builder &ts) {
  std::string class_name = iface.GetName();

  // Track which method DIEs we've already added so a method that appears both
  // as a child declaration of the class DIE and as a standalone definition
  // (reachable via the index) is only added once.
  llvm::DenseSet<dw_offset_t> seen;
  // Full ObjC method names (`-[Class sel]`) already added, so a property
  // accessor synthesized below isn't duplicated by an explicit method (or vice
  // versa).
  llvm::StringSet<> seen_names;

  auto add_method = [&](const DWARFDIE &method_die) {
    const char *name = method_die.GetName();
    if (!name || !name[0])
      return;
    std::optional<const ObjCLanguage::ObjCMethodName> objc_name =
        ObjCLanguage::ObjCMethodName::Create(name, /*strict=*/true);
    if (!objc_name)
      return;
    // Only methods of this interface.
    if (objc_name->GetClassName() != class_name)
      return;
    if (!seen.insert(method_die.GetOffset()).second)
      return;

    // The FunctionType parsed from the DIE already strips the artificial
    // self/_cmd parameters (see ParseFunctionType), leaving one parameter per
    // selector argument.
    Type *func_type = class_die.ResolveTypeUID(method_die);
    if (!func_type)
      return;

    const std::string asm_label = MakeFuncAsmLabel(method_die);
    clike::Builder::ObjCMethodInfo info;
    info.name = name;
    info.function_type = func_type->GetForwardCompilerType();
    info.asm_label = asm_label;
    info.is_class_method = objc_name->IsClassMethod();
    info.is_variadic = llvm::any_of(method_die.children(), [](DWARFDIE param) {
      return param.Tag() == DW_TAG_unspecified_parameters;
    });
    info.is_direct =
        method_die.GetAttributeValueAsUnsigned(DW_AT_APPLE_objc_direct, 0) != 0;

    seen_names.insert(name);
    ts.AddObjCMethod(iface, info);
  };

  // The ObjC runtime's type encodings lose typedef sugar (e.g. NSUInteger for
  // `length`), so synthesize the getter and, unless read-only, the setter
  // from the DW_TAG_APPLE_property, which has the typed signature.
  auto selector_basename = [](const char *n) -> std::string {
    // A getter/setter attribute is usually a bare selector, but may be spelled
    // as a full `-[Class sel]` name; reduce it to the selector.
    if (n && n[0] == '-')
      if (std::optional<const ObjCLanguage::ObjCMethodName> m =
              ObjCLanguage::ObjCMethodName::Create(n, /*strict=*/true))
        return std::string(m->GetSelector());
    return n ? std::string(n) : std::string();
  };
  auto add_accessor = [&](const std::string &selector,
                          CompilerType function_type) {
    if (selector.empty())
      return;
    std::string full = "-[" + class_name + " " + selector + "]";
    if (!seen_names.insert(full).second)
      return;
    clike::Builder::ObjCMethodInfo info;
    info.name = full;
    info.function_type = function_type;
    ts.AddObjCMethod(iface, info);
  };
  auto add_property = [&](const DWARFDIE &prop_die) {
    const char *prop_name =
        prop_die.GetAttributeValueAsString(DW_AT_APPLE_property_name, nullptr);
    if (!prop_name || !prop_name[0])
      return;
    DWARFDIE type_die = prop_die.GetAttributeValueAsReferenceDIE(DW_AT_type);
    Type *prop_type = type_die ? class_die.ResolveTypeUID(type_die) : nullptr;
    if (!prop_type)
      return;
    CompilerType prop_ct = prop_type->GetForwardCompilerType();
    if (!prop_ct)
      return;
    const uint32_t attrs =
        prop_die.GetAttributeValueAsUnsigned(DW_AT_APPLE_property_attribute, 0);

    // Getter: an explicit DW_AT_APPLE_property_getter selector, else the
    // property name.
    std::string getter = selector_basename(prop_die.GetAttributeValueAsString(
        DW_AT_APPLE_property_getter, nullptr));
    if (getter.empty())
      getter = prop_name;
    add_accessor(getter,
                 ts.CreateFunctionType(prop_ct, {}, /*is_variadic=*/false));

    // Setter (unless read-only): an explicit DW_AT_APPLE_property_setter
    // selector, else `set<Name>:`.
    if (!(attrs & DW_APPLE_PROPERTY_readonly)) {
      std::string setter = selector_basename(prop_die.GetAttributeValueAsString(
          DW_AT_APPLE_property_setter, nullptr));
      if (setter.empty())
        setter = (llvm::Twine("set") +
                  llvm::Twine(char(std::toupper(prop_name[0]))) +
                  (prop_name + 1) + ":")
                     .str();
      if (CompilerType setter_ft = ts.CreateFunctionType(
              ts.GetVoidType(), {prop_ct}, /*is_variadic=*/false))
        add_accessor(setter, setter_ft);
    }
  };

  // Method declarations that are children of the class DIE.
  for (DWARFDIE child : class_die.children())
    if (child.Tag() == DW_TAG_subprogram)
      add_method(child);

  // Standalone method definitions (and declarations in other CUs) reachable
  // through the ObjC-method index (mirrors DWARFASTParserClang, which calls
  // dwarf->GetObjCMethods to find every `+[Class sel]` / `-[Class sel]` DIE).
  if (SymbolFileDWARF *dwarf = class_die.GetDWARF())
    dwarf->GetObjCMethods(ConstString(class_name), [&](DWARFDIE method_die) {
      add_method(method_die);
      return IterationAction::Continue;
    });

  // Property accessors (DW_TAG_APPLE_property children of the class DIE).
  for (DWARFDIE child : class_die.children())
    if (child.Tag() == DW_TAG_APPLE_property)
      add_property(child);
}
