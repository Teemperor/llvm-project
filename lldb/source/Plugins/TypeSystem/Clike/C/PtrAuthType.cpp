//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/PtrAuthType.h"

#include "llvm/Support/FormatVariadic.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char PtrAuthType::ID = 0;

std::string PtrAuthType::Qualify(std::string underlying_name) const {
  // Render the ARMv8.3 pointer-auth qualifier as
  // `__ptrauth(key,addr_disc,extra)`, matching clang's TypePrinter /
  // TypeSystemClang spelling.
  std::string qualifier =
      llvm::formatv("__ptrauth({0},{1},{2})", GetKey(),
                    IsAddressDiscriminated() ? 1 : 0, GetExtraDiscriminator())
          .str();
  // Clang spells the qualifier as a declarator suffix on a pointer
  // (`int *__ptrauth(...)`) but as a prefix otherwise (`__ptrauth(...)
  // intp`).
  if (GetUnderlyingType()->IsPointer())
    return underlying_name + qualifier;
  return qualifier + " " + underlying_name;
}

std::string PtrAuthType::GetDisplayName(const DisplayNameOptions &opts) const {
  return Qualify(GetUnderlyingType()->GetDisplayName(opts));
}

std::string PtrAuthType::GetCanonicalName(bool base_only) const {
  return Qualify(GetUnderlyingType()->GetCanonicalName(base_only));
}
