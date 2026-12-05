//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_INTERFACE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_INTERFACE_H

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "llvm/Support/Casting.h"
#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/DeclarationContext.h"
#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// An Objective-C method: only what an expression needs to build a
/// clang::ObjCMethodDecl and send it. The full name (`-[Class sel:]`) encodes
/// the selector and instance/class-ness; the signature excludes self/_cmd.
struct ObjCMethod {
  /// The full name as written in the debug info, e.g. `+[Foo doThing:with:]`.
  Identifier name;
  /// The method's type (a FunctionType); its parameters exclude the implicit
  /// `self`/`_cmd` parameters.
  TypeRef type;
  /// The asm label (an lldb FunctionCallLabel) the call resolves through.
  Identifier asm_label;
  /// True for a class method (`+[...]`), false for an instance method.
  bool is_class_method = false;
  bool is_variadic = false;
  /// True for an `objc_direct` method. The synthesized decl needs an
  /// ObjCDirectAttr so calls are direct, as such methods aren't registered with
  /// the runtime and a dynamic send would fail.
  bool is_direct = false;
  /// True if the declared return type is `instancetype`, so a class-method send
  /// (`[NSURL URLWithString:...]`) types as `NSURL *` rather than `id`. The
  /// stored FunctionType returns a placeholder `id` for the generator to fix.
  bool returns_instancetype = false;

  /// Every other member has a sensible default; the type does not.
  explicit ObjCMethod(TypeRef type) : type(type) {}
};

/// An Objective-C class (`@interface Foo`), with ivars modeled as fields and
/// the superclass as the one base class. DWARF ivar offsets are always 0, so
/// stored offsets are only a fallback for the runtime's
/// `OBJC_IVAR_$_Class.ivar` symbols (see TypeSystemClike::GetChildAtIndex).
class ObjCInterfaceType
    : public llvm::RTTIExtends<ObjCInterfaceType, RecordType> {
public:
  static char ID;

  ObjCInterfaceType(Identifier name, const DeclarationContext &decl_context,
                    Identifier unqualified_name,
                    std::optional<uint64_t> byte_size = std::nullopt)
      : RTTIExtends(name, decl_context, unqualified_name, byte_size) {}

  bool IsObjCInterface() const override { return true; }
  // An Objective-C interface is an Objective-C construct. Reporting ObjC is
  // what routes it to the ObjC language runtime for dynamic-type resolution
  // (see ValueObjectDynamicValue::UpdateValue).
  lldb::LanguageType GetMinimumLanguage() const override {
    return lldb::eLanguageTypeObjC;
  }

  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassObjCObject;
  }
  uint32_t GetTypeInfo() const override;

  // The superclass is exposed as this interface's single base class.
  uint32_t GetNumBaseClasses() const override { return m_superclass ? 1 : 0; }
  const BaseClass *GetBaseClassAtIndex(uint32_t idx) const override {
    if (idx == 0 && m_superclass)
      return &*m_superclass;
    return nullptr;
  }

  /// Objective-C methods of this interface (used to build ObjCMethodDecls so
  /// the expression parser can type-check and lower a message send). Parsed
  /// lazily alongside member functions (see AreMemberFunctionsParsed).
  uint32_t GetNumObjCMethods() const override { return m_objc_methods.size(); }
  const ObjCMethod *GetObjCMethodAtIndex(uint32_t idx) const override {
    if (idx < m_objc_methods.size())
      return &m_objc_methods[idx];
    return nullptr;
  }

private:
  // Gated like RecordType's mutators (see there): only Context, reached through
  // a Builder, may set the superclass.
  friend class Context;
  void SetSuperClass(TypeRef type) {
    m_superclass = BaseClass{type, /*byte_offset=*/0, /*is_virtual=*/false,
                             /*vbase_offset_offset=*/std::nullopt};
  }
  void AddObjCMethod(ObjCMethod method) {
    m_objc_methods.push_back(std::move(method));
  }

  std::optional<BaseClass> m_superclass;
  std::vector<ObjCMethod> m_objc_methods;
};

/// True if \p t is the opaque `objc_object`/`objc_class` record that
/// `id`/`Class` point to; debug info models those as typedefs of pointers to
/// it. \p t should already be desugared.
bool IsOpaqueObjCObjectRecord(const Type *t);

/// True if \p t is an `@interface` or an opaque `id`/`Class` record, i.e. the
/// pointee of an ObjC object pointer. \p t should already be desugared.
bool IsObjCObjectType(const Type *t);

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_OBJC_INTERFACE_H
