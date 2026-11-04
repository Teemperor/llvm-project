//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"

#include "llvm/Support/Casting.h"

using namespace lldb_private;
using namespace lldb_private::clike;

char Namespace::ID;

const Namespace *Namespace::GetParent() const { return m_parent; }

std::string Namespace::GetQualifiedName() const {
  return QualifyName(m_parent, IsAnonymous()
                                   ? llvm::StringRef("(anonymous namespace)")
                                   : m_name.GetName());
}

const Namespace *clike::GetEnclosingNamespace(const DeclarationContext *ctx) {
  for (; ctx; ctx = ctx->GetParent())
    if (const auto *ns = llvm::dyn_cast<Namespace>(ctx))
      return ns;
  return nullptr;
}
