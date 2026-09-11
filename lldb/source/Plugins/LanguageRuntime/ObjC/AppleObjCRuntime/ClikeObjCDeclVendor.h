//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_LANGUAGERUNTIME_OBJC_APPLEOBJCRUNTIME_CLIKEOBJCDECLVENDOR_H
#define LLDB_SOURCE_PLUGINS_LANGUAGERUNTIME_OBJC_APPLEOBJCRUNTIME_CLIKEOBJCDECLVENDOR_H

#include "Plugins/LanguageRuntime/ObjC/ObjCLanguageRuntime.h"
#include "lldb/Symbol/DeclVendor.h"

namespace lldb_private {

/// TypeSystemClike-backed counterpart to AppleObjCDeclVendor. It serves
/// non-expression consumers (FindTypes) but never synthesizes clang decls.
/// FindDecls() deliberately returns nothing: GetRuntimeType() unconditionally
/// prefers its result, and the runtime's crude reconstruction (untyped
/// id/Class/SEL ivars) would replace the better debug-info type.
class ClikeObjCDeclVendor : public DeclVendor {
public:
  ClikeObjCDeclVendor(ObjCLanguageRuntime &runtime);

  static bool classof(const DeclVendor *vendor) {
    return vendor->GetKind() == eClikeObjCDeclVendor;
  }

  uint32_t FindDecls(ConstString name, bool append, uint32_t max_matches,
                     std::vector<CompilerDecl> &decls) override;

  std::vector<CompilerType> FindTypes(ConstString name,
                                      uint32_t max_matches) override;

private:
  ObjCLanguageRuntime &m_runtime;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_LANGUAGERUNTIME_OBJC_APPLEOBJCRUNTIME_CLIKEOBJCDECLVENDOR_H
