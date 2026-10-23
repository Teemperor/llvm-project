//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Turns the Objective-C runtime's type encodings (e.g. "i16@0:8") into clike
// types, for classes whose ivars or methods aren't in the debug info.
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_OBJCMETHODSIGNATURE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_OBJCMETHODSIGNATURE_H

#include "lldb/Symbol/CompilerType.h"

#include "llvm/ADT/StringRef.h"

#include <string>
#include <vector>

namespace lldb_private {
namespace clike {

class Builder;
class ObjCInterfaceType;

/// Splits a runtime method type encoding (e.g. "i16@0:8") into per-argument
/// type strings, dropping the stack offsets. A port of AppleObjCDeclVendor's
/// ObjCRuntimeMethodType; digits inside `{}`/`[]`/`()` belong to the type, so
/// nesting depth must be tracked.
class ObjCRuntimeMethodSignature {
public:
  explicit ObjCRuntimeMethodSignature(const char *types);

  /// Whether the encoding parsed cleanly. A false value means corrupt or
  /// unsupported runtime metadata; the type list is then meaningless.
  explicit operator bool() const { return m_is_valid; }

  size_t GetNumTypes() const { return m_types.size(); }
  llvm::StringRef GetTypeAtIndex(size_t idx) const { return m_types[idx]; }

private:
  std::vector<std::string> m_types;
  bool m_is_valid = false;
};

/// Create a complete, empty record for an opaque ObjC runtime type
/// (`objc_object`, `objc_class`, `objc_selector`) so `id`/`Class`/`SEL` can be
/// dereferenced like in TypeSystemClang. It has a one-byte size because
/// ValueObject treats a zero size as having no dereference child.
CompilerType CreateOpaqueObjCRecordType(Builder &builder, llvm::StringRef name);

/// Realize a single Objective-C type-encoding (e.g. "i", "f", "^v", "@") into a
/// type created through \p builder, advancing \p enc past what it consumed.
/// Returns an empty CompilerType for an unrecognized encoding (notably a
/// struct-by-value `{...}`, which is not handled).
CompilerType RealizeObjCEncoding(Builder &builder, llvm::StringRef &enc);

/// Add the runtime-reported \p selector to \p iface as an ObjCMethod with a
/// signature realized from \p type_encoding (e.g. "i16@0:8"). Does nothing if
/// the encoding can't be fully decoded, like AppleObjCDeclVendor.
void AddRuntimeObjCMethod(Builder &builder, ObjCInterfaceType &iface,
                          llvm::StringRef class_name, const char *selector,
                          const char *type_encoding, bool is_class_method);

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_OBJCMETHODSIGNATURE_H
