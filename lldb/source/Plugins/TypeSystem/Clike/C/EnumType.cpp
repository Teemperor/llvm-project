//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/EnumType.h"

#include "llvm/ADT/APSInt.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char EnumType::ID = 0;

std::string
EnumType::GetTemplateArgValueName(uint64_t value,
                                  const DisplayNameOptions &opts) const {
  // An enum-typed argument prints as `EnumName::Enumerator` when the value
  // matches one of the enumerators, mirroring clang's TemplateArgument::print
  // (which uses the matching enumerator's name). If no enumerator matches,
  // clang falls back to the cast form `(EnumName)value`.
  std::string enum_name = GetDisplayName(opts);
  for (const Enumerator &e : GetEnumerators()) {
    // The argument is a 64-bit value that is sign-extended for signed types,
    // so bring the enumerator's bits into the same form.
    if (llvm::APSInt(e.GetValue(), !IsSigned()).extOrTrunc(64).getZExtValue() ==
        value)
      return enum_name + "::" + e.GetName().GetName().str();
  }
  std::string value_str = IsSigned()
                              ? std::to_string(static_cast<int64_t>(value))
                              : std::to_string(value);
  return "(" + enum_name + ")" + value_str;
}
