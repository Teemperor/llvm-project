//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/PointerType.h"

#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char PointerType::ID = 0;

std::optional<uint64_t> PointerType::GetByteSize() const {
  // A pointer is the target's pointer width, taken from the Context that owns
  // this type -- so this works for a `void *` too, which has no pointee to ask.
  return GetOwningContext().GetPointerSize();
}

Type *PointerType::GetTransparentChildPointee() {
  Type *pointee = GetPointeeType();
  // A pointer to an ObjC interface is always transparent: an ObjC object is
  // only ever reached through a pointer, so its children are the interface's
  // ivars/superclass. (The interface is completed by the caller, which has the
  // SymbolFile.)
  if (pointee->Desugar()->IsObjCInterface())
    return pointee;
  // `void *` falls out here rather than needing its own check: `void` is
  // neither an aggregate nor an ObjC interface.
  if (pointee->IsAggregate() && pointee->IsComplete())
    return pointee;
  return nullptr;
}

Type *PointerType::GetNamedMemberPointee() {
  Type *pointee = GetPointeeType();
  return pointee->IsAggregate() ? pointee : nullptr;
}

uint32_t PointerType::GetTypeInfo() const {
  uint32_t info =
      lldb::eTypeHasChildren | lldb::eTypeIsPointer | lldb::eTypeHasValue;
  // A pointer to an Objective-C object (`Foo *` / `id` / `Class`) is itself an
  // Objective-C construct: report eTypeIsObjC so that the value printer's
  // ObjC pointer-expansion (dwim-print's SetExpandPointerTypeFlags) and the
  // ObjC language runtime treat it as an object pointer, and so e.g.
  // ObjCLanguage::IsNilReference prints a null `id` as "nil" instead of "0x0".
  // (Sugar between the pointer and the interface is peeled by the caller via
  // Desugar; the pointee stored here is normally the interface directly.)
  if (IsObjCObjectType(GetPointeeType()))
    info |= lldb::eTypeIsObjC;
  return info;
}

lldb::LanguageType PointerType::GetMinimumLanguage() const {
  const Type *pointee = GetPointeeType()->Desugar();
  // An ObjC object pointer (`NSObject *`, or the `id`/`Class` idiom -- a
  // pointer to the opaque `objc_object`/`objc_class` record) is routed to the
  // ObjC runtime for dynamic-type resolution.
  if (IsObjCObjectType(pointee))
    return lldb::eLanguageTypeObjC;
  return pointee->IsRecord() ? lldb::eLanguageTypeC_plus_plus
                             : lldb::eLanguageTypeC;
}

Type *PointerType::GetDynamicTypeCandidate(
    DynamicTypeCheck check, llvm::function_ref<void(Type *)> complete) {
  const bool check_cplusplus =
      (check & DynamicTypeCheck::CPlusPlus) != DynamicTypeCheck::None;
  const bool check_objc =
      (check & DynamicTypeCheck::ObjC) != DynamicTypeCheck::None;
  Type *pointee = GetPointeeType()->Desugar();
  // An Objective-C object is always accessed through a pointer (`Foo *` /
  // `id`), so a pointer to an ObjC interface is a possible dynamic type when
  // checking ObjC -- and never a C++ one.
  if (pointee->IsObjCInterface())
    return check_objc ? pointee : nullptr;
  // `id` is modeled as a pointer to the opaque `objc_object` record.
  if (check_objc && IsOpaqueObjCObjectRecord(pointee))
    return pointee;
  // `void *` is accepted as a possible (watered-down) dynamic pointer,
  // matching TypeSystemClang. This is accepted regardless of the
  // check flags (clang's Builtin::Void / UnknownAny
  // pointee case is not gated on them): an opaque pointer may point at either
  // a polymorphic C++ object or an ObjC object, and the ObjC runtime relies on
  // this to dynamic-type a `void *` exception pointer.
  if (pointee->IsVoid())
    return pointee;
  // A pointer to a class is dynamic iff the class is polymorphic.
  if (check_cplusplus && pointee->IsDynamicClass(complete))
    return pointee;
  return nullptr;
}

std::string PointerType::GetDisplayName(const DisplayNameOptions &opts) const {
  return GetPointeeType()->GetPointeeDisplayName("*", opts);
}

std::string PointerType::GetCanonicalName(bool base_only) const {
  return GetPointeeType()->GetPointeeCanonicalName("*", base_only);
}

std::string
PointerType::GetTemplateArgValueName(uint64_t value,
                                     const DisplayNameOptions &opts) const {
  return GetDisplayName(opts);
}
