//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/EnumType.h"

#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/StringExtras.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char EnumType::ID = 0;

std::string
EnumType::GetTemplateArgValueName(const llvm::APSInt &value,
                                  const DisplayNameOptions &opts) const {
  // An enum-typed argument prints as `EnumName::Enumerator` when the value
  // matches one of the enumerators, mirroring clang's TemplateArgument::print
  // (which uses the matching enumerator's name). If no enumerator matches,
  // clang falls back to the cast form `(EnumName)value`.
  std::string enum_name = GetDisplayName(opts);
  for (const Enumerator &e : GetEnumerators())
    if (llvm::APSInt::isSameValue(llvm::APSInt(e.GetValue(), !IsSigned()),
                                  value))
      return enum_name + "::" + e.GetName().GetName().str();
  return "(" + enum_name + ")" + llvm::toString(value, 10, IsSigned());
}
