//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/BlockPointerType.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char BlockPointerType::ID = 0;

std::string
BlockPointerType::GetDisplayName(const DisplayNameOptions &opts) const {
  return GetPointeeType()->GetPointeeDisplayName("^", opts);
}

std::string BlockPointerType::GetCanonicalName(bool base_only) const {
  return GetPointeeType()->GetPointeeCanonicalName("^", base_only);
}
