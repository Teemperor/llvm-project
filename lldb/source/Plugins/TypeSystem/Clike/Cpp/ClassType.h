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

/// A C++ class type. In addition to the data members every record has, it can
/// carry direct base classes.
class ClassType : public llvm::RTTIExtends<ClassType, RecordType> {
public:
  static char ID;

  // m_is_polymorphic is a bit-field (see RecordType's ctor note).
  ClassType(Identifier name, const DeclarationContext &decl_context,
            std::optional<uint64_t> byte_size = std::nullopt,
            bool is_union = false, bool is_class_keyword = false,
            bool is_unnamed = false, bool is_anonymous = false)
      : RTTIExtends(name, decl_context, byte_size, is_union, is_class_keyword,
                    is_unnamed, is_anonymous),
        m_is_polymorphic(false) {}

  lldb::TypeClass GetTypeClass() const override {
    if (IsUnion())
      return lldb::eTypeClassUnion;
    return IsClassKeyword() ? lldb::eTypeClassClass : lldb::eTypeClassStruct;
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

private:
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

  std::vector<BaseClass> m_bases;
  bool m_is_polymorphic : 1;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_CLASSTYPE_H
