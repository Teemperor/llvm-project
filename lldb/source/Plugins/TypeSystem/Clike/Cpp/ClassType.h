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

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/DeclarationContext.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// A C++ class type: a record declared in a C++ unit, which can be
/// polymorphic.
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
  void SetPolymorphic() { m_is_polymorphic = true; }

  bool m_is_polymorphic : 1;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_CLASSTYPE_H
