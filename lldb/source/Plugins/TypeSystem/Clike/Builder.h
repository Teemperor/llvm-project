//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILDER_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILDER_H

#include "Context.h"

#include "lldb/Symbol/CompilerType.h"
#include "lldb/lldb-enumerations.h"

#include <cstdint>
#include <optional>

namespace lldb_private {

class TypeSystemClike;

namespace clike {

/// The mutating interface used to populate a TypeSystemClike (e.g. by the DWARF
/// parser). Not thread safe: all mutations run single-threaded, under the
/// Module mutex or on the driver thread, which is also why
/// DWARFASTParserClike's kMemberResolutionPolicy runs its futures deferred.
class Builder {
public:
  explicit Builder(TypeSystemClike &ts);

  Builder(const Builder &) = delete;
  Builder &operator=(const Builder &) = delete;

  // Type creation.
  CompilerType GetBuiltinType(llvm::StringRef name,
                              std::optional<uint64_t> byte_size,
                              lldb::Encoding encoding, lldb::Format format);
  /// The `void` builtin type. DWARF encodes `void` as the absence of a
  /// DW_AT_type, so the parser uses this to fill in the underlying type of a
  /// cv-qualified or typedef'd `void` (e.g. the pointee of a `const void *`).
  CompilerType GetVoidType();
  /// Create a record type declared in \p decl_context, whose name without
  /// the enclosing scopes is \p unqualified_name (which must come from
  /// GetIdentifier). Its members are added during completion.
  CompilerType CreateRecordType(const DeclarationContext &decl_context,
                                llvm::StringRef name,
                                std::optional<uint64_t> byte_size,
                                bool is_cpp_class, bool is_union = false,
                                bool is_class_keyword = false,
                                Identifier unqualified_name = Identifier());
  /// Create an Objective-C class type (`@interface`). Ivars are added as fields
  /// (via AddField) and the superclass via SetObjCSuperClass during completion.
  CompilerType
  CreateObjCInterfaceType(const DeclarationContext &decl_context,
                          llvm::StringRef name,
                          std::optional<uint64_t> byte_size,
                          Identifier unqualified_name = Identifier());
  /// Create an array of \p num_elements \p element_type elements (of unknown
  /// bound if std::nullopt). \p is_vector marks a vector type; \p die_uid is
  /// the DIE used to re-resolve a runtime bound (see ArrayType).
  CompilerType CreateArrayType(CompilerType element_type,
                               std::optional<uint64_t> num_elements,
                               bool is_vector = false,
                               uint64_t die_uid = UINT64_MAX);
  /// Create a pointer to \p pointee_type (an empty CompilerType denotes a
  /// `void *`).
  CompilerType CreatePointerType(CompilerType pointee_type);
  /// Create an Apple "blocks" pointer (`int (^)(int)`) over \p pointee_type
  /// (a FunctionType).
  CompilerType CreateBlockPointerType(CompilerType pointee_type);
  /// Create an lvalue or rvalue reference to \p pointee_type.
  CompilerType CreateReferenceType(CompilerType pointee_type, bool is_rvalue);
  /// Create a pointer-to-member of \p containing_type, pointing at a data
  /// member/member function of type \p pointee_type.
  CompilerType CreateMemberPointerType(CompilerType pointee_type,
                                       CompilerType containing_type);
  /// Create a typedef named \p name aliasing \p underlying_type, declared in
  /// \p decl_context.
  CompilerType CreateTypedefType(const DeclarationContext &decl_context,
                                 llvm::StringRef name,
                                 CompilerType underlying_type,
                                 Identifier unqualified_name = Identifier());
  /// Create a const- and/or volatile-qualified version of \p underlying_type.
  CompilerType CreateCVQualifiedType(CompilerType underlying_type,
                                     bool is_const, bool is_volatile);
  /// Create a `__ptrauth`-qualified version of \p underlying_type (a signed
  /// pointer, or a typedef thereof).
  CompilerType CreatePtrAuthType(CompilerType underlying_type, unsigned key,
                                 bool addr_discriminated,
                                 unsigned extra_discriminator);
  /// Create display sugar preserving the source \p spelling (e.g. `::Struct`)
  /// over \p underlying_type. Transparent apart from the display name.
  CompilerType CreateElaboratedType(llvm::StringRef spelling,
                                    CompilerType underlying_type);
  /// Create an enumeration type with the given \p enumerators (whose names
  /// must come from GetIdentifier), declared in \p decl_context.
  CompilerType CreateEnumType(const DeclarationContext &decl_context,
                              llvm::StringRef name,
                              std::optional<uint64_t> byte_size,
                              CompilerType underlying_type, bool is_scoped,
                              std::vector<Enumerator> enumerators = {},
                              Identifier unqualified_name = Identifier());
  /// Create a function type returning \p return_type (empty means `void`).
  /// \p param_names may be shorter than \p param_types and is kept for clang
  /// ParmVarDecls. Returns an invalid CompilerType if a parameter type can't be
  /// referenced, as the signature can't be modeled faithfully then.
  CompilerType
  CreateFunctionType(CompilerType return_type,
                     llvm::ArrayRef<CompilerType> param_types, bool is_variadic,
                     bool use_void_for_empty_params = false,
                     llvm::ArrayRef<llvm::StringRef> param_names = {});
  /// Create a `_Complex` type over \p element_type.
  CompilerType CreateComplexType(CompilerType element_type);
  /// Describes a C++ member function for AddMemberFunction.
  struct MemberFunctionInfo {
    llvm::StringRef name;
    /// The function's type. Its parameters exclude the implicit object
    /// parameter.
    CompilerType function_type;
    /// The FunctionCallLabel the call resolves through.
    llvm::StringRef asm_label;
    llvm::StringRef mangled_name;
    bool is_static = false;
    bool is_const = false;
    bool is_volatile = false;
    bool is_virtual = false;
    RefQualifier ref_qualifier = RefQualifier::None;
    MemberFunctionKind kind = MemberFunctionKind::Method;
  };
  /// Add a member function to \p record. Member functions are C++-only, so this
  /// takes a ClassType.
  void AddMemberFunction(ClassType &record, const MemberFunctionInfo &info);
  /// Add a static data member to \p record. \p mangled_name is the linkage name
  /// used to resolve the member's runtime storage (empty for a constant-only
  /// member); \p const_value is its compile-time constant, if any. Static data
  /// members are C++-only, so this takes a ClassType.
  void AddStaticDataMember(ClassType &record, llvm::StringRef name, Type *type,
                           llvm::StringRef mangled_name,
                           std::optional<uint64_t> const_value);
  /// Intern a name into the Context so it can be used for a type or record
  /// member. All Identifiers must be created this way.
  Identifier GetIdentifier(llvm::StringRef name);

  /// The global scope of the Context (see Context::GetGlobalScope), i.e. the
  /// declaration context of types that are not nested in any scope.
  const DeclarationContext &GetGlobalScope();

  /// Intern a namespace (see Context::GetNamespace).
  const Namespace *GetNamespace(llvm::StringRef name, const Namespace *parent,
                                bool is_inline);

  /// Intern a function scope (see Context::GetFunctionScope).
  const FunctionScope *GetFunctionScope(llvm::StringRef name,
                                        const DeclarationContext *parent);

  // Structural completion of a record type.
  void SetRecordComplete(RecordType &record);
  /// Record the size of \p record, created from a forward declaration (which
  /// carries no size), from the definition it is completed against.
  void SetRecordByteSize(RecordType &record, uint64_t byte_size);
  /// Record an alignment for \p record that the debug info specified
  /// explicitly (see RecordType::GetExplicitAlignmentInBits).
  void SetRecordExplicitAlignmentInBits(RecordType &record, uint64_t align);
  /// Mark \p record as a class-template instantiation, including one over an
  /// empty parameter pack (which has no arguments but still prints `<>`).
  void SetRecordTemplateInstantiation(ClassType &record);
  /// Mark \p record as an anonymous struct/union (an unnamed record embedded as
  /// an unnamed member of its parent; see
  /// RecordType::IsAnonymousStructOrUnion).
  void SetRecordAnonymousStructOrUnion(RecordType &record);
  /// Record how \p record is passed/returned by value (from DWARF's
  /// DW_AT_calling_convention); see RecordType::ArgPassingKind.
  void SetRecordArgPassingKind(RecordType &record,
                               RecordType::ArgPassingKind kind);
  /// Mark \p record's member functions as parsed (they are filled in lazily,
  /// after completion; see
  /// DWARFASTParserClike::CompleteMemberFunctionsFromDWARF).
  void SetRecordMemberFunctionsParsed(RecordType &record);
  void AddField(RecordType &record, Identifier name, Type *type,
                uint64_t byte_offset, uint32_t bitfield_bit_size = 0,
                uint32_t bitfield_bit_offset = 0);
  void AddBaseClass(ClassType &record, Type *type, uint64_t byte_offset,
                    bool is_virtual = false,
                    std::optional<uint64_t> vbase_offset_offset = std::nullopt);
  /// Mark \p record as a polymorphic C++ class (it -- or a base -- has a
  /// vtable). Recorded eagerly during completion so C++ dynamic-type detection
  /// need not force lazy member-function parsing (see
  /// ClassType::IsPolymorphic).
  void SetRecordPolymorphic(ClassType &record);
  /// Set \p record's Objective-C superclass (its single base class).
  void SetObjCSuperClass(ObjCInterfaceType &record, Type *superclass);
  /// Describes an Objective-C method for AddObjCMethod.
  struct ObjCMethodInfo {
    /// The full method name (`+[Class sel:]` / `-[Class sel:]`).
    llvm::StringRef name;
    /// The method's type. Its parameters exclude the implicit self/_cmd.
    CompilerType function_type;
    /// The FunctionCallLabel the call resolves through.
    llvm::StringRef asm_label;
    bool is_class_method = false;
    bool is_variadic = false;
    bool is_direct = false;
    bool returns_instancetype = false;
  };
  /// Add an Objective-C method to \p record.
  void AddObjCMethod(ObjCInterfaceType &record, const ObjCMethodInfo &info);
  void AddTemplateArgument(ClassType &record, lldb::TemplateArgumentKind kind,
                           Type *type, uint64_t integral_value,
                           bool is_default);
  /// Add a template-template argument (a template-template parameter such as
  /// the `T1` in `C<float, T1>`), which is not a modeled type and so is kept by
  /// name only.
  void AddTemplateTemplateArgument(ClassType &record, llvm::StringRef name,
                                   bool is_default);
  void AddNestedType(RecordType &record, Identifier name, Type *type);

private:
  /// Wrap \p type into a TypeRef, or std::nullopt for an empty CompilerType or
  /// one from another kind of type system. The type may be owned by another
  /// Context, as each node records its owner (see Type::GetOwningContext).
  std::optional<TypeRef> ToTypeRef(const CompilerType &type);
  /// Wrap a Type (e.g. one the DWARF parser resolved) into a TypeRef. Null
  /// yields std::nullopt.
  std::optional<TypeRef> ToTypeRef(Type *type) const;
  /// Like ToTypeRef, but falls back to the `void` builtin. DWARF omits the type
  /// of `void *` pointees and `void` returns; referencing `void` instead of
  /// nothing spares consumers a null check.
  TypeRef ToTypeRefOrVoid(const CompilerType &type);

  TypeSystemClike &m_ts;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILDER_H
