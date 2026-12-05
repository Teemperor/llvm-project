//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_INTERFACE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_INTERFACE_H

#include <cstdint>
#include <optional>

#include "llvm/Support/Casting.h"
#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/DeclarationContext.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// An Objective-C class type (`@interface Foo`). Its instance variables
/// (ivars) are modeled as record fields and its (single) superclass as its one
/// base class, so it reuses the RecordType field/base-class machinery.
///
/// Unlike a C/C++ record, an ObjC ivar's byte offset is NOT reliably present in
/// DWARF: the compiler emits 0 for every ivar (see the identical
/// DW_AT_data_member_location values in the debug info). The authoritative
/// offset lives in the Objective-C runtime -- specifically in the
/// `OBJC_IVAR_$_Class.ivar` offset symbols -- and is resolved against a live
/// process at value-inspection time (see
/// TypeSystemClike::GetChildAtIndex). The field byte_offset stored
/// here is therefore only a fallback.
class ObjCInterfaceType
    : public llvm::RTTIExtends<ObjCInterfaceType, RecordType> {
public:
  static char ID;

  ObjCInterfaceType(Identifier name, const DeclarationContext &decl_context,
                    Identifier unqualified_name,
                    std::optional<uint64_t> byte_size = std::nullopt)
      : RTTIExtends(name, decl_context, unqualified_name, byte_size) {}

  bool IsObjCInterface() const override { return true; }
  // An Objective-C interface is an Objective-C construct. Reporting ObjC is
  // what routes it to the ObjC language runtime for dynamic-type resolution
  // (see ValueObjectDynamicValue::UpdateValue).
  lldb::LanguageType GetMinimumLanguage() const override {
    return lldb::eLanguageTypeObjC;
  }

  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassObjCObject;
  }
  uint32_t GetTypeInfo() const override;

  // The superclass is exposed as this interface's single base class.
  uint32_t GetNumBaseClasses() const override { return m_superclass ? 1 : 0; }
  const BaseClass *GetBaseClassAtIndex(uint32_t idx) const override {
    if (idx == 0 && m_superclass)
      return &*m_superclass;
    return nullptr;
  }

private:
  // Gated like RecordType's mutators (see there): only Context, reached through
  // a Builder, may set the superclass.
  friend class Context;
  void SetSuperClass(TypeRef type) {
    m_superclass = BaseClass{type, /*byte_offset=*/0, /*is_virtual=*/false,
                             /*vbase_offset_offset=*/std::nullopt};
  }

  std::optional<BaseClass> m_superclass;
};

/// True if \p t is the opaque record an `id` or `Class` points at. Unlike a
/// real `@interface`, `id`/`Class` are modeled as a typedef over a pointer to
/// the runtime's opaque `objc_object` / `objc_class` record (that is how the
/// debug info spells them, and what ClangTypeConverter rebuilds them as), so
/// recognizing an ObjC object pointer means recognizing this idiom in addition
/// to a plain pointer-to-ObjCInterfaceType. \p t should already be desugared.
bool IsOpaqueObjCObjectRecord(const Type *t);

/// True if \p t is an Objective-C object type: an `@interface` or one of the
/// opaque `objc_object`/`objc_class` records `id`/`Class` point at. This is
/// the pointee test behind "is this an ObjC object pointer", used to route a
/// value to the ObjC language runtime for dynamic-type resolution and to the
/// ObjC formatters. \p t should already be desugared.
bool IsObjCObjectType(const Type *t);

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_INTERFACE_H
