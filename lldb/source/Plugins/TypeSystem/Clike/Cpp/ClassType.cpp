//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"

#include "Plugins/TypeSystem/Clike/Context.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char ClassType::ID = 0;

std::optional<uint64_t> ClassType::GetAlignmentInBits() const {
  uint64_t min_alignment = 8;
  if (IsPolymorphic())
    min_alignment = GetOwningContext()
                        .GetLanguageOpts()
                        .GetBuiltinAlignments()
                        .pointer_align;
  return ComputeAlignmentInBits(min_alignment);
}
