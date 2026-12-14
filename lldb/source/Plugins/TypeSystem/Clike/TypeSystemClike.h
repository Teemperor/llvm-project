//===-- TypeSystemClike.h -------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPESYSTEMCLIKE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPESYSTEMCLIKE_H

#include "lldb/Symbol/CompilerType.h"
#include "lldb/Symbol/TypeSystem.h"
#include "lldb/Utility/Locked.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/RWMutex.h"
#include "llvm/TargetParser/Triple.h"

#include "Builder.h"
#include "Context.h"
#include "Locking.h"

#include <memory>
#include <mutex>
#include <shared_mutex>

class DWARFASTParserClike;

namespace lldb_private {

class ObjCLanguageRuntime;

/// A TypeSystem for C-like languages such as C, C++ and Objective-C.
class TypeSystemClike : public TypeSystem {
  // LLVM RTTI support
  static char ID;

public:
  /// \p opts must already have been derived from a real target; use Create
  /// below rather than deriving them at the call site.
  TypeSystemClike(llvm::StringRef name, clike::LanguageOpts opts);
  ~TypeSystemClike() override;

  /// The type system for \p triple, or an error if language options cannot be
  /// derived for that target (see clike::LanguageOpts::Create).
  static llvm::Expected<lldb::TypeSystemSP> Create(llvm::StringRef name,
                                                   llvm::Triple triple);

  /// The target namespaces of the `using namespace` directives lexically in
  /// scope at \p block (innermost first). Used by the expression evaluator so
  /// an unqualified name is resolved through an active using-directive. Empty
  /// unless this type system was populated from DWARF.
  std::vector<CompilerDeclContext> GetUsingDirectiveNamespaces(Block &block);

  /// The `using` declarations lexically in scope at \p block (innermost
  /// first), as pairs of the imported name and the namespace declaring it.
  /// Empty unless this type system was populated from DWARF.
  std::vector<std::pair<ConstString, CompilerDeclContext>>
  GetUsingDeclarations(Block &block);

  /// The class owning the C++ member function (static or not) of
  /// \p function_block, or an invalid CompilerType. Lets the expression
  /// evaluator set up `$__lldb_class` without a `this` pointer. Empty unless
  /// this type system was populated from DWARF.
  CompilerType GetOwningClassForFunction(Block &function_block);

  /// Wrap one of our own Type nodes into a CompilerType owned by this system.
  CompilerType GetCompilerType(clike::Type *type);
  /// Constness of Type pointers is only a lock-scope safety net, so wrapping a
  /// `const Type *` obtained under a read lock is safe: any later mutation
  /// goes through a public method, which takes its own lock.
  CompilerType GetCompilerType(const clike::Type *type) {
    return GetCompilerType(const_cast<clike::Type *>(type));
  }

  /// Recover the Type node backing a CompilerType without locking. Only for
  /// code outside this class's query API (expression parser, clike::Builder)
  /// or callers already holding the lock; TypeSystemClike.cpp must use
  /// GetTypeForRead/GetTypeForWrite instead.
  static clike::Type *GetClikeType(lldb::opaque_compiler_type_t type) {
    return static_cast<clike::Type *>(type);
  }

  /// The CompilerDeclContext wrapping \p ctx, a declaration context owned by
  /// this type system. Invalid for the global scope (a null \p ctx).
  CompilerDeclContext
  GetCompilerDeclContext(const clike::DeclarationContext *ctx) {
    if (!ctx)
      return CompilerDeclContext();
    return CompilerDeclContext(this,
                               const_cast<clike::DeclarationContext *>(ctx));
  }

  /// The declaration context wrapped by the opaque pointer of a
  /// CompilerDeclContext of this type system (see GetCompilerDeclContext).
  static const clike::DeclarationContext *
  GetDeclarationContext(void *opaque_decl_ctx) {
    return static_cast<const clike::DeclarationContext *>(opaque_decl_ctx);
  }

  /// Locking: a query may reach types owned by other instances (`-gmodules`,
  /// scratch types), so it takes the locks of all instances in GetLockOrder()
  /// up front, in one global order. The locks are non-recursive: public
  /// methods lock once and delegate to *Impl/*AssumingWriteLocked helpers
  /// that never re-lock, also not when calling into another instance.
  /// @{

  using LockSet = clike::LockSet;
  template <typename PtrT> using LockedIn = clike::LockedIn<PtrT>;

  using LockedType = LockedIn<clike::Type *>;
  using SharedLockedType = LockedIn<const clike::Type *>;
  /// Same for the opaque CompilerDecl pointers (clike::Decl). There is no
  /// write counterpart as a Decl is never mutated after its creation.
  using SharedLockedDecl = LockedIn<const clike::Decl *>;

  /// The ONLY sanctioned way to get a mutable Type* out of an opaque compiler
  /// type. Do not let the raw pointer outlive the returned LockedType.
  LockedType GetTypeForWrite(lldb::opaque_compiler_type_t type) {
    return LockedType(LockSet(GetLockOrder(), /*exclusive=*/true),
                      GetClikeType(type));
  }
  /// The ONLY sanctioned way to get a read-only Type* out of an opaque
  /// compiler type. The pointer is `const`, so it cannot be used to mutate.
  SharedLockedType GetTypeForRead(lldb::opaque_compiler_type_t type) const {
    return SharedLockedType(LockSet(GetLockOrder(), /*exclusive=*/false),
                            GetClikeType(type));
  }
  /// The ONLY sanctioned way to get a read-only Decl* out of an opaque decl.
  SharedLockedDecl GetDeclForRead(void *opaque_decl) const {
    return SharedLockedDecl(LockSet(GetLockOrder(), /*exclusive=*/false),
                            static_cast<const clike::Decl *>(opaque_decl));
  }

  /// The instances a query rooted at this one may touch, including `this`,
  /// sorted by address and deduplicated, i.e. the set LockSet acquires. Must be
  /// known before locking, so it's derived from fixed structure (see
  /// AppendLockOrder) rather than from references created so far.
  llvm::SmallVector<TypeSystemClike *, 4> GetLockOrder() const;
  /// @}

  /// The target triple this type system was created for (used e.g. to build a
  /// throwaway Clang AST for ABI/vtable-layout queries).
  const llvm::Triple &GetTriple() const { return m_triple; }

  // Plugin lifecycle
  static void Initialize();
  static void Terminate();

  static llvm::StringRef GetPluginNameStatic() { return "cpp"; }

  static lldb::TypeSystemSP CreateInstance(lldb::LanguageType language,
                                           Module *module, Target *target);

  static LanguageSet GetSupportedLanguagesForTypes();
  static LanguageSet GetSupportedLanguagesForExpressions();

  // PluginInterface
  llvm::StringRef GetPluginName() override { return GetPluginNameStatic(); }

  // LLVM RTTI support
  bool isA(const void *ClassID) const override { return ClassID == &ID; }
  static bool classof(const TypeSystem *ts) { return ts->isA(&ID); }

  // CompilerDecl functions
  std::string DeclGetName(void *opaque_decl) override;
  std::string DeclGetMangledName(void *opaque_decl) override;
  CompilerType GetTypeForDecl(void *opaque_decl) override;
  Scalar DeclGetConstantValue(void *opaque_decl) override;
  std::vector<CompilerContext>
  DeclGetCompilerContext(void *opaque_decl) override;

  // CompilerDeclContext functions
  std::vector<CompilerDecl> DeclContextFindDeclByName(
      void *opaque_decl_ctx, llvm::StringRef name,
      const bool ignore_using_decls,
      CompilerContextKind kinds = CompilerContextKind::Invalid) override;
  std::string DeclContextGetName(void *opaque_decl_ctx) override;
  std::string DeclContextGetScopeQualifiedName(void *opaque_decl_ctx) override;
  std::vector<lldb_private::CompilerContext>
  DeclContextGetCompilerContext(void *opaque_decl_ctx) override;
  bool DeclContextIsClassMethod(void *opaque_decl_ctx) override;
  bool DeclContextIsContainedInLookup(void *opaque_decl_ctx,
                                      void *other_opaque_decl_ctx) override;
  lldb::LanguageType DeclContextGetLanguage(void *opaque_decl_ctx) override;

  // Tests
#ifndef NDEBUG
  bool Verify(lldb::opaque_compiler_type_t type) override;
#endif

  bool IsArrayType(lldb::opaque_compiler_type_t type,
                   CompilerType *element_type, uint64_t *size,
                   bool *is_incomplete) override;
  bool IsAggregateType(lldb::opaque_compiler_type_t type) override;
  bool IsAnonymousType(lldb::opaque_compiler_type_t type) override;
  bool IsCharType(lldb::opaque_compiler_type_t type) override;
  bool IsCompleteType(lldb::opaque_compiler_type_t type) override;
  bool IsDefined(lldb::opaque_compiler_type_t type) override;
  bool IsFloatingPointType(lldb::opaque_compiler_type_t type) override;
  bool IsFunctionType(lldb::opaque_compiler_type_t type) override;
  size_t
  GetNumberOfFunctionArguments(lldb::opaque_compiler_type_t type) override;
  CompilerType GetFunctionArgumentAtIndex(lldb::opaque_compiler_type_t type,
                                          const size_t index) override;
  bool IsFunctionPointerType(lldb::opaque_compiler_type_t type) override;
  bool IsMemberFunctionPointerType(lldb::opaque_compiler_type_t type) override;
  bool IsMemberDataPointerType(lldb::opaque_compiler_type_t type) override;
  bool IsBlockPointerType(lldb::opaque_compiler_type_t type,
                          CompilerType *function_pointer_type_ptr) override;
  bool IsIntegerType(lldb::opaque_compiler_type_t type,
                     bool &is_signed) override;
  bool IsScopedEnumerationType(lldb::opaque_compiler_type_t type) override;
  bool IsEnumerationType(lldb::opaque_compiler_type_t type,
                         bool &is_signed) override;
  bool IsPossibleDynamicType(lldb::opaque_compiler_type_t type,
                             CompilerType *target_type, bool check_cplusplus,
                             bool check_objc) override;
  bool IsPointerType(lldb::opaque_compiler_type_t type,
                     CompilerType *pointee_type) override;
  bool IsScalarType(lldb::opaque_compiler_type_t type) override;
  bool IsVoidType(lldb::opaque_compiler_type_t type) override;
  bool CanPassInRegisters(const CompilerType &type) override;
  bool SupportsLanguage(lldb::LanguageType language) override;

  // Type Completion
  bool GetCompleteType(lldb::opaque_compiler_type_t type) override;
  bool IsForcefullyCompleted(lldb::opaque_compiler_type_t type) override;

  /// Parse \p type's member functions from debug info if not done yet. Unlike
  /// fields and base classes they are only needed by the expression evaluator,
  /// so GetCompleteType doesn't parse them.
  void CompleteMemberFunctions(clike::Type *type);

  /// Complete an incomplete class-template instantiation so its modeled
  /// template arguments are available for building its display name (see the
  /// definition for details). A no-op for non-record or already-complete types.
  void CompleteTemplateInstantiationForName(clike::Type *type);

  // AST related queries
  uint32_t GetPointerByteSize() override;
  CompilerType GetPointerDiffType(bool is_signed) override;
  CompilerType GetSizeType() override;
  unsigned GetPtrAuthKey(lldb::opaque_compiler_type_t type) override;
  unsigned GetPtrAuthDiscriminator(lldb::opaque_compiler_type_t type) override;
  bool GetPtrAuthAddressDiversity(lldb::opaque_compiler_type_t type) override;
  bool HasPointerAuthQualifier(lldb::opaque_compiler_type_t type) override;

  // Accessors
  std::string GetTypeName(lldb::opaque_compiler_type_t type,
                          bool BaseOnly) override;
  std::string GetDisplayTypeName(lldb::opaque_compiler_type_t type) override;
  uint32_t GetTypeInfo(lldb::opaque_compiler_type_t type,
                       CompilerType *pointee_or_element_compiler_type) override;
  lldb::LanguageType
  GetMinimumLanguage(lldb::opaque_compiler_type_t type) override;
  lldb::TypeClass GetTypeClass(lldb::opaque_compiler_type_t type) override;

  // Creating related types
  CompilerType GetArrayElementType(lldb::opaque_compiler_type_t type,
                                   ExecutionContextScope *exe_scope) override;
  CompilerType GetArrayType(lldb::opaque_compiler_type_t type,
                            uint64_t size) override;
  CompilerType GetCanonicalType(lldb::opaque_compiler_type_t type) override;
  CompilerType
  GetEnumerationIntegerType(lldb::opaque_compiler_type_t type) override;
  void ForEachEnumerator(
      lldb::opaque_compiler_type_t type,
      std::function<bool(const CompilerType &integer_type, llvm::StringRef name,
                         const llvm::APSInt &value)> const &callback) override;
  int GetFunctionArgumentCount(lldb::opaque_compiler_type_t type) override;
  CompilerType GetFunctionArgumentTypeAtIndex(lldb::opaque_compiler_type_t type,
                                              size_t idx) override;
  CompilerType
  GetFunctionReturnType(lldb::opaque_compiler_type_t type) override;
  size_t GetNumMemberFunctions(lldb::opaque_compiler_type_t type) override;
  TypeMemberFunctionImpl
  GetMemberFunctionAtIndex(lldb::opaque_compiler_type_t type,
                           size_t idx) override;
  CompilerType GetPointeeType(lldb::opaque_compiler_type_t type) override;
  CompilerType GetPointerType(lldb::opaque_compiler_type_t type) override;
  CompilerType
  GetLValueReferenceType(lldb::opaque_compiler_type_t type) override;
  CompilerType
  GetRValueReferenceType(lldb::opaque_compiler_type_t type) override;
  CompilerType GetTypeForFormatters(lldb::opaque_compiler_type_t type) override;

  // Exploring the type
  const llvm::fltSemantics &GetFloatTypeSemantics(size_t byte_size,
                                                  lldb::Format format) override;
  llvm::Expected<uint64_t>
  GetBitSize(lldb::opaque_compiler_type_t type,
             ExecutionContextScope *exe_scope) override;
  std::optional<uint64_t>
  GetByteStride(lldb::opaque_compiler_type_t type) override;
  lldb::Encoding GetEncoding(lldb::opaque_compiler_type_t type) override;
  lldb::Format GetFormat(lldb::opaque_compiler_type_t type) override;
  llvm::Expected<uint32_t>
  GetNumChildren(lldb::opaque_compiler_type_t type,
                 bool omit_empty_base_classes,
                 const ExecutionContext *exe_ctx) override;
  lldb::BasicType
  GetBasicTypeEnumeration(lldb::opaque_compiler_type_t type) override;
  bool IsPromotableIntegerType(lldb::opaque_compiler_type_t type) override;
  CompilerType
  GetPromotedIntegerType(lldb::opaque_compiler_type_t type) override;
  uint32_t GetNumFields(lldb::opaque_compiler_type_t type) override;
  CompilerType GetFieldAtIndex(lldb::opaque_compiler_type_t type, size_t idx,
                               std::string &name, uint64_t *bit_offset_ptr,
                               uint32_t *bitfield_bit_size_ptr,
                               bool *is_bitfield_ptr) override;
  CompilerDecl GetStaticFieldWithName(lldb::opaque_compiler_type_t type,
                                      llvm::StringRef name) override;
  uint32_t GetNumDirectBaseClasses(lldb::opaque_compiler_type_t type) override;
  uint32_t GetNumVirtualBaseClasses(lldb::opaque_compiler_type_t type) override;
  CompilerType GetDirectBaseClassAtIndex(lldb::opaque_compiler_type_t type,
                                         size_t idx,
                                         uint32_t *bit_offset_ptr) override;
  CompilerType GetVirtualBaseClassAtIndex(lldb::opaque_compiler_type_t type,
                                          size_t idx,
                                          uint32_t *bit_offset_ptr) override;
  llvm::Expected<CompilerType>
  GetDereferencedType(lldb::opaque_compiler_type_t type,
                      ExecutionContext *exe_ctx, std::string &deref_name,
                      uint32_t &deref_byte_size, int32_t &deref_byte_offset,
                      ValueObject *valobj, uint64_t &language_flags) override;
  llvm::Expected<ChildTypeInfo>
  GetChildAtIndex(lldb::opaque_compiler_type_t type, ExecutionContext *exe_ctx,
                  size_t idx, bool transparent_pointers,
                  bool omit_empty_base_classes, bool ignore_array_bounds,
                  ValueObject *valobj) override;
  llvm::Expected<uint32_t>
  GetIndexOfChildWithName(lldb::opaque_compiler_type_t type,
                          llvm::StringRef name,
                          bool omit_empty_base_classes) override;
  size_t
  GetIndexOfChildMemberWithName(lldb::opaque_compiler_type_t type,
                                llvm::StringRef name,
                                bool omit_empty_base_classes,
                                std::vector<uint32_t> &child_indexes) override;

  // Dumping types
#ifndef NDEBUG
  LLVM_DUMP_METHOD void dump(lldb::opaque_compiler_type_t type) const override;
#endif

  bool DumpTypeValue(lldb::opaque_compiler_type_t type, Stream &s,
                     lldb::Format format, const DataExtractor &data,
                     lldb::offset_t data_offset, size_t data_byte_size,
                     uint32_t bitfield_bit_size, uint32_t bitfield_bit_offset,
                     ExecutionContextScope *exe_scope) override;
  void DumpTypeDescription(
      lldb::opaque_compiler_type_t type,
      lldb::DescriptionLevel level = lldb::eDescriptionLevelFull) override;
  void DumpTypeDescription(
      lldb::opaque_compiler_type_t type, Stream &s,
      lldb::DescriptionLevel level = lldb::eDescriptionLevelFull) override;
  void Dump(llvm::raw_ostream &output, llvm::StringRef filter,
            bool show_color) override;

  bool IsRuntimeGeneratedType(lldb::opaque_compiler_type_t type) override;

  bool IsPointerOrReferenceType(lldb::opaque_compiler_type_t type,
                                CompilerType *pointee_type) override;
  unsigned GetTypeQualifiers(lldb::opaque_compiler_type_t type) override;
  std::optional<size_t>
  GetTypeBitAlign(lldb::opaque_compiler_type_t type,
                  ExecutionContextScope *exe_scope) override;
  CompilerType GetBasicTypeFromAST(lldb::BasicType basic_type) override;
  CompilerType CreateGenericFunctionPrototype() override;
  CompilerType GetBuiltinTypeByName(llvm::StringRef name) override;
  CompilerType GetBuiltinTypeForEncodingAndBitSize(lldb::Encoding encoding,
                                                   size_t bit_size) override;
  bool IsBeingDefined(lldb::opaque_compiler_type_t type) override;
  bool IsConst(lldb::opaque_compiler_type_t type) override;
  uint32_t IsHomogeneousAggregate(lldb::opaque_compiler_type_t type,
                                  CompilerType *base_type_ptr) override;
  bool IsPolymorphicClass(lldb::opaque_compiler_type_t type) override;
  bool IsTypedefType(lldb::opaque_compiler_type_t type) override;
  CompilerType GetTypedefedType(lldb::opaque_compiler_type_t type) override;
  bool IsVectorType(lldb::opaque_compiler_type_t type,
                    CompilerType *element_type, uint64_t *size) override;
  CompilerType
  GetFullyUnqualifiedType(lldb::opaque_compiler_type_t type) override;
  CompilerType GetNonReferenceType(lldb::opaque_compiler_type_t type) override;
  bool IsReferenceType(lldb::opaque_compiler_type_t type,
                       CompilerType *pointee_type, bool *is_rvalue) override;

  // Template argument access (used by e.g. data formatters to recover a
  // container's element type).
  bool IsTemplateType(lldb::opaque_compiler_type_t type) override;
  size_t GetNumTemplateArguments(lldb::opaque_compiler_type_t type,
                                 bool expand_pack) override;
  lldb::TemplateArgumentKind
  GetTemplateArgumentKind(lldb::opaque_compiler_type_t type, size_t idx,
                          bool expand_pack) override;
  CompilerType GetTypeTemplateArgument(lldb::opaque_compiler_type_t type,
                                       size_t idx, bool expand_pack) override;
  std::optional<CompilerType::IntegralTemplateArgument>
  GetIntegralTemplateArgument(lldb::opaque_compiler_type_t type, size_t idx,
                              bool expand_pack) override;
  CompilerType GetDirectNestedTypeWithName(lldb::opaque_compiler_type_t type,
                                           llvm::StringRef name) override;

  /// Get-or-create in this scratch context an ObjCInterfaceType for
  /// \p class_name with ivars populated from the ObjC runtime. Public for
  /// ClikeExpressionDeclMap::LookupType, which must also resolve ObjC classes
  /// without any debug info.
  CompilerType CreateRuntimeObjCInterface(ConstString class_name,
                                          Process &process,
                                          ObjCLanguageRuntime &runtime);

private:
  friend class clike::Builder;
  friend class ::DWARFASTParserClike;

  /// The CompilerDecl wrapping \p payload, created on first use.
  CompilerDecl GetCompilerDecl(clike::Decl::Payload payload);

  /// The context of \p ctx for a TypeQuery, outermost scope first. Assumes the
  /// lock is held.
  static std::vector<CompilerContext>
  GetCompilerContextOf(const clike::DeclarationContext *ctx);

  /// Acquire the locks (see GetLockOrder) without an associated Type* yet, for
  /// methods that allocate/complete a *new* node rather than starting from an
  /// existing opaque_compiler_type_t (e.g. GetPointerDiffType,
  /// GetBasicTypeFromAST, CreateGenericFunctionPrototype).
  [[nodiscard]] LockSet LockForWrite() {
    return LockSet(GetLockOrder(), /*exclusive=*/true);
  }
  [[nodiscard]] LockSet LockForRead() const {
    return LockSet(GetLockOrder(), /*exclusive=*/false);
  }

  /// GetCompleteType, assuming the write lock is already held.
  /// DWARFASTParserClike calls this directly to complete base classes, which
  /// always happens nested inside an outer completion.
  clike::Type *CompleteTypeAssumingWriteLocked(clike::Type *type);

  /// The instance whose Context created \p type, or null. Anything that goes
  /// back to the debug info for a type (completion, member functions) must ask
  /// its owner, as the DIE lives in the owner's symbol file.
  static TypeSystemClike *GetOwningTypeSystem(const clike::Type &type);

  /// Completes \p type and every record it contains by value (as a base class,
  /// field or array element), as the alignment of a record depends on the
  /// alignment of these members. Assumes the write lock is held.
  void CompleteForAlignmentAssumingWriteLocked(clike::Type *type);

  /// GetBasicTypeFromAST, assuming the write lock is already held. Used by
  /// DWARFASTParserClike::ParseTypedef when nested inside a completion, as the
  /// id/Class/SEL case allocates and can't go through the locking entry point.
  CompilerType
  GetBasicTypeFromASTAssumingWriteLocked(lldb::BasicType basic_type);

  /// CompleteMemberFunctions, assuming the write lock is already held (see
  /// CompleteTypeAssumingWriteLocked). Called by the public
  /// CompleteMemberFunctions and by every query method that lazily parses
  /// member functions before reading them.
  void CompleteMemberFunctionsAssumingWriteLocked(clike::Type *type);

  /// CompleteTemplateInstantiationForName, assuming the write lock is already
  /// held. Used for this method's own self-recursion and by GetTypeName/
  /// GetDisplayTypeName, which already hold the lock themselves.
  void CompleteTemplateInstantiationForNameAssumingWriteLocked(clike::Type *t);

  /// GetTypeName, assuming the write lock is already held. Used by
  /// DumpTypeDescription, which needs a type's name for several of its own
  /// Type* nodes while already holding the lock for the whole dump.
  std::string GetTypeNameAssumingWriteLocked(clike::Type *t, bool BaseOnly);

  /// GetDisplayTypeName, assuming the write lock is already held. Used by
  /// GetChildAtIndexImpl to name an incomplete pointee in an
  /// error message while already holding the lock.
  std::string GetDisplayTypeNameAssumingWriteLocked(clike::Type *t);

  /// Helper for DumpTypeDescription; assumes the write lock is already held.
  void AppendMemberDeclAssumingWriteLocked(Stream &s, clike::Type *field_type,
                                           llvm::StringRef name);

  bool IsArrayTypeImpl(const clike::Type *type, CompilerType *element_type,
                       uint64_t *size, bool *is_incomplete);

  bool IsIntegerTypeImpl(const clike::Type *type, bool &is_signed);

  bool IsPromotableIntegerTypeImpl(const clike::Type *type);

  llvm::Expected<uint32_t> GetNumChildrenImpl(clike::Type *type,
                                              bool omit_empty_base_classes,
                                              const ExecutionContext *exe_ctx);

  llvm::Expected<ChildTypeInfo>
  GetChildAtIndexImpl(clike::Type *type, ExecutionContext *exe_ctx, size_t idx,
                      bool transparent_pointers, bool omit_empty_base_classes,
                      bool ignore_array_bounds, ValueObject *valobj);
  llvm::Expected<ChildTypeInfo>
  GetPointerChild(clike::Type *t, ExecutionContext *exe_ctx, size_t idx,
                  bool transparent_pointers, bool omit_empty_base_classes,
                  bool ignore_array_bounds, ValueObject *valobj);
  llvm::Expected<ChildTypeInfo>
  GetReferenceChild(clike::Type *t, ExecutionContext *exe_ctx, size_t idx,
                    bool transparent_pointers, bool omit_empty_base_classes,
                    bool ignore_array_bounds, ValueObject *valobj);
  ChildTypeInfo GetBaseClassChild(clike::Type *t, const clike::BaseClass &base,
                                  ValueObject *valobj);
  ChildTypeInfo GetFieldChild(clike::Type *t, const clike::Field &field,
                              ExecutionContext *exe_ctx);
  std::optional<uint64_t>
  GetObjCIvarByteOffsetFromLayout(clike::Type *t, const clike::Field &field);

  llvm::Expected<uint32_t>
  GetIndexOfChildWithNameImpl(clike::Type *type, llvm::StringRef name,
                              bool omit_empty_base_classes);

  // Recursive worker for GetIndexOfChildMemberWithName. `descend_anon_fields`
  // is only true for the record the lookup starts from: like in C++ name
  // lookup, members of an anonymous struct/union field are found in the
  // enclosing record but not through a derived class.
  size_t GetIndexOfChildMemberWithNameImpl(
      clike::Type *type, llvm::StringRef name, bool omit_empty_base_classes,
      bool descend_anon_fields, std::vector<uint32_t> &child_indexes);

  /// If \p type is a pointer to an Objective-C interface, return the
  /// (completed) interface type; otherwise the desugared \p type. ObjC objects
  /// are always referenced by pointer, so base-class queries on `Foo *` are
  /// answered by the interface `Foo`.
  clike::Type *GetObjCBaseClassBearingType(clike::Type *type);

  /// Recursive worker for GetFullyUnqualifiedType: strip top-level
  /// cv-qualifiers and recurse through pointer/reference/array pointees so the
  /// whole type is cv-unqualified (see the definition for details).
  clike::Type *GetFullyUnqualifiedTypeImpl(clike::Type *type);

  /// For an ObjC interface whose ivars aren't in the debug info, build them
  /// from the ObjC runtime in the target's scratch TypeSystemClike, leaving the
  /// shared module type \p t untouched. Returns the scratch type, or an empty
  /// CompilerType when no redirection applies.
  CompilerType GetRuntimeCompletedObjCType(clike::Type *t,
                                           const ExecutionContext *exe_ctx);
  std::string m_display_name;
  llvm::Triple m_triple;
  clike::Context m_context;

  /// ObjC interfaces whose ivars were built from the runtime, keyed by class
  /// name. Only populated on a scratch context (see
  /// CreateRuntimeObjCInterface), so process-specific runtime layout never
  /// leaks into a shared module type.
  llvm::StringMap<clike::Type *> m_runtime_objc_types;

  /// The most recent live process seen through an ExecutionContext. Fallback
  /// ObjC runtime source for queries without an exe_ctx, e.g.
  /// GetIndexOfChildMemberWithName finding a hidden ivar for
  /// SBFrame::GetValueForVariablePath. An explicit exe_ctx always wins.
  lldb::ProcessWP m_last_seen_process_wp;

  /// Protects m_context (and thus every Type it owns) plus m_runtime_objc_types
  /// and m_last_seen_process_wp above. See the locking note above
  /// GetTypeForWrite/GetTypeForRead.
  mutable llvm::sys::RWMutex m_mutex;
  /// LockSet acquires and releases m_mutex.
  friend class clike::LockSet;

protected:
  /// Append the instances a query rooted here may reach, in any order. Called
  /// with m_lock_order_mutex held and must not take any TypeSystemClike lock.
  /// The base adds `this` and the type systems of the Clang modules its symbol
  /// file imports, which the DWARF lists without parsing any type.
  virtual void
  AppendLockOrder(llvm::SmallVectorImpl<TypeSystemClike *> &out) const;

  /// Whether the cached lock order is stale for a reason the global epoch (see
  /// BumpLockOrderEpoch) doesn't capture. Called on every GetLockOrder with
  /// m_lock_order_mutex held, so it must be cheap.
  virtual bool IsLockOrderStale() const { return false; }

  /// Invalidate every instance's cached lock order (recomputing it per query
  /// is too expensive). Called when an input to some instance's set may change:
  /// a scratch instance (un)registers or sees its image list change, or an
  /// instance computes its first lock order or is destroyed.
  static void BumpLockOrderEpoch();

  /// Append every TypeSystemClike \p module already has to \p out. Shared by
  /// the base AppendLockOrder (for imported Clang modules) and the scratch
  /// override (for the target's images).
  static void
  AppendClikeTypeSystemsOf(Module &module,
                           llvm::SmallVectorImpl<TypeSystemClike *> &out);

  /// Like AppendClikeTypeSystemsOf, but creates \p module's TypeSystemClike if
  /// missing. Used for imported Clang modules, whose type system is otherwise
  /// only created by the first query reaching into them, i.e. it would be
  /// missing from the set exactly when it is first needed.
  static void AppendOrCreateClikeTypeSystemOf(
      Module &module, llvm::SmallVectorImpl<TypeSystemClike *> &out);

  /// Append the type systems of the Clang modules \p ts imports, as found by
  /// its last AppendLockOrder. Used by the scratch AppendLockOrder, so it must
  /// not go through GetLockOrder: taking another m_lock_order_mutex there would
  /// invert the order in which module instances take the scratch's.
  static void
  AppendImportedTypeSystemsOf(const TypeSystemClike &ts,
                              llvm::SmallVectorImpl<TypeSystemClike *> &out);

  /// Every live scratch instance, so a module instance can find the scratches
  /// that may reach it before locking. A Module belongs to any number of
  /// Targets and can't find them itself, so scratches register on creation.
  static void RegisterScratchInstance(TypeSystemClike *scratch);
  static void UnregisterScratchInstance(TypeSystemClike *scratch);
  static llvm::SmallVector<TypeSystemClike *, 2> GetScratchInstances();

private:
  /// GetLockOrder's cache, valid while the global lock-order epoch still
  /// equals m_lock_order_epoch, the symbol file is still
  /// m_lock_order_sym_file and !IsLockOrderStale().
  mutable llvm::SmallVector<TypeSystemClike *, 4> m_lock_order;
  mutable bool m_lock_order_valid = false;
  mutable uint64_t m_lock_order_epoch = 0;
  mutable SymbolFile *m_lock_order_sym_file = nullptr;

  /// Guards m_lock_order only. Separate from m_mutex, and never held while any
  /// m_mutex is: the lock order has to be readable before the locks it
  /// describes are taken.
  mutable std::mutex m_lock_order_mutex;

  /// See AppendImportedTypeSystemsOf. Guarded by m_imported_mutex, a leaf lock:
  /// nothing else is ever acquired while holding it.
  mutable llvm::SmallVector<TypeSystemClike *, 4> m_imported_type_systems;
  mutable std::mutex m_imported_mutex;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_TYPESYSTEMCLIKE_H
