//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SYMBOLFILEPARSER_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SYMBOLFILEPARSER_H

namespace lldb_private {
namespace clike {

class Type;

/// The queries a TypeSystemClike forwards to the parser that fills it from
/// the debug info of a symbol file. A parser registers itself with
/// TypeSystemClike::SetParser.
class SymbolFileParser {
public:
  virtual ~SymbolFileParser();

  /// Parse the member functions of \p type, which must already be complete.
  /// Member functions are parsed lazily, separate from record completion.
  /// Does nothing for non-record types.
  virtual void CompleteMemberFunctions(Type &type) = 0;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SYMBOLFILEPARSER_H
