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

class CompilerDeclContext;
class Target;
class TypeSystemClike;

namespace clike {
class Namespace;
}

/// The scratch TypeSystemClike that owns result/persistent types.
TypeSystemClike *GetScratchClike(Target *target);

/// The namespace that the function whose decl context is \p function_ctx is
/// declared in directly, i.e. not for a member function.
const clike::Namespace *
GetFunctionNamespace(const CompilerDeclContext &function_ctx);

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_LOOKUP_LOOKUPINTERNAL_H
