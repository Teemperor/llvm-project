//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Cpp/MemberPointerType.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char MemberPointerType::ID = 0;

std::optional<uint64_t> MemberPointerType::GetAlignmentInBits() const {
  std::optional<uint64_t> size = GetByteSize();
  if (!size)
    return std::nullopt;
  return (IsMemberFunctionPointer() ? *size / 2 : *size) * 8;
}

std::string
MemberPointerType::GetDisplayName(const DisplayNameOptions &opts) const {
  return GetMemberType().GetPointeeDisplayName(
      GetContainingType().GetDisplayName(opts) + "::*", opts);
}

std::string MemberPointerType::GetName() const {
  return GetMemberType().GetPointeeName(GetContainingType().GetName() + "::*");
}
