//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Context.h"

#include <cassert>

using namespace lldb_private;
using namespace lldb_private::clike;

const Namespace &Context::GetNamespace(Identifier name, const Namespace *parent,
                                       bool is_inline) {
  // Deduplicate by (parent, name, is_inline). This compares the name's
  // characters: the data pointer of an interned name doesn't identify it, as
  // an empty name (an anonymous namespace) occupies no storage and so can
  // share its data pointer with the next name interned after it.
  auto key = std::make_tuple(parent, name.GetName(), is_inline);
  auto it = m_namespace_map.find(key);
  if (it != m_namespace_map.end())
    return *it->second;

  // Namespace's constructor is private; Context is a friend, so construct it
  // directly here rather than via make_unique.
  m_namespaces.emplace_back(
      std::unique_ptr<Namespace>(new Namespace(name, parent, is_inline)));
  const Namespace *ns = m_namespaces.back().get();
  m_namespace_map.emplace(key, ns);
  return *ns;
}

const FunctionScope &
Context::GetFunctionScope(Identifier name, const DeclarationContext *parent) {
  // Like GetNamespace, this compares the name's characters.
  auto key = std::make_pair(parent, name.GetName());
  auto it = m_function_scope_map.find(key);
  if (it != m_function_scope_map.end())
    return *it->second;

  m_function_scopes.emplace_back(
      std::unique_ptr<FunctionScope>(new FunctionScope(name, parent)));
  const FunctionScope *scope = m_function_scopes.back().get();
  m_function_scope_map.emplace(key, scope);
  return *scope;
}

const Decl *Context::GetOrCreateDecl(Decl::Payload payload) {
  if (auto it = m_decl_map.find(payload); it != m_decl_map.end())
    return it->second;
  m_decls.push_back(std::make_unique<Decl>(Decl{payload}));
  const Decl *result = m_decls.back().get();
  m_decl_map[payload] = result;
  return result;
}

BuiltinType *Context::GetBuiltinType(llvm::StringRef name,
                                     std::optional<uint64_t> byte_size,
                                     lldb::Encoding encoding,
                                     lldb::Format format) {
  // Prefer the shared canonical instance when the attributes describe one of
  // the enumerated builtin types. This way we don't end up with two types that
  // represent types like 'int'.
  if (std::optional<BuiltinType *> known =
          builtin_types.Match(name, encoding, byte_size))
    return *known;

  // Otherwise fall back to a bespoke type owned by this Context.
  return Track(std::make_unique<BuiltinType>(
      GetIdentifier(name), byte_size,
      builtin_types.GetAlignmentInBits(encoding, byte_size), encoding, format));
}

// The name of an unnamed record, like clang's TagDecl::printName.
static std::string GetUnnamedRecordName(bool is_union, bool is_class_keyword,
                                        bool is_anonymous) {
  llvm::StringRef adj = is_anonymous ? "anonymous" : "unnamed";
  llvm::StringRef kind =
      is_union ? "union" : (is_class_keyword ? "class" : "struct");
  return ("(" + adj + " " + kind + ")").str();
}

RecordType &Context::CreateRecordType(const DeclarationContext &decl_context,
                                      llvm::StringRef name,
                                      std::optional<uint64_t> byte_size,
                                      bool is_cpp_class, bool is_union,
                                      bool is_class_keyword,
                                      bool is_anonymous) {
  assert((!is_anonymous || name.empty()) && "anonymous records are unnamed");
  bool is_unnamed = name.empty();
  Identifier id = GetIdentifier(
      is_unnamed
          ? GetUnnamedRecordName(is_union, is_class_keyword, is_anonymous)
          : name);
  if (is_cpp_class)
    return *Track(std::make_unique<ClassType>(id, decl_context, byte_size,
                                              is_union, is_class_keyword,
                                              is_unnamed, is_anonymous));
  return *Track(std::make_unique<StructType>(id, decl_context, byte_size,
                                             is_union, is_class_keyword,
                                             is_unnamed, is_anonymous));
}

ObjCInterfaceType &
Context::CreateObjCInterfaceType(const DeclarationContext &decl_context,
                                 llvm::StringRef name,
                                 std::optional<uint64_t> byte_size) {
  return *Track(std::make_unique<ObjCInterfaceType>(GetIdentifier(name),
                                                    decl_context, byte_size));
}

ArrayType &Context::CreateArrayType(TypeRef element_type,
                                    std::optional<uint64_t> num_elements,
                                    bool is_vector, uint64_t die_uid) {
  return *Track(std::make_unique<ArrayType>(element_type, num_elements,
                                            is_vector, die_uid));
}

PointerType &Context::CreatePointerType(TypeRef pointee_type) {
  // Unique pointer types like clang does, so independently formed `T *` types
  // compare equal (CompilerType equality is identity).
  auto key = std::make_pair(&pointee_type.Get(), /*is_block=*/false);
  if (auto it = m_pointer_map.find(key); it != m_pointer_map.end())
    return *it->second;
  PointerType *result = Track(std::make_unique<PointerType>(pointee_type));
  m_pointer_map[key] = result;
  return *result;
}

BlockPointerType &Context::CreateBlockPointerType(TypeRef pointee_type) {
  // Uniqued like a plain pointer (see CreatePointerType), but the is-block bit
  // in the key keeps a block `T (^)` distinct from a plain `T *`.
  auto key = std::make_pair(&pointee_type.Get(), /*is_block=*/true);
  if (auto it = m_pointer_map.find(key); it != m_pointer_map.end())
    return llvm::cast<BlockPointerType>(*it->second);
  BlockPointerType *result =
      Track(std::make_unique<BlockPointerType>(pointee_type));
  m_pointer_map[key] = result;
  return *result;
}

ReferenceType &Context::CreateReferenceType(TypeRef pointee_type,
                                            bool is_rvalue) {
  return *Track(std::make_unique<ReferenceType>(
      pointee_type, is_rvalue, m_opts.GetBuiltinSizes().pointer_size));
}

MemberPointerType &
Context::CreateMemberPointerType(TypeRef pointee_type, TypeRef containing_type,
                                 std::optional<uint64_t> byte_size) {
  // Itanium ABI: a pointer to a non-static member function is two pointers
  // wide (the function pointer, or vtable-offset-tagged equivalent, plus the
  // `this` adjustment); a pointer to a non-static data member is one pointer
  // wide (the byte offset of the member).
  if (!byte_size) {
    uint64_t pointer_size = m_opts.GetBuiltinSizes().pointer_size;
    byte_size =
        pointee_type.Get().IsFunction() ? 2 * pointer_size : pointer_size;
  }
  return *Track(std::make_unique<MemberPointerType>(
      pointee_type, containing_type, *byte_size));
}

TypedefType &Context::CreateTypedefType(const DeclarationContext &decl_context,
                                        llvm::StringRef name,
                                        TypeRef underlying_type) {
  return *Track(std::make_unique<TypedefType>(GetIdentifier(name), decl_context,
                                              underlying_type));
}

CVQualifiedType &Context::CreateCVQualifiedType(TypeRef underlying_type,
                                                bool is_const,
                                                bool is_volatile) {
  return *Track(std::make_unique<CVQualifiedType>(underlying_type, is_const,
                                                  is_volatile));
}

PtrAuthType &Context::CreatePtrAuthType(TypeRef underlying_type, unsigned key,
                                        bool addr_discriminated,
                                        unsigned extra_discriminator) {
  return *Track(std::make_unique<PtrAuthType>(
      underlying_type,
      PtrAuthQualifier{key, addr_discriminated, extra_discriminator}));
}

ElaboratedType &Context::CreateElaboratedType(llvm::StringRef spelling,
                                              TypeRef underlying_type) {
  return *Track(std::make_unique<ElaboratedType>(underlying_type,
                                                 GetIdentifier(spelling)));
}

EnumType &Context::CreateEnumType(const DeclarationContext &decl_context,
                                  llvm::StringRef name,
                                  std::optional<uint64_t> byte_size,
                                  TypeRef underlying_type, bool is_scoped,
                                  std::vector<Enumerator> enumerators) {
  bool is_unnamed = name.empty();
  return *Track(std::make_unique<EnumType>(
      GetIdentifier(is_unnamed ? "(unnamed enum)" : name), decl_context,
      byte_size, underlying_type, is_scoped, std::move(enumerators),
      is_unnamed));
}

FunctionType &
Context::CreateFunctionType(TypeRef return_type, llvm::ArrayRef<TypeRef> params,
                            bool is_variadic, bool use_void_for_empty_params,
                            llvm::ArrayRef<Identifier> param_names,
                            CallingConvention calling_convention) {
  return *Track(std::make_unique<FunctionType>(
      return_type, std::vector<TypeRef>(params.begin(), params.end()),
      std::vector<Identifier>(param_names.begin(), param_names.end()),
      is_variadic, use_void_for_empty_params, calling_convention));
}

ComplexType &Context::CreateComplexType(TypeRef element_type) {
  return *Track(std::make_unique<ComplexType>(element_type));
}
