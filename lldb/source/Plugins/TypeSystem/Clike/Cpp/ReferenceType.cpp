//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Cpp/ReferenceType.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char ReferenceType::ID = 0;

std::string
ReferenceType::GetDisplayName(const DisplayNameOptions &opts) const {
  return GetPointeeType()->GetPointeeDisplayName(m_is_rvalue ? "&&" : "&",
                                                 opts);
}

std::string ReferenceType::GetCanonicalName(bool base_only) const {
  return GetPointeeType()->GetPointeeCanonicalName(m_is_rvalue ? "&&" : "&",
                                                   base_only);
}
