//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_MEMBERPOINTERTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_MEMBERPOINTERTYPE_H

#include <cassert>
#include <cstdint>
#include <optional>

#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// A C++ pointer-to-member (`T C::*` or `R (C::*)(Args...)`). It has no
/// children and can't be dereferenced without an object, so it is an opaque
/// scalar for layout. Its ABI-defined size is computed by
/// Context::CreateMemberPointerType, as DW_AT_byte_size isn't reliably emitted.
class MemberPointerType : public llvm::RTTIExtends<MemberPointerType, Type> {
public:
  static char ID;

  /// \p byte_size is the ABI-defined width (see the class comment).
  MemberPointerType(TypeRef member_type, TypeRef containing_type,
                    std::optional<uint64_t> byte_size)
      : m_member_type(member_type), m_containing_type(containing_type),
        m_byte_size(ToStoredSize(byte_size)) {}

  /// The type of the pointed-to member: the data member's type, or the member
  /// function's type (a FunctionType). Deliberately not Type::GetPointeeType:
  /// a pointer-to-member can't be dereferenced on its own.
  Type &GetMemberType() const { return m_member_type.Get(); }

  /// The class this is a pointer-to-member of.
  Type &GetContainingType() const { return m_containing_type.Get(); }

  /// True for a pointer to a member *function* (`R (C::*)(Args...)`), false for
  /// a pointer to a data member (`T C::*`).
  bool IsMemberFunctionPointer() const override {
    return m_member_type.Get().Desugar()->IsFunction();
  }
  bool IsMemberDataPointer() const override {
    return !IsMemberFunctionPointer();
  }

  // ABI-defined width (one or two pointers); small, so stored compactly like
  // PointerType's size (see there).
  std::optional<uint64_t> GetByteSize() const override {
    return m_byte_size == 0 ? std::nullopt
                            : std::optional<uint64_t>(m_byte_size);
  }

  // A member pointer is pointer-aligned, even a pointer to a member function
  // that is two pointers wide.
  std::optional<uint64_t> GetAlignmentInBits() const override;

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetName() const override;

  lldb::Encoding GetEncoding() const override { return lldb::eEncodingUint; }
  lldb::Format GetFormat() const override { return lldb::eFormatHex; }
  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassMemberPointer;
  }
  uint32_t GetTypeInfo() const override {
    return lldb::eTypeIsPointer | lldb::eTypeIsMember | lldb::eTypeHasValue;
  }

private:
  static uint8_t ToStoredSize(std::optional<uint64_t> byte_size) {
    assert(byte_size.value_or(0) <= UINT8_MAX &&
           "member-pointer size out of range");
    return static_cast<uint8_t>(byte_size.value_or(0));
  }

  TypeRef m_member_type;
  TypeRef m_containing_type;
  uint8_t m_byte_size = 0;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_MEMBERPOINTERTYPE_H
