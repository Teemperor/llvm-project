//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DeclarationContext.h"

using namespace lldb_private::clike;

char DeclarationContext::ID;
char GlobalScope::ID;

DeclarationContext::~DeclarationContext() = default;

const DeclarationContext *GlobalScope::GetParent() const { return nullptr; }
