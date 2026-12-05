//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeExpressionDeclMap.h"

#include "lldb/Core/ModuleList.h"
#include "lldb/Symbol/Symbol.h"
#include "lldb/Symbol/SymbolContext.h"
#include "lldb/Target/Target.h"

using namespace lldb_private;
using namespace lldb;

lldb::addr_t ClikeExpressionDeclMap::GetSymbolAddress(ConstString name,
                                                      lldb::SymbolType type) {
  if (!m_target)
    return LLDB_INVALID_ADDRESS;

  SymbolContextList sc_list;
  m_target->GetImages().FindSymbolsWithNameAndType(name, type, sc_list);
  for (const SymbolContext &sc : sc_list) {
    if (sc.symbol) {
      Address addr = sc.symbol->GetAddress();
      lldb::addr_t load_addr = addr.GetLoadAddress(m_target.get());
      if (load_addr != LLDB_INVALID_ADDRESS)
        return load_addr;
    }
  }
  return LLDB_INVALID_ADDRESS;
}
