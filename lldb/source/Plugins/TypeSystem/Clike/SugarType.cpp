//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "SugarType.h"

using namespace lldb_private::clike;

// LLVM RTTI.
char SugarType::ID = 0;

Type *SugarType::Desugar() { return m_underlying_type.Get().Desugar(); }
