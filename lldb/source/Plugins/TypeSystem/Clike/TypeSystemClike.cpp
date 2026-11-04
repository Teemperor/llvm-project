//===-- TypeSystemClike.cpp -----------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "TypeSystemClike.h"
#include "TypeName.h"

#include "lldb/Core/DumpDataExtractor.h"
#include "lldb/Core/PluginManager.h"
#include "lldb/Host/StreamFile.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Target/Language.h"
#include "lldb/Utility/DataExtractor.h"
#include "lldb/Utility/Stream.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/Support/MathExtras.h"

#include <optional>

using namespace lldb_private;

using clike::Desugar;

LLDB_PLUGIN_DEFINE(TypeSystemClike)

char TypeSystemClike::ID;

TypeSystemClike::TypeSystemClike(llvm::StringRef name, clike::LanguageOpts opts)
    : m_display_name(name.str()), m_triple(opts.GetTriple()),
      m_context(std::move(opts)) {}

TypeSystemClike::~TypeSystemClike() {
  // The parsers refer to the members of this type system.
  ClearSymbolFileParsers();
}

void TypeSystemClike::AppendLockOrder(
    llvm::SmallVectorImpl<TypeSystemClike *> &out) const {
  out.push_back(const_cast<TypeSystemClike *>(this));
}

llvm::SmallVector<TypeSystemClike *, 4> TypeSystemClike::GetLockOrder() const {
  std::lock_guard<std::mutex> guard(m_lock_order_mutex);
  if (m_lock_order_valid && !HasDynamicLockOrder())
    return m_lock_order;

  m_lock_order.clear();
  AppendLockOrder(m_lock_order);
  // Sort by address and dedup: this is the global order LockSet relies on, and
  // AppendLockOrder is free to report an instance more than once (several
  // compile units importing the same module, say).
  llvm::sort(m_lock_order);
  m_lock_order.erase(llvm::unique(m_lock_order), m_lock_order.end());
  assert(llvm::is_contained(m_lock_order, this) &&
         "an instance must always lock itself");
  m_lock_order_valid = true;
  return m_lock_order;
}

CompilerType TypeSystemClike::GetCompilerType(clike::Type *type) {
  return CompilerType(weak_from_this(), type);
}

llvm::Expected<lldb::TypeSystemSP>
TypeSystemClike::Create(llvm::StringRef name, llvm::Triple triple) {
  llvm::Expected<clike::LanguageOpts> opts =
      clike::LanguageOpts::Create(std::move(triple));
  if (!opts)
    return opts.takeError();
  return std::make_shared<TypeSystemClike>(name, std::move(*opts));
}

lldb::TypeSystemSP TypeSystemClike::CreateInstance(lldb::LanguageType language,
                                                   Module *module,
                                                   Target *target) {
  return lldb::TypeSystemSP();
}

LanguageSet TypeSystemClike::GetSupportedLanguagesForTypes() {
  return LanguageSet();
}

LanguageSet TypeSystemClike::GetSupportedLanguagesForExpressions() {
  return LanguageSet();
}

void TypeSystemClike::Initialize() {
  PluginManager::RegisterPlugin(GetPluginNameStatic(),
                                "C/C++/Objective-C++ TypeSystem plug-in",
                                CreateInstance, GetSupportedLanguagesForTypes(),
                                GetSupportedLanguagesForExpressions());
}

void TypeSystemClike::Terminate() {
  PluginManager::UnregisterPlugin(CreateInstance);
}

std::string TypeSystemClike::DeclGetName(void *opaque_decl) { return {}; }

CompilerType TypeSystemClike::GetTypeForDecl(void *opaque_decl) {
  return CompilerType();
}

std::string TypeSystemClike::DeclContextGetName(void *opaque_decl_ctx) {
  return {};
}

std::string
TypeSystemClike::DeclContextGetScopeQualifiedName(void *opaque_decl_ctx) {
  return {};
}

bool TypeSystemClike::DeclContextIsClassMethod(void *opaque_decl_ctx) {
  return false;
}

bool TypeSystemClike::DeclContextIsContainedInLookup(
    void *opaque_decl_ctx, void *other_opaque_decl_ctx) {
  return false;
}

lldb::LanguageType
TypeSystemClike::DeclContextGetLanguage(void *opaque_decl_ctx) {
  return lldb::eLanguageTypeUnknown;
}

#ifndef NDEBUG
bool TypeSystemClike::Verify(lldb::opaque_compiler_type_t type) { return true; }
#endif

bool TypeSystemClike::IsArrayType(lldb::opaque_compiler_type_t type,
                                  CompilerType *element_type, uint64_t *size,
                                  bool *is_incomplete) {
  return false;
}

bool TypeSystemClike::IsAggregateType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && t->IsAggregate();
}

bool TypeSystemClike::IsCharType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  // Strip typedef/cv sugar so `const char` (e.g. the pointee of `const char *`)
  // is recognized.
  return Desugar(t.get())->IsChar();
}

bool TypeSystemClike::IsCompleteType(lldb::opaque_compiler_type_t type) {
  return GetCompleteType(type);
}

bool TypeSystemClike::IsDefined(lldb::opaque_compiler_type_t type) {
  return false;
}

bool TypeSystemClike::IsFloatingPointType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && t->GetEncoding() == lldb::eEncodingIEEE754;
}

bool TypeSystemClike::IsFunctionType(lldb::opaque_compiler_type_t type) {
  return false;
}

size_t TypeSystemClike::GetNumberOfFunctionArguments(
    lldb::opaque_compiler_type_t type) {
  return 0;
}

CompilerType
TypeSystemClike::GetFunctionArgumentAtIndex(lldb::opaque_compiler_type_t type,
                                            const size_t index) {
  return CompilerType();
}

bool TypeSystemClike::IsFunctionPointerType(lldb::opaque_compiler_type_t type) {
  return false;
}

bool TypeSystemClike::IsMemberFunctionPointerType(
    lldb::opaque_compiler_type_t type) {
  return false;
}

bool TypeSystemClike::IsMemberDataPointerType(
    lldb::opaque_compiler_type_t type) {
  return false;
}

bool TypeSystemClike::IsBlockPointerType(
    lldb::opaque_compiler_type_t type,
    CompilerType *function_pointer_type_ptr) {
  return false;
}

bool TypeSystemClike::IsIntegerType(lldb::opaque_compiler_type_t type,
                                    bool &is_signed) {
  is_signed = false;
  SharedLockedType tt = GetTypeForRead(type);
  return tt && IsIntegerTypeImpl(tt.get(), is_signed);
}

bool TypeSystemClike::IsIntegerTypeImpl(const clike::Type *t, bool &is_signed) {
  // Only builtin integer types (and enumerations, matching TypeSystemClike's
  // existing treatment) are integers; see clike::Type::IsInteger.
  t = Desugar(t);
  if (!t->IsInteger()) {
    is_signed = false;
    return false;
  }
  is_signed = t->GetEncoding() == lldb::eEncodingSint;
  return true;
}

bool TypeSystemClike::IsScopedEnumerationType(
    lldb::opaque_compiler_type_t type) {
  return false;
}

bool TypeSystemClike::IsPossibleDynamicType(lldb::opaque_compiler_type_t type,
                                            CompilerType *target_type,
                                            bool check_cplusplus,
                                            bool check_objc) {
  return false;
}

bool TypeSystemClike::IsPointerType(lldb::opaque_compiler_type_t type,
                                    CompilerType *pointee_type) {
  return false;
}

bool TypeSystemClike::IsScalarType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && (t->GetTypeInfo() & lldb::eTypeIsScalar);
}

bool TypeSystemClike::IsVoidType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  return clike::IsVoid(t.get());
}

bool TypeSystemClike::CanPassInRegisters(const CompilerType &type) {
  return false;
}

bool TypeSystemClike::SupportsLanguage(lldb::LanguageType language) {
  return Language::LanguageIsCFamily(language);
}

bool TypeSystemClike::GetCompleteType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && Desugar(t.get())->IsComplete();
}

uint32_t TypeSystemClike::GetPointerByteSize() {
  return m_context.GetLanguageOpts().GetBuiltinSizes().pointer_size;
}

CompilerType TypeSystemClike::GetPointerDiffType(bool is_signed) {
  // The result of pointer subtraction. Clang spells this builtin `__ptrdiff_t`
  // (and its unsigned counterpart), sized as a pointer. Model it as a bespoke
  // builtin of pointer width so value objects created from it show that name.
  const uint64_t byte_size =
      m_context.GetLanguageOpts().GetBuiltinSizes().pointer_size;
  auto write_lock = LockForWrite();
  if (is_signed)
    return GetCompilerType(m_context.GetBuiltinType(
        "__ptrdiff_t", byte_size, lldb::eEncodingSint, lldb::eFormatDecimal));
  return GetCompilerType(
      m_context.GetBuiltinType("__ptrdiff_t unsigned", byte_size,
                               lldb::eEncodingUint, lldb::eFormatUnsigned));
}

CompilerType TypeSystemClike::GetSizeType() {
  // Like Clang, use a pointer-sized builtin named `__size_t` (see
  // GetPointerDiffType) instead of the canonical unsigned type of that width,
  // so values report the expected type name.
  auto write_lock = LockForWrite();
  return GetCompilerType(m_context.GetBuiltinType(
      "__size_t", m_context.GetLanguageOpts().GetBuiltinSizes().pointer_size,
      lldb::eEncodingUint, lldb::eFormatUnsigned));
}

unsigned TypeSystemClike::GetPtrAuthKey(lldb::opaque_compiler_type_t type) {
  return 0;
}

unsigned
TypeSystemClike::GetPtrAuthDiscriminator(lldb::opaque_compiler_type_t type) {
  return 0;
}

bool TypeSystemClike::GetPtrAuthAddressDiversity(
    lldb::opaque_compiler_type_t type) {
  return false;
}

std::string TypeSystemClike::GetTypeName(lldb::opaque_compiler_type_t type,
                                         bool BaseOnly) {
  LockedType t = GetTypeForWrite(type);
  return GetTypeNameAssumingWriteLocked(t.get(), BaseOnly);
}

std::string TypeSystemClike::GetTypeNameAssumingWriteLocked(clike::Type *t,
                                                            bool BaseOnly) {
  if (!t)
    return {};
  return clike::BuildCanonicalName(t, BaseOnly);
}

std::string
TypeSystemClike::GetDisplayTypeName(lldb::opaque_compiler_type_t type) {
  LockedType t = GetTypeForWrite(type);
  return GetDisplayTypeNameAssumingWriteLocked(t.get());
}

std::string
TypeSystemClike::GetDisplayTypeNameAssumingWriteLocked(clike::Type *t) {
  if (!t)
    return {};
  return clike::BuildDisplayName(t);
}

uint32_t
TypeSystemClike::GetTypeInfo(lldb::opaque_compiler_type_t type,
                             CompilerType *pointee_or_element_compiler_type) {
  if (pointee_or_element_compiler_type)
    pointee_or_element_compiler_type->Clear();
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return 0;
  const clike::Type *t = tt.get();
  return t->GetTypeInfo();
}

lldb::LanguageType
TypeSystemClike::GetMinimumLanguage(lldb::opaque_compiler_type_t type) {
  // Records report C++ so they get the C++ formatter category (e.g. the libc++
  // container formatters). See clike::Type::GetMinimumLanguage for the rest.
  if (SharedLockedType t = GetTypeForRead(type))
    return Desugar(t.get())->GetMinimumLanguage();
  return lldb::eLanguageTypeC_plus_plus;
}

lldb::TypeClass
TypeSystemClike::GetTypeClass(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t ? t->GetTypeClass() : lldb::eTypeClassInvalid;
}

CompilerType
TypeSystemClike::GetArrayElementType(lldb::opaque_compiler_type_t type,
                                     ExecutionContextScope *exe_scope) {
  return CompilerType();
}

CompilerType
TypeSystemClike::GetCanonicalType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return CompilerType();
  // The canonical type is the type with all typedef/cv sugar stripped.
  return GetCompilerType(Desugar(t.get()));
}

CompilerType
TypeSystemClike::GetEnumerationIntegerType(lldb::opaque_compiler_type_t type) {
  return CompilerType();
}

int TypeSystemClike::GetFunctionArgumentCount(
    lldb::opaque_compiler_type_t type) {
  return 0;
}

CompilerType TypeSystemClike::GetFunctionArgumentTypeAtIndex(
    lldb::opaque_compiler_type_t type, size_t idx) {
  return CompilerType();
}

CompilerType
TypeSystemClike::GetFunctionReturnType(lldb::opaque_compiler_type_t type) {
  return CompilerType();
}

size_t
TypeSystemClike::GetNumMemberFunctions(lldb::opaque_compiler_type_t type) {
  return 0;
}

TypeMemberFunctionImpl
TypeSystemClike::GetMemberFunctionAtIndex(lldb::opaque_compiler_type_t type,
                                          size_t idx) {
  return TypeMemberFunctionImpl();
}

CompilerType
TypeSystemClike::GetPointeeType(lldb::opaque_compiler_type_t type) {
  return CompilerType();
}

CompilerType
TypeSystemClike::GetPointerType(lldb::opaque_compiler_type_t type) {
  return CompilerType();
}

CompilerType
TypeSystemClike::GetTypeForFormatters(lldb::opaque_compiler_type_t type) {
  // May allocate a fresh Pointer/ArrayType below, so this needs the write
  // lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return CompilerType();
  // Formatters match on type names and should be cv-agnostic, so strip
  // top-level cv-qualifiers and those of a pointee (so `const char *` matches
  // a `char *` summary). Typedefs are kept as formatters care about them.
  clike::Type *t = tt->StripCVQualifiers();

  return GetCompilerType(t);
}

const llvm::fltSemantics &
TypeSystemClike::GetFloatTypeSemantics(size_t byte_size, lldb::Format format) {
  return m_context.GetLanguageOpts().GetFloatTypeSemantics(byte_size, format);
}

llvm::Expected<uint64_t>
TypeSystemClike::GetBitSize(lldb::opaque_compiler_type_t type,
                            ExecutionContextScope *exe_scope) {
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return llvm::createStringError("invalid type");
  const clike::Type *t = Desugar(tt.get());
  if (std::optional<uint64_t> byte_size = t->GetByteSize())
    return *byte_size * 8;
  return llvm::createStringError("TypeSystemClike::GetBitSize: unknown size");
}

lldb::Encoding TypeSystemClike::GetEncoding(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t ? t->GetEncoding() : lldb::eEncodingInvalid;
}

lldb::Format TypeSystemClike::GetFormat(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t ? t->GetFormat() : lldb::eFormatDefault;
}

llvm::Expected<uint32_t>
TypeSystemClike::GetNumChildren(lldb::opaque_compiler_type_t type,
                                bool omit_empty_base_classes,
                                const ExecutionContext *exe_ctx) {
  return 0;
}

lldb::BasicType
TypeSystemClike::GetBasicTypeEnumeration(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return lldb::eBasicTypeInvalid;
  return Desugar(t.get())->GetBasicTypeEnumeration();
}

bool TypeSystemClike::IsPromotableIntegerType(
    lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && IsPromotableIntegerTypeImpl(t.get());
}

bool TypeSystemClike::IsPromotableIntegerTypeImpl(const clike::Type *t) {
  // Follows C++ [conv.prom]: integer types with a conversion rank less than
  // int, plus bool/character/unscoped-enum types, promote to int/unsigned int.
  return Desugar(t)->IsPromotableInteger();
}

CompilerType
TypeSystemClike::GetPromotedIntegerType(lldb::opaque_compiler_type_t type) {
  // May allocate a fresh builtin type via GetBasicTypeFromAST below, so this
  // needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt || !IsPromotableIntegerTypeImpl(tt.get()))
    return CompilerType();

  CompilerType int_type =
      GetBasicTypeFromASTAssumingWriteLocked(lldb::eBasicTypeInt);
  std::optional<uint64_t> int_size =
      GetClikeType(int_type.GetOpaqueQualType())->GetByteSize();

  // The result of integer promotion is `int` if int can represent all values
  // of the source type, otherwise `unsigned int`. Compare byte sizes and
  // signedness against int.
  std::optional<uint64_t> src_size = tt.get()->GetByteSize();

  bool is_signed = false;
  bool src_is_integer = IsIntegerTypeImpl(tt.get(), is_signed);

  if (src_size && int_size && *src_size >= *int_size && src_is_integer &&
      !is_signed) {
    // An unsigned source that is at least as wide as int cannot be represented
    // by int; promote to unsigned int instead.
    return GetBasicTypeFromASTAssumingWriteLocked(lldb::eBasicTypeUnsignedInt);
  }
  return int_type;
}

uint32_t TypeSystemClike::GetNumFields(lldb::opaque_compiler_type_t type) {
  return 0;
}

CompilerType TypeSystemClike::GetFieldAtIndex(lldb::opaque_compiler_type_t type,
                                              size_t idx, std::string &name,
                                              uint64_t *bit_offset_ptr,
                                              uint32_t *bitfield_bit_size_ptr,
                                              bool *is_bitfield_ptr) {
  return CompilerType();
}

uint32_t
TypeSystemClike::GetNumDirectBaseClasses(lldb::opaque_compiler_type_t type) {
  return 0;
}

uint32_t
TypeSystemClike::GetNumVirtualBaseClasses(lldb::opaque_compiler_type_t type) {
  return 0;
}

CompilerType TypeSystemClike::GetDirectBaseClassAtIndex(
    lldb::opaque_compiler_type_t type, size_t idx, uint32_t *bit_offset_ptr) {
  return CompilerType();
}

CompilerType TypeSystemClike::GetVirtualBaseClassAtIndex(
    lldb::opaque_compiler_type_t type, size_t idx, uint32_t *bit_offset_ptr) {
  return CompilerType();
}

llvm::Expected<CompilerType> TypeSystemClike::GetDereferencedType(
    lldb::opaque_compiler_type_t type, ExecutionContext *exe_ctx,
    std::string &deref_name, uint32_t &deref_byte_size,
    int32_t &deref_byte_offset, ValueObject *valobj, uint64_t &language_flags) {
  return CompilerType();
}

llvm::Expected<ChildTypeInfo> TypeSystemClike::GetChildAtIndex(
    lldb::opaque_compiler_type_t type, ExecutionContext *exe_ctx, size_t idx,
    bool transparent_pointers, bool omit_empty_base_classes,
    bool ignore_array_bounds, ValueObject *valobj) {
  return ChildTypeInfo();
}

llvm::Expected<uint32_t>
TypeSystemClike::GetIndexOfChildWithName(lldb::opaque_compiler_type_t type,
                                         llvm::StringRef name,
                                         bool omit_empty_base_classes) {
  return 0;
}

size_t TypeSystemClike::GetIndexOfChildMemberWithName(
    lldb::opaque_compiler_type_t type, llvm::StringRef name,
    bool omit_empty_base_classes, std::vector<uint32_t> &child_indexes) {
  return 0;
}

#ifndef NDEBUG
LLVM_DUMP_METHOD void
TypeSystemClike::dump(lldb::opaque_compiler_type_t type) const {}
#endif

bool TypeSystemClike::DumpTypeValue(
    lldb::opaque_compiler_type_t type, Stream &s, lldb::Format format,
    const DataExtractor &data, lldb::offset_t data_offset,
    size_t data_byte_size, uint32_t bitfield_bit_size,
    uint32_t bitfield_bit_offset, ExecutionContextScope *exe_scope) {
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return false;
  const clike::Type *t = Desugar(tt.get());
  // Aggregates don't have a scalar value to print; their children are dumped
  // individually.
  if (t->IsAggregate())
    return false;
  if (format == lldb::eFormatDefault)
    format = t->GetFormat();
  // Char, bytes and unicode formats print a sequence of items, so split the
  // value into items like TypeSystemClang. Otherwise e.g. a `__uint128_t`
  // with a char format would be rejected as too wide.
  uint32_t item_count = 1;
  switch (format) {
  case lldb::eFormatChar:
  case lldb::eFormatCharPrintable:
  case lldb::eFormatCharArray:
  case lldb::eFormatBytes:
  case lldb::eFormatUnicode8:
  case lldb::eFormatBytesWithASCII:
    item_count = data_byte_size;
    data_byte_size = 1;
    break;
  case lldb::eFormatUnicode16:
    item_count = data_byte_size / 2;
    data_byte_size = 2;
    break;
  case lldb::eFormatUnicode32:
    item_count = data_byte_size / 4;
    data_byte_size = 4;
    break;
  default:
    break;
  }
  return DumpDataExtractor(data, &s, data_offset, format, data_byte_size,
                           item_count, UINT32_MAX, LLDB_INVALID_ADDRESS,
                           bitfield_bit_size, bitfield_bit_offset, exe_scope);
}

void TypeSystemClike::DumpTypeDescription(lldb::opaque_compiler_type_t type,
                                          lldb::DescriptionLevel level) {
  StreamFile s(stdout, false);
  DumpTypeDescription(type, s, level);
}

void TypeSystemClike::DumpTypeDescription(lldb::opaque_compiler_type_t type,
                                          Stream &s,
                                          lldb::DescriptionLevel level) {
  // Lazily completes the type below, so this needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return;
  // A typedef is checked before desugaring (unlike the record/enum branches
  // below, which want the canonical type): clang's equivalent dump
  // only special-cases a type that IS itself a TypedefType, printing
  // "typedef <name>" and leaving the underlying type alone, matching
  // TypeSystemClang::DumpTypeDescription's `case clang::Type::Typedef`.
  if (tt->GetTypedefedType()) {
    s.PutCString("typedef ");
    s.PutCString(GetTypeNameAssumingWriteLocked(tt.get(), /*BaseOnly=*/true));
    return;
  }
  clike::Type *t = Desugar(tt.get());

  // Anything else: just print its name.
  std::string name = GetTypeNameAssumingWriteLocked(t, /*BaseOnly=*/false);
  if (!name.empty())
    s.PutCString(name);
}

void TypeSystemClike::Dump(llvm::raw_ostream &output, llvm::StringRef filter,
                           bool show_color) {}

bool TypeSystemClike::IsRuntimeGeneratedType(
    lldb::opaque_compiler_type_t type) {
  return false;
}

bool TypeSystemClike::IsPointerOrReferenceType(
    lldb::opaque_compiler_type_t type, CompilerType *pointee_type) {
  return false;
}

unsigned TypeSystemClike::GetTypeQualifiers(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return 0;
  return t->GetCVRQualifiers();
}

std::optional<uint64_t>
TypeSystemClike::GetByteStride(lldb::opaque_compiler_type_t type) {
  // In C/C++/Objective-C, the size already includes any tail padding, so the
  // stride is the same as the size.
  llvm::Expected<uint64_t> bit_size = GetBitSize(type, nullptr);
  if (!bit_size) {
    llvm::consumeError(bit_size.takeError());
    return std::nullopt;
  }
  return llvm::divideCeil(*bit_size, 8);
}

std::optional<size_t>
TypeSystemClike::GetTypeBitAlign(lldb::opaque_compiler_type_t type,
                                 ExecutionContextScope *exe_scope) {
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return std::nullopt;
  const clike::Type *t = Desugar(tt.get());
  return t ? t->GetAlignmentInBits() : std::nullopt;
}

CompilerType TypeSystemClike::GetBuiltinTypeByName(llvm::StringRef name) {
  // The `_BitInt`/`unsigned _BitInt` branch below allocates a bespoke tracked
  // type, so this needs the write lock.
  auto write_lock = LockForWrite();
  llvm::StringRef name_ref = name;

  // `_BitInt(N)` / `unsigned _BitInt(N)` are synthesized on demand (they never
  // appear as an enumerated builtin spelling). Mirror TypeSystemClang: parse
  // the bit width and lay the type out with the target's ABI size.
  bool bitint_unsigned = name_ref.consume_front("unsigned _BitInt(");
  if (bitint_unsigned || name_ref.consume_front("_BitInt(")) {
    uint64_t bits;
    if (name_ref.consumeInteger(/*Radix=*/10, bits))
      return CompilerType();
    if (name_ref != ")")
      return CompilerType();
    std::optional<uint64_t> byte_size =
        m_context.GetLanguageOpts().GetBitIntByteSize(bits);
    if (!byte_size)
      return CompilerType();
    return GetCompilerType(m_context.GetBuiltinType(
        name, *byte_size,
        bitint_unsigned ? lldb::eEncodingUint : lldb::eEncodingSint,
        bitint_unsigned ? lldb::eFormatUnsigned : lldb::eFormatDecimal));
  }

  // `__int128_t` / `__uint128_t` are aliases for the 128-bit integer builtins
  // (whose canonical spellings are `__int128` / `unsigned __int128`). They are
  // not themselves builtin spellings, so map them explicitly.
  if (name_ref == "__int128_t")
    return GetCompilerType(
        m_context.GetBuiltinType(clike::BuiltinKind::Int128));
  if (name_ref == "__uint128_t")
    return GetCompilerType(
        m_context.GetBuiltinType(clike::BuiltinKind::UnsignedInt128));

  if (std::optional<clike::BuiltinType *> bt =
          m_context.GetBuiltinTypeByName(name))
    return GetCompilerType(*bt);
  return CompilerType();
}

CompilerType TypeSystemClike::GetBasicTypeFromAST(lldb::BasicType basic_type) {
  auto write_lock = LockForWrite();
  return GetBasicTypeFromASTAssumingWriteLocked(basic_type);
}

CompilerType TypeSystemClike::GetBasicTypeFromASTAssumingWriteLocked(
    lldb::BasicType basic_type) {
  // Everything the type system models is one of the enumerated builtins.
  // Anything it doesn't (e.g. eBasicTypeHalf) has no basic type here.
  std::optional<clike::BuiltinKind> kind =
      clike::KnownBuiltinTypes::KindForBasicType(basic_type);
  if (!kind)
    return CompilerType();
  return GetCompilerType(m_context.GetBuiltinType(*kind));
}

CompilerType
TypeSystemClike::GetBuiltinTypeForEncodingAndBitSize(lldb::Encoding encoding,
                                                     size_t bit_size) {
  auto read_lock = LockForRead();
  std::optional<clike::BuiltinKind> kind =
      m_context.GetBuiltinKindForEncodingAndBitSize(encoding, bit_size);
  if (!kind)
    return CompilerType();
  return GetCompilerType(m_context.GetBuiltinType(*kind));
}

bool TypeSystemClike::IsBeingDefined(lldb::opaque_compiler_type_t type) {
  return false;
}

bool TypeSystemClike::IsConst(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && t->IsConst();
}

uint32_t
TypeSystemClike::IsHomogeneousAggregate(lldb::opaque_compiler_type_t type,
                                        CompilerType *base_type_ptr) {
  return 0;
}

bool TypeSystemClike::IsPolymorphicClass(lldb::opaque_compiler_type_t type) {
  return false;
}

bool TypeSystemClike::IsTypedefType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && t->StripElaborated()->GetTypedefedType();
}

CompilerType
TypeSystemClike::GetTypedefedType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return CompilerType();
  return GetCompilerType(t->StripElaborated()->GetTypedefedType());
}

bool TypeSystemClike::IsVectorType(lldb::opaque_compiler_type_t type,
                                   CompilerType *element_type, uint64_t *size) {
  return false;
}

CompilerType
TypeSystemClike::GetFullyUnqualifiedType(lldb::opaque_compiler_type_t type) {
  // GetFullyUnqualifiedTypeImpl may allocate fresh Pointer/Array wrapper
  // nodes, so this needs the write lock.
  LockedType t = GetTypeForWrite(type);
  return GetCompilerType(GetFullyUnqualifiedTypeImpl(t.get()));
}

clike::Type *TypeSystemClike::GetFullyUnqualifiedTypeImpl(clike::Type *t) {
  // Mirror TypeSystemClang::GetFullyUnqualifiedType: strip top-level
  // cv-qualifiers, and recurse through pointers/arrays so their pointee/element
  // is likewise fully unqualified (so `struct Foo * const` -> `struct Foo *`,
  // and `const char *` -> `char *`). Other sugar (typedefs, elaborated
  // spellings) is preserved.
  if (!t)
    return t;
  // Strip any stacked top-level cv-qualifiers.
  t = t->StripCVQualifiers();

  return t;
}

CompilerType
TypeSystemClike::GetNonReferenceType(lldb::opaque_compiler_type_t type) {
  return CompilerType(weak_from_this(), type);
}

bool TypeSystemClike::IsReferenceType(lldb::opaque_compiler_type_t type,
                                      CompilerType *pointee_type,
                                      bool *is_rvalue) {
  return false;
}
