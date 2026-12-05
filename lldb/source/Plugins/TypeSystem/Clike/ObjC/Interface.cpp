//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char ObjCInterfaceType::ID = 0;

uint32_t ObjCInterfaceType::GetTypeInfo() const {
  return lldb::eTypeHasChildren | lldb::eTypeIsObjC | lldb::eTypeIsStructUnion;
}

bool lldb_private::clike::IsOpaqueObjCObjectRecord(const Type *t) {
  auto *rec = llvm::dyn_cast_or_null<RecordType>(t);
  if (!rec)
    return false;
  llvm::StringRef name = rec->GetName().GetName();
  return name == "objc_object" || name == "objc_class";
}

bool lldb_private::clike::IsObjCObjectType(const Type *t) {
  return llvm::isa_and_nonnull<ObjCInterfaceType>(t) ||
         IsOpaqueObjCObjectRecord(t);
}
