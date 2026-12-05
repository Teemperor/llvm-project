//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_LOOKUP_LOOKUPINTERNAL_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_LOOKUP_LOOKUPINTERNAL_H

namespace lldb_private {

class Target;
class TypeSystemClike;

/// The scratch TypeSystemClike that owns result/persistent types.
TypeSystemClike *GetScratchClike(Target *target);

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_LOOKUP_LOOKUPINTERNAL_H
