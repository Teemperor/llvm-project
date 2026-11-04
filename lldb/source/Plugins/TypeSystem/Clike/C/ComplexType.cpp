//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/ComplexType.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char ComplexType::ID = 0;

std::string ComplexType::GetDisplayName(const DisplayNameOptions &opts) const {
  return "_Complex " + GetElementType()->GetDisplayName(opts);
}

std::string ComplexType::GetCanonicalName(bool base_only) const {
  // The canonical name of a complex type is its display name.
  return GetDisplayName(DisplayNameOptions());
}
