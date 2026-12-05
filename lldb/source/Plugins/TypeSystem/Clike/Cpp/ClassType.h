//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_CLASSTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_CLASSTYPE_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/DeclarationContext.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// A static data member of a record type (`static int s;`). Unlike a Field it
/// occupies no storage inside the object; at runtime it is a global whose
/// address is resolved through its mangled/linkage name. An integral
/// `static const`/`constexpr` member may instead (or additionally) carry a
/// compile-time constant value and have no storage at all.
struct StaticDataMember {
  Identifier name;
  /// The type of this member.
  TypeRef type;
  /// The mangled (linkage) name of the member's definition, used to resolve
  /// its runtime address from an expression. Empty when the member has no
  /// storage (a constant-only `static const`/`constexpr` member).
  Identifier mangled_name;
  /// The compile-time constant value for an integral `static const`/`constexpr`
  /// member (DWARF's DW_AT_const_value), as raw bits; std::nullopt when the
  /// member has no such constant.
  std::optional<uint64_t> const_value;

  bool HasConstValue() const { return const_value.has_value(); }
};

/// A template argument of a class template instantiation (e.g. the `int` and
/// `std::allocator<int>` of `std::vector<int, std::allocator<int>>`). Data
/// formatters rely on these to recover, for instance, a container's element
/// type.
struct TemplateArgument {
  /// Type argument: the argument's type. Integral argument: the value's type.
  /// std::nullopt only for a template-template argument, which names a
  /// template rather than a type and so has none (see `name` below); this is
  /// the one reference in the model that is genuinely optional rather than
  /// absent-meaning-void -- a `void` type argument (DWARF omits DW_AT_type for
  /// it) is stored as the `void` builtin like any other type.
  std::optional<TypeRef> type;
  /// Template argument (a template-template parameter, e.g. the `T1` in
  /// `C<float, T1>`): the referenced template's name. Such arguments are not a
  /// modeled type, so only their spelling is kept -- enough to reconstruct the
  /// instantiation's display name.
  Identifier name;
  /// Integral argument: the raw value bits (interpret using `type`'s
  /// signedness/size).
  uint64_t integral_value = 0;
  // The small members are last so they pack together instead of forcing
  // padding between the pointer-sized members above.
  lldb::TemplateArgumentKind kind = lldb::eTemplateArgumentKindNull;
  /// True when this argument was defaulted (DWARF's DW_AT_default_value), so it
  /// is hidden when building the type's display name (`std::vector<int>` rather
  /// than `std::vector<int, std::allocator<int>>`).
  bool is_default = false;
};

/// A C++ class type. In addition to the data members every record has, it can
/// carry direct base classes.
class ClassType : public llvm::RTTIExtends<ClassType, RecordType> {
public:
  static char ID;

  // m_is_polymorphic/m_is_template are bit-fields (see RecordType's ctor note).
  ClassType(Identifier name, const DeclarationContext &decl_context,
            Identifier unqualified_name,
            std::optional<uint64_t> byte_size = std::nullopt,
            bool is_union = false, bool is_class_keyword = false)
      : RTTIExtends(name, decl_context, unqualified_name, byte_size, is_union,
                    is_class_keyword),
        m_is_polymorphic(false), m_is_template(false) {}

  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassClass;
  }

  uint32_t GetNumBaseClasses() const override { return m_bases.size(); }
  const BaseClass *GetBaseClassAtIndex(uint32_t idx) const override {
    if (idx < m_bases.size())
      return &m_bases[idx];
    return nullptr;
  }

  /// Like RecordType::GetAlignmentInBits, but a polymorphic class is at least
  /// aligned like its vtable pointer.
  std::optional<uint64_t> GetAlignmentInBits() const override;

  bool IsPolymorphic() const override { return m_is_polymorphic; }
  bool IsDynamicClass(llvm::function_ref<void(Type *)> complete) override {
    complete(this);
    return IsPolymorphic();
  }

  // Template arguments and static data members are C++-only, so their storage
  // lives here (not on RecordType, where a plain C struct or an Objective-C
  // interface would needlessly reserve it).
  bool IsTemplateInstantiation() const override { return m_is_template; }

  uint32_t GetNumTemplateArguments() const override {
    return m_template_args.size();
  }
  const TemplateArgument *
  GetTemplateArgumentAtIndex(uint32_t idx) const override {
    if (idx < m_template_args.size())
      return &m_template_args[idx];
    return nullptr;
  }

  uint32_t GetNumStaticDataMembers() const override {
    return m_static_data_members.size();
  }
  const StaticDataMember *
  GetStaticDataMemberAtIndex(uint32_t idx) const override {
    if (idx < m_static_data_members.size())
      return &m_static_data_members[idx];
    return nullptr;
  }

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetCanonicalName(bool base_only) const override;
  bool NeedsTemplateNameReconstruction() const override;

private:
  /// Builds the `<...>` template-argument list of a class-template
  /// instantiation (e.g. `<int, EnumType::Member>`), reconstructing each
  /// argument from the type model.
  std::string BuildTemplateArgList(const DisplayNameOptions &opts) const;

  // Gated like RecordType's mutators (see there): only Context, reached through
  // a Builder, may mutate a class.
  friend class Context;
  void
  AddBaseClass(TypeRef type, uint64_t byte_offset, bool is_virtual = false,
               std::optional<uint64_t> vbase_offset_offset = std::nullopt) {
    m_bases.push_back(
        BaseClass{type, byte_offset, is_virtual, vbase_offset_offset});
  }
  void SetPolymorphic() { m_is_polymorphic = true; }
  void SetIsTemplateInstantiation(bool is_template) {
    m_is_template = is_template;
  }
  void AddTemplateArgument(TemplateArgument arg) {
    m_template_args.push_back(arg);
  }
  void AddStaticDataMember(StaticDataMember member) {
    m_static_data_members.push_back(member);
  }

  std::vector<BaseClass> m_bases;
  std::vector<TemplateArgument> m_template_args;
  std::vector<StaticDataMember> m_static_data_members;
  bool m_is_polymorphic : 1;
  bool m_is_template : 1;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_CLASSTYPE_H
