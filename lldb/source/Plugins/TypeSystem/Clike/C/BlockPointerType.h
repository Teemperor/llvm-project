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

/// An Apple "blocks" pointer (`int (^)(int)`): its pointee is a FunctionType,
/// but the runtime representation and calling convention are those of a block,
/// not a plain function pointer. This is how DWARF's `DW_AT_APPLE_block`
/// closures are represented. A block pointer is a pointer in every layout/value
/// respect, so it derives from PointerType and reuses all of it; it exists as a
/// distinct kind only so that the few places that must treat it specially (the
/// `(^)` vs `(*)` display spelling, mapping to a clang BlockPointerType,
/// IsBlockPointerType / IsFunctionPointerType) can key off the type via
/// llvm::isa<BlockPointerType> instead of a per-pointer flag.
class BlockPointerType
    : public llvm::RTTIExtends<BlockPointerType, PointerType> {
public:
  using RTTIExtends::RTTIExtends;

  static char ID;

  bool IsBlockPointer() const override { return true; }

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetCanonicalName(bool base_only) const override;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_BLOCKPOINTERTYPE_H
