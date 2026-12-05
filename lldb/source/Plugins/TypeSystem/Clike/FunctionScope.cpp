//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "FunctionScope.h"

using namespace lldb_private::clike;

char FunctionScope::ID;

const DeclarationContext *FunctionScope::GetParent() const { return m_parent; }

std::string FunctionScope::GetQualifiedName() const {
  return QualifyName(m_parent, m_name.GetName());
}
