//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_COMMON_CSTRUCTTYPEBUILDER_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_COMMON_CSTRUCTTYPEBUILDER_H

#include "lldb/Symbol/CompilerType.h"
#include "lldb/lldb-forward.h"

#include "llvm/ADT/StringRef.h"

namespace lldb_private {

/// Builds a plain C struct or union type.
///
/// This is used to in any kind of TypeSystem, e.g. to describe
/// an inferior data structure that has no debug info. Fields are laid out as a
/// C compiler for the target would (no packing or bitfields).
class CStructTypeBuilder {
public:
  /// Start building a struct (or union if \p is_union) named \p name in
  /// \p type_system.
  CStructTypeBuilder(lldb::TypeSystemSP type_system, llvm::StringRef name,
                     bool is_union = false);
  ~CStructTypeBuilder();

  CStructTypeBuilder(const CStructTypeBuilder &) = delete;
  CStructTypeBuilder &operator=(const CStructTypeBuilder &) = delete;

  /// Append a field named \p name of type \p type. \p type must belong to the
  /// TypeSystem the struct is built in.
  void AddField(llvm::StringRef name, CompilerType type);

  /// Complete the type and return it. No fields can be added afterwards.
  ///
  /// Returns an invalid CompilerType if the TypeSystem doesn't support building
  /// C structs or if one of the fields could not be added.
  CompilerType Finish();

private:
  lldb::TypeSystemSP m_type_system;
  /// The record being built. Invalid if building it failed.
  CompilerType m_type;
  bool m_finished = false;

  /// The layout so far, for TypeSystems that expect the caller to lay out the
  /// record (TypeSystemClike) rather than computing the layout themselves.
  /// @{
  bool m_is_union;
  /// The size of the record without its tail padding.
  uint64_t m_byte_size = 0;
  /// The alignment of the most aligned field.
  uint64_t m_byte_alignment = 1;
  /// @}
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_COMMON_CSTRUCTTYPEBUILDER_H
