//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_TYPEDEFTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_TYPEDEFTYPE_H

#include <cstdint>

#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/ScopedType.h"
#include "Plugins/TypeSystem/Clike/SugarType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// A typedef/using alias. It carries its own (alias) name but otherwise behaves
/// like the type it aliases.
class TypedefType
    : public llvm::RTTIExtends<TypedefType, ScopedType<SugarType>> {
public:
  using RTTIExtends::RTTIExtends;

  static char ID;

  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassTypedef;
  }
  uint32_t GetTypeInfo() const override {
    return SugarType::GetTypeInfo() | lldb::eTypeIsTypedef;
  }
  Type *GetTypedefedType() const override { return GetUnderlyingType(); }
  bool SpellsCVQualifiersInCanonicalName() const override { return false; }
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_TYPEDEFTYPE_H
