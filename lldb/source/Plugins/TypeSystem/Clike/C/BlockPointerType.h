//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_BLOCKPOINTERTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_BLOCKPOINTERTYPE_H

#include <string>

#include "llvm/Support/ExtensibleRTTI.h"

#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// An Apple blocks pointer (`int (^)(int)`, DWARF's `DW_AT_APPLE_block`) whose
/// pointee is a FunctionType. It behaves like a PointerType in every layout and
/// value respect and is a distinct kind only so the few places that treat it
/// specially (`(^)` spelling, clang mapping) can use llvm::isa.
class BlockPointerType
    : public llvm::RTTIExtends<BlockPointerType, PointerType> {
public:
  using RTTIExtends::RTTIExtends;

  static char ID;

  bool IsBlockPointer() const override { return true; }
  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassBlockPointer;
  }
  uint32_t GetTypeInfo() const override {
    return PointerType::GetTypeInfo() | lldb::eTypeIsBlock;
  }

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetCanonicalName(bool base_only) const override;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_BLOCKPOINTERTYPE_H
