//===-- TypeSystemClike.cpp -----------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "TypeSystemClike.h"
#include "ObjC/ObjCMethodSignature.h"
#include "TypeName.h"

#include "Plugins/ExpressionParser/Clang/Generator/ClangASTGenerator.h"

#include "Plugins/Language/ObjC/ObjCLanguage.h"
#include "Plugins/LanguageRuntime/ObjC/ObjCLanguageRuntime.h"

#include "lldb/Core/DumpDataExtractor.h"
#include "lldb/Core/Module.h"
#include "lldb/Core/PluginManager.h"
#include "lldb/Host/StreamFile.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/SymbolFile.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/TypeMap.h"
#include "lldb/Target/Language.h"
#include "lldb/Utility/DataExtractor.h"
#include "lldb/Utility/Stream.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/MathExtras.h"

#include <atomic>
#include <optional>

using namespace lldb_private;

using clike::Desugar;
using clike::Field;

/// The address of the object \p valobj refers to. If a base is reached
/// transparently through a pointer, \p valobj is that pointer and the object is
/// its pointee.
static std::optional<lldb::addr_t> GetObjectAddress(ValueObject &valobj) {
  ValueObject::AddrAndType addr =
      valobj.IsPointerType() ? valobj.GetPointerValue() : valobj.GetAddressOf();
  if (addr.type != eAddressTypeLoad || addr.address == LLDB_INVALID_ADDRESS ||
      addr.address == 0)
    return std::nullopt;
  return addr.address;
}

static std::optional<int64_t>
ReadVirtualBaseOffset(TypeSystemClike &ts, clike::Type &derived,
                      const clike::BaseClass &base, ValueObject *valobj) {
  if (!valobj)
    return std::nullopt;
  ExecutionContext exe_ctx(valobj->GetExecutionContextRef());
  Process *process = exe_ctx.GetProcessPtr();
  if (!process)
    return std::nullopt;
  std::optional<lldb::addr_t> obj_addr = GetObjectAddress(*valobj);
  if (!obj_addr)
    return std::nullopt;

  Status err;
  // Microsoft ABI: the vbtable entry is the offset of the base from the vbptr.
  if (std::optional<clike::MSVBaseLocation> loc = base.GetMSVBaseLocation()) {
    llvm::Expected<lldb::addr_t> vbtable_or_err =
        process->ReadPointerFromMemory(*obj_addr + loc->vbptr_offset);
    if (!vbtable_or_err) {
      llvm::consumeError(vbtable_or_err.takeError());
      return std::nullopt;
    }
    int64_t offset = process->ReadSignedIntegerFromMemory(
        *vbtable_or_err + 4 * loc->vbtable_index, 4, INT64_MAX, err);
    if (err.Fail() || offset == INT64_MAX)
      return std::nullopt;
    return loc->vbptr_offset + offset;
  }

  // The vbase-offset-offset normally comes from the DWARF location expression
  // of the inheritance DIE, but dsymutil strips it. In that case compute it
  // from a Clang vtable layout of the derived record, like TypeSystemClang.
  std::optional<uint64_t> vbase_offset_offset = base.GetVBaseOffsetOffset();
  if (!vbase_offset_offset)
    vbase_offset_offset = ClangASTGenerator::ComputeVBaseOffsetOffset(
        ts.GetTriple(), ts.GetCompilerType(&derived),
        ts.GetCompilerType(&base.GetType().Get()));
  if (!vbase_offset_offset)
    return std::nullopt;

  // The vtable pointer sits at the start of the derived object.
  llvm::Expected<lldb::addr_t> vtable_ptr_or_err =
      process->ReadPointerFromMemory(*obj_addr);
  if (!vtable_ptr_or_err) {
    llvm::consumeError(vtable_ptr_or_err.takeError());
    return std::nullopt;
  }
  const lldb::addr_t vtable_ptr = *vtable_ptr_or_err;
  if (vtable_ptr == LLDB_INVALID_ADDRESS)
    return std::nullopt;

  const uint32_t addr_size = process->GetAddressByteSize();
  int64_t offset = process->ReadSignedIntegerFromMemory(
      vtable_ptr - *vbase_offset_offset, addr_size, INT64_MAX, err);
  if (err.Fail() || offset == INT64_MAX)
    return std::nullopt;
  return offset;
}

LLDB_PLUGIN_DEFINE(TypeSystemClike)

char TypeSystemClike::ID;

TypeSystemClike::TypeSystemClike(clike::LanguageOpts opts)
    : m_context(std::move(opts)) {
  m_context.SetTypeSystem(this);
}

TypeSystemClike::~TypeSystemClike() {
  // Other instances' cached sets may still name this one.
  BumpLockOrderEpoch();
  ClearSymbolFileParsers();
}

void TypeSystemClike::AppendLockOrder(
    llvm::SmallVectorImpl<TypeSystemClike *> &out) const {
  out.push_back(const_cast<TypeSystemClike *>(this));

  // A module locks everything a scratch instance covering it locks, as the
  // ObjC runtime-completion path can reach from it into the scratch. Scratches
  // don't fold in each other, so only modules ever hold two instances'
  // m_lock_order_mutex and no cycle between those can form.
  llvm::SmallVector<TypeSystemClike *, 2> scratches = GetScratchInstances();
  if (!llvm::is_contained(scratches, this))
    for (TypeSystemClike *scratch : scratches)
      for (TypeSystemClike *ts : scratch->GetLockOrder())
        out.push_back(ts);

  // The Clang modules (`-gmodules` .pcm files) our debug info imports, each
  // with its own TypeSystemClike whose types ours can reference. The DWARF
  // lists them without parsing any type, so the set is complete before the
  // first query.
  SymbolFile *sym_file = GetSymbolFile();
  if (!sym_file)
    return;
  llvm::SmallVector<TypeSystemClike *, 4> imported;
  llvm::DenseSet<SymbolFile *> visited;
  const uint32_t num_cus = sym_file->GetNumCompileUnits();
  for (uint32_t i = 0; i < num_cus; ++i) {
    lldb::CompUnitSP cu = sym_file->GetCompileUnitAtIndex(i);
    if (!cu)
      continue;
    // Walks transitively (a module imported by an imported module is visited
    // too) and skips symbol files it has already seen.
    cu->ForEachExternalModule(visited, [&imported](Module &module) {
      AppendOrCreateClikeTypeSystemOf(module, imported);
      return false; // Keep going; we want all of them, not the first.
    });
  }
  out.append(imported.begin(), imported.end());
  // Remembered for the scratch instance (see AppendImportedTypeSystemsOf).
  std::lock_guard<std::mutex> guard(m_imported_mutex);
  m_imported_type_systems = std::move(imported);
}

void TypeSystemClike::AppendImportedTypeSystemsOf(
    const TypeSystemClike &ts, llvm::SmallVectorImpl<TypeSystemClike *> &out) {
  std::lock_guard<std::mutex> guard(ts.m_imported_mutex);
  out.append(ts.m_imported_type_systems.begin(),
             ts.m_imported_type_systems.end());
}

TypeSystemClike *TypeSystemClike::GetOwningTypeSystem(const clike::Type &type) {
  return type.GetOwningContext().GetTypeSystem();
}

void TypeSystemClike::AppendClikeTypeSystemsOf(
    Module &module, llvm::SmallVectorImpl<TypeSystemClike *> &out) {
  // Deliberately only picks up type systems that already exist rather than
  // asking for one by language: creating a TypeSystemClike for every module a
  // query might touch would be a large, mostly wasted cost, and a module that
  // has never been asked for a type has none of ours to lock.
  module.ForEachTypeSystem([&out](lldb::TypeSystemSP ts_sp) {
    if (auto *clike = llvm::dyn_cast_or_null<TypeSystemClike>(ts_sp.get()))
      out.push_back(clike);
    return true; // Keep iterating.
  });
}

/// The live scratch instances. A handful at most (one per target), so a plain
/// vector under a mutex is enough.
static std::mutex &GetScratchRegistryMutex() {
  static std::mutex mutex;
  return mutex;
}
static llvm::SmallVector<TypeSystemClike *, 2> &GetScratchRegistry() {
  static llvm::SmallVector<TypeSystemClike *, 2> registry;
  return registry;
}

void TypeSystemClike::RegisterScratchInstance(TypeSystemClike *scratch) {
  {
    std::lock_guard<std::mutex> guard(GetScratchRegistryMutex());
    GetScratchRegistry().push_back(scratch);
  }
  BumpLockOrderEpoch();
}

void TypeSystemClike::UnregisterScratchInstance(TypeSystemClike *scratch) {
  {
    std::lock_guard<std::mutex> guard(GetScratchRegistryMutex());
    llvm::erase(GetScratchRegistry(), scratch);
  }
  BumpLockOrderEpoch();
}

llvm::SmallVector<TypeSystemClike *, 2> TypeSystemClike::GetScratchInstances() {
  std::lock_guard<std::mutex> guard(GetScratchRegistryMutex());
  return GetScratchRegistry();
}

void TypeSystemClike::AppendOrCreateClikeTypeSystemOf(
    Module &module, llvm::SmallVectorImpl<TypeSystemClike *> &out) {
  const size_t before = out.size();
  AppendClikeTypeSystemsOf(module, out);
  if (out.size() != before)
    return;
  // TypeSystemClang::CreateInstance is what hands out a TypeSystemClike for a
  // module when the setting is on, keyed on the C++ language entry.
  llvm::Expected<lldb::TypeSystemSP> ts_or =
      module.GetTypeSystemForLanguage(lldb::eLanguageTypeC_plus_plus);
  if (!ts_or) {
    llvm::consumeError(ts_or.takeError());
    return;
  }
  if (auto *clike = llvm::dyn_cast_or_null<TypeSystemClike>(ts_or->get()))
    out.push_back(clike);
}

static std::atomic<uint64_t> &GetLockOrderEpoch() {
  // Starts at 1 so that no instance's m_lock_order_epoch matches it initially.
  static std::atomic<uint64_t> epoch{1};
  return epoch;
}

void TypeSystemClike::BumpLockOrderEpoch() {
  GetLockOrderEpoch().fetch_add(1, std::memory_order_acq_rel);
}

llvm::SmallVector<TypeSystemClike *, 4> TypeSystemClike::GetLockOrder() const {
  std::lock_guard<std::mutex> guard(m_lock_order_mutex);
  // Read before computing: if anything bumps the epoch while AppendLockOrder
  // runs, the set is recomputed on the next call.
  const uint64_t epoch = GetLockOrderEpoch().load(std::memory_order_acquire);
  SymbolFile *sym_file = GetSymbolFile();
  if (m_lock_order_valid && m_lock_order_epoch == epoch &&
      m_lock_order_sym_file == sym_file && !IsLockOrderStale())
    return m_lock_order;

  const bool first_time = !m_lock_order_valid;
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
  m_lock_order_epoch = epoch;
  m_lock_order_sym_file = sym_file;
  // From here on this instance can hold types other queries reach, so their
  // cached sets (computed while it could be left out) must pick it up.
  if (first_time)
    BumpLockOrderEpoch();
  return m_lock_order;
}

CompilerType TypeSystemClike::GetCompilerType(clike::Type *type) {
  return CompilerType(weak_from_this(), type);
}

llvm::Expected<lldb::TypeSystemSP>
TypeSystemClike::Create(llvm::Triple triple) {
  llvm::Expected<clike::LanguageOpts> opts =
      clike::LanguageOpts::Create(std::move(triple));
  if (!opts)
    return opts.takeError();
  return std::make_shared<TypeSystemClike>(std::move(*opts));
}

void TypeSystemClike::SetParser(clike::SymbolFileParser &parser) {
  [[maybe_unused]] clike::SymbolFileParser *old = m_parser.exchange(&parser);
  assert(!old && "type system already has a parser");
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

std::string TypeSystemClike::DeclGetName(void *opaque_decl) {
  // TypeSystemClike's CompilerDecls wrap a clike::Decl reference.
  SharedLockedDecl decl = GetDeclForRead(opaque_decl);
  if (!decl)
    return {};
  return std::visit(
      [](const auto *member) -> std::string {
        if constexpr (std::is_same_v<decltype(member), const clike::Type *>)
          return member->IsUnnamed()
                     ? std::string()
                     : member->GetUnqualifiedName().GetName().str();
        else if constexpr (std::is_same_v<decltype(member),
                                          const clike::Namespace *>)
          return member->GetName().GetName().str();
        else
          return member->name.GetName().str();
      },
      decl->payload);
}

std::string TypeSystemClike::DeclGetMangledName(void *opaque_decl) {
  SharedLockedDecl decl = GetDeclForRead(opaque_decl);
  if (!decl)
    return {};
  return std::visit(
      [](const auto *member) -> std::string {
        if constexpr (std::is_same_v<decltype(member),
                                     const clike::StaticDataMember *> ||
                      std::is_same_v<decltype(member),
                                     const clike::MemberFunction *>)
          return member->mangled_name.GetName().str();
        return {};
      },
      decl->payload);
}

CompilerType TypeSystemClike::GetTypeForDecl(void *opaque_decl) {
  SharedLockedDecl decl = GetDeclForRead(opaque_decl);
  if (!decl)
    return CompilerType();
  return std::visit(
      [this](const auto *member) {
        if constexpr (std::is_same_v<decltype(member), const clike::Type *>)
          return GetCompilerType(const_cast<clike::Type *>(member));
        else if constexpr (std::is_same_v<decltype(member),
                                          const clike::Namespace *>)
          return CompilerType();
        else
          return GetCompilerType(&member->type.Get());
      },
      decl->payload);
}

CompilerContextKind TypeSystemClike::GetDeclKind(const clike::Type &type) {
  if (llvm::isa<clike::TypedefType>(type))
    return CompilerContextKind::Typedef;
  if (llvm::isa<clike::EnumType>(type))
    return CompilerContextKind::Enum;
  if (const auto *record = llvm::dyn_cast<clike::RecordType>(&type))
    return record->IsUnion() ? CompilerContextKind::Union
                             : CompilerContextKind::ClassOrStruct;
  return CompilerContextKind::Invalid;
}

std::vector<CompilerContext>
TypeSystemClike::DeclGetCompilerContext(void *opaque_decl) {
  SharedLockedDecl decl = GetDeclForRead(opaque_decl);
  if (!decl)
    return {};
  if (const auto *ns = std::get_if<const clike::Namespace *>(&decl->payload))
    return GetCompilerContextOf(*ns);
  const auto *type = std::get_if<const clike::Type *>(&decl->payload);
  if (!type)
    return {};
  std::vector<CompilerContext> context =
      GetCompilerContextOf(&(*type)->GetDeclContext());
  llvm::StringRef name =
      (*type)->IsUnnamed() ? "" : (*type)->GetUnqualifiedName().GetName();
  context.push_back({GetDeclKind(**type), ConstString(name)});
  return context;
}

/// The scope that DeclContextFindDeclByName treats as a level of its search,
/// i.e. null for the global scope.
static const clike::DeclarationContext *
GetLookupLevel(const clike::DeclarationContext *ctx) {
  return llvm::isa_and_nonnull<clike::GlobalScope>(ctx) ? nullptr : ctx;
}

/// The innermost scope enclosing both \p a and \p b, or null.
static const clike::DeclarationContext *
GetCommonAncestor(const clike::DeclarationContext *a,
                  const clike::DeclarationContext *b) {
  llvm::SmallPtrSet<const clike::DeclarationContext *, 8> b_scopes;
  for (b = GetLookupLevel(b); b; b = GetLookupLevel(b->GetParent()))
    b_scopes.insert(b);
  for (a = GetLookupLevel(a); a; a = GetLookupLevel(a->GetParent()))
    if (b_scopes.contains(a))
      return a;
  return nullptr;
}

/// The declarations found in one level of DeclContextFindDeclByName's search.
/// Like in TypeSystemClang, a type found under several names (e.g.
/// `typedef struct TD {} TD;`) is only reported once.
struct TypeSystemClike::FoundDecls {
  TypeSystemClike &ts;
  CompilerContextKind kinds;
  std::vector<CompilerDecl> decls;
  llvm::SmallPtrSet<const void *, 4> seen;

  void AddNamespace(const clike::Namespace &ns) {
    if ((kinds & CompilerContextKind::Namespace) ==
        CompilerContextKind::Invalid)
      return;
    if (seen.insert(&ns).second)
      decls.push_back(ts.GetCompilerDecl(&ns));
  }

  void AddType(const CompilerType &compiler_type) {
    if (compiler_type.GetTypeSystem().GetSharedPointer().get() != &ts)
      return;
    const clike::Type *type = GetClikeType(compiler_type.GetOpaqueQualType());
    if (!type || (GetDeclKind(*type) & kinds) == CompilerContextKind::Invalid)
      return;
    if (seen.insert(type->Desugar()).second)
      decls.push_back(ts.GetCompilerDecl(type));
  }
};

void TypeSystemClike::LookupDeclsInScope(const clike::DeclarationContext *scope,
                                         llvm::StringRef name,
                                         FoundDecls &found) {
  SymbolFile *sym_file = GetSymbolFile();
  if (!sym_file)
    return;
  // The symbol file can't look up the types declared in a function by the
  // function's scope.
  if (llvm::isa_and_nonnull<clike::FunctionScope>(scope))
    return;

  if (!scope || llvm::isa<clike::Namespace>(scope)) {
    CompilerDeclContext ns_ctx = sym_file->FindNamespace(
        ConstString(name), GetCompilerDeclContext(scope),
        /*only_root_namespaces=*/!scope);
    const auto *ns = ns_ctx.GetTypeSystem() == this
                         ? llvm::dyn_cast_or_null<clike::Namespace>(
                               GetDeclarationContext(
                                   ns_ctx.GetOpaqueDeclContext()))
                         : nullptr;
    if (ns && ns->GetParent() == scope)
      found.AddNamespace(*ns);
  }

  const CompilerContextKind type_kinds =
      found.kinds &
      (CompilerContextKind::ClassOrStruct | CompilerContextKind::Union |
       CompilerContextKind::Enum | CompilerContextKind::Typedef);
  if (type_kinds == CompilerContextKind::Invalid)
    return;
  std::vector<CompilerContext> context;
  {
    auto read_lock = LockForRead();
    context = GetCompilerContextOf(scope);
  }
  context.emplace_back(type_kinds, ConstString(name));
  TypeQuery query(context, TypeQueryOptions::e_exact_match);
  TypeResults results;
  sym_file->FindTypes(query, results);
  results.GetTypeMap().ForEach([&](const lldb::TypeSP &type_sp) {
    found.AddType(type_sp->GetForwardCompilerType());
    return true;
  });
}

std::vector<CompilerDecl> TypeSystemClike::DeclContextFindDeclByName(
    void *opaque_decl_ctx, llvm::StringRef name, const bool ignore_using_decls,
    CompilerContextKind kinds) {
  if (name.empty())
    return {};
  // Only namespaces and types are modeled as declarations here.
  if (kinds == CompilerContextKind::Invalid)
    kinds = CompilerContextKind::Namespace |
            CompilerContextKind::ClassOrStruct | CompilerContextKind::Union |
            CompilerContextKind::Enum | CompilerContextKind::Typedef;
  const clike::DeclarationContext *ctx =
      GetLookupLevel(GetDeclarationContext(opaque_decl_ctx));

  clike::UsingDecls usings;
  clike::SymbolFileParser *parser = m_parser;
  if (const auto *scope = llvm::dyn_cast_or_null<clike::FunctionScope>(ctx);
      scope && parser && !ignore_using_decls)
    usings = parser->GetUsingDecls(*scope, name);

  // Search the scopes from the innermost outwards and stop at the first that
  // declares the name. The namespace nominated by a `using` directive joins
  // the lookup of the innermost scope enclosing both the directive and the
  // namespace, a `using` declaration the lookup of the scope it is in.
  for (const clike::DeclarationContext *level = ctx;;
       level = GetLookupLevel(level->GetParent())) {
    FoundDecls found{*this, kinds, {}, {}};
    LookupDeclsInScope(level, name, found);
    for (auto [directive_scope, ns] : usings.directives)
      if (GetCommonAncestor(ns, directive_scope) == level)
        LookupDeclsInScope(ns, name, found);
    for (auto [decl_scope, ns] : usings.namespace_decls)
      if (GetLookupLevel(decl_scope) == level)
        found.AddNamespace(*ns);
    for (auto [decl_scope, type] : usings.type_decls)
      if (GetLookupLevel(decl_scope) == level)
        found.AddType(type);
    if (!found.decls.empty())
      return std::move(found.decls);
    if (!level)
      return {};
  }
}

CompilerDecl TypeSystemClike::GetCompilerDecl(clike::Decl::Payload payload) {
  auto lock = LockForWrite();
  return CompilerDecl(
      this, const_cast<clike::Decl *>(m_context.GetOrCreateDecl(payload)));
}

Scalar TypeSystemClike::DeclGetConstantValue(void *opaque_decl) {
  SharedLockedDecl decl = GetDeclForRead(opaque_decl);
  if (!decl)
    return Scalar();
  const auto *const *member =
      std::get_if<const clike::StaticDataMember *>(&decl->payload);
  if (!member || !(*member)->HasConstValue())
    return Scalar();
  return Scalar(*(*member)->const_value);
}

/// The name of the declaration context \p ctx as it appears in a qualified
/// name (empty for an anonymous namespace or unnamed record).
static llvm::StringRef
GetDeclContextName(const clike::DeclarationContext &ctx) {
  if (const auto *ns = llvm::dyn_cast<clike::Namespace>(&ctx))
    return ns->GetName().GetName();
  if (const auto *record = llvm::dyn_cast<clike::RecordType>(&ctx))
    return record->IsUnnamed() ? "" : record->GetUnqualifiedName().GetName();
  if (const auto *function = llvm::dyn_cast<clike::FunctionScope>(&ctx))
    return function->GetName().GetName();
  return {};
}

std::string TypeSystemClike::DeclContextGetName(void *opaque_decl_ctx) {
  auto read_lock = LockForRead();
  return GetDeclContextName(*GetDeclarationContext(opaque_decl_ctx)).str();
}

std::string
TypeSystemClike::DeclContextGetScopeQualifiedName(void *opaque_decl_ctx) {
  auto read_lock = LockForRead();
  // Build "A::B::C" from the declaration context chain, skipping the
  // (transparent) inline namespaces so the spelling matches the source.
  llvm::SmallVector<llvm::StringRef, 4> parts;
  for (const clike::DeclarationContext *cur =
           GetDeclarationContext(opaque_decl_ctx);
       cur; cur = cur->GetParent()) {
    if (const auto *ns = llvm::dyn_cast<clike::Namespace>(cur);
        ns && ns->IsInline())
      continue;
    parts.push_back(GetDeclContextName(*cur));
  }
  std::string qualified;
  for (llvm::StringRef part : llvm::reverse(parts)) {
    if (!qualified.empty())
      qualified += "::";
    qualified += part.str();
  }
  return qualified;
}

bool TypeSystemClike::DeclContextIsClassMethod(void *opaque_decl_ctx) {
  return false;
}

std::vector<lldb_private::CompilerContext>
TypeSystemClike::DeclContextGetCompilerContext(void *opaque_decl_ctx) {
  auto read_lock = LockForRead();
  return GetCompilerContextOf(GetDeclarationContext(opaque_decl_ctx));
}

std::vector<lldb_private::CompilerContext>
TypeSystemClike::GetCompilerContextOf(const clike::DeclarationContext *ctx) {
  // Outermost scope first, so a namespace-scoped TypeQuery can match a type's
  // DWARF lookup context. Inline namespaces stay in the chain as the DWARF
  // context lists them too.
  std::vector<lldb_private::CompilerContext> context;
  for (const clike::DeclarationContext *cur = ctx;
       cur && !llvm::isa<clike::GlobalScope>(cur); cur = cur->GetParent()) {
    CompilerContextKind kind = CompilerContextKind::Namespace;
    if (const auto *record = llvm::dyn_cast<clike::RecordType>(cur))
      kind = record->IsUnion() ? CompilerContextKind::Union
                               : CompilerContextKind::ClassOrStruct;
    else if (llvm::isa<clike::FunctionScope>(cur))
      kind = CompilerContextKind::Function;
    context.push_back({kind, ConstString(GetDeclContextName(*cur))});
  }
  std::reverse(context.begin(), context.end());
  return context;
}

bool TypeSystemClike::DeclContextIsContainedInLookup(
    void *opaque_decl_ctx, void *other_opaque_decl_ctx) {
  // Declaration contexts are unique per Context, so compare pointers. The
  // lookup of a namespace also contains the transparent namespaces nested in
  // it, so walk `other` up through those.
  auto read_lock = LockForRead();
  const clike::DeclarationContext *self =
      GetDeclarationContext(opaque_decl_ctx);
  for (const clike::DeclarationContext *cur =
           GetDeclarationContext(other_opaque_decl_ctx);
       cur; cur = cur->GetParent()) {
    if (cur == self)
      return true;
    // Members of inline and unnamed namespaces are visible in the enclosing
    // scope; any other scope is a distinct lookup scope.
    const auto *ns = llvm::dyn_cast<clike::Namespace>(cur);
    if (!ns || (!ns->IsInline() && !ns->IsAnonymous()))
      break;
  }
  return false;
}

lldb::LanguageType
TypeSystemClike::DeclContextGetLanguage(void *opaque_decl_ctx) {
  // A function at global scope can be in any of the C-like languages, so
  // leave it to the caller to fall back to the compile unit's language.
  auto read_lock = LockForRead();
  const clike::DeclarationContext *ctx = GetDeclarationContext(opaque_decl_ctx);
  while (ctx && llvm::isa<clike::FunctionScope>(ctx))
    ctx = ctx->GetParent();
  if (!ctx || llvm::isa<clike::GlobalScope>(ctx))
    return lldb::eLanguageTypeUnknown;
  if (const auto *record = llvm::dyn_cast<clike::RecordType>(ctx);
      record && record->IsObjCInterface())
    return lldb::eLanguageTypeObjC;
  return lldb::eLanguageTypeC_plus_plus;
}

#ifndef NDEBUG
bool TypeSystemClike::Verify(lldb::opaque_compiler_type_t type) { return true; }
#endif

bool TypeSystemClike::IsArrayType(lldb::opaque_compiler_type_t type,
                                  CompilerType *element_type, uint64_t *size,
                                  bool *is_incomplete) {
  if (element_type)
    element_type->Clear();
  if (size)
    *size = 0;
  if (is_incomplete)
    *is_incomplete = false;

  SharedLockedType locked = GetTypeForRead(type);
  const clike::Type *t = Desugar(locked.get());
  clike::Type *element = t ? t->GetArrayElementType() : nullptr;
  if (!element)
    return false;
  // A vector type (DW_AT_GNU_vector) is laid out like an array but is not an
  // array type (matching TypeSystemClang, where a Vector/ExtVector is distinct
  // from ConstantArray). Reporting it as an array makes char-element vectors
  // match the char-array-to-string formatter and mis-render.
  if (t->IsVector())
    return false;

  if (element_type)
    *element_type = GetCompilerType(element);
  if (std::optional<uint64_t> num_elements = t->GetNumElements()) {
    if (size)
      *size = *num_elements;
  } else if (is_incomplete) {
    *is_incomplete = true;
  }
  return true;
}

bool TypeSystemClike::IsAggregateType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && t->IsAggregate();
}

bool TypeSystemClike::IsCharType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  return Desugar(t.get())->IsChar();
}

bool TypeSystemClike::IsCompleteType(lldb::opaque_compiler_type_t type) {
  // Like TypeSystemClang, try to complete the type so the answer reflects
  // whether the debug info has a definition, not the current state.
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
  SharedLockedType t = GetTypeForRead(type);
  return t && Desugar(t.get())->IsFunction();
}

size_t TypeSystemClike::GetNumberOfFunctionArguments(
    lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return 0;
  return Desugar(t.get())->GetNumParameters();
}

CompilerType
TypeSystemClike::GetFunctionArgumentAtIndex(lldb::opaque_compiler_type_t type,
                                            const size_t index) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return CompilerType();
  return GetCompilerType(Desugar(t.get())->GetParameterAtIndex(index));
}

bool TypeSystemClike::IsFunctionPointerType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  return Desugar(t.get())->IsFunctionPointer();
}

bool TypeSystemClike::IsMemberFunctionPointerType(
    lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  return Desugar(t.get())->IsMemberFunctionPointer();
}

bool TypeSystemClike::IsMemberDataPointerType(
    lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  return Desugar(t.get())->IsMemberDataPointer();
}

bool TypeSystemClike::IsBlockPointerType(
    lldb::opaque_compiler_type_t type,
    CompilerType *function_pointer_type_ptr) {
  // May allocate a fresh pointer type below, so this needs the write lock.
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return false;
  clike::Type *ptr = Desugar(t.get());
  if (!ptr->IsBlockPointer())
    return false;
  // Report the corresponding function-pointer type (a plain pointer to the
  // block's function type), mirroring TypeSystemClang.
  if (function_pointer_type_ptr)
    *function_pointer_type_ptr = clike::Builder(*this).CreatePointerType(
        GetCompilerType(ptr->GetPointeeType()));
  return true;
}

bool TypeSystemClike::IsIntegerType(lldb::opaque_compiler_type_t type,
                                    bool &is_signed) {
  is_signed = false;
  SharedLockedType t = GetTypeForRead(type);
  return t && IsIntegerTypeImpl(*t, is_signed);
}

bool TypeSystemClike::IsIntegerTypeImpl(const clike::Type &type,
                                        bool &is_signed) {
  const clike::Type &t = *type.Desugar();
  if (!t.IsInteger()) {
    is_signed = false;
    return false;
  }
  is_signed = t.GetEncoding() == lldb::eEncodingSint;
  return true;
}

bool TypeSystemClike::IsScopedEnumerationType(
    lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  return Desugar(t.get())->IsScopedEnumeration();
}

bool TypeSystemClike::IsEnumerationType(lldb::opaque_compiler_type_t type,
                                        bool &is_signed) {
  is_signed = false;
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  clike::Type *integer_type = Desugar(t.get())->GetEnumerationIntegerType();
  if (!integer_type)
    return false;
  is_signed = integer_type->GetEncoding() == lldb::eEncodingSint;
  return true;
}

bool TypeSystemClike::IsPossibleDynamicType(lldb::opaque_compiler_type_t type,
                                            CompilerType *target_type,
                                            bool check_cplusplus,
                                            bool check_objc) {
  if (target_type)
    target_type->Clear();
  // May force-complete a pointee record below, so this needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return false;

  // A pointer to an Objective-C object, a pointer/reference to a polymorphic
  // C++ class, or a `void *` -- see clike::Type::GetDynamicTypeCandidate. A
  // pointee record may need completing to tell whether it is polymorphic.
  clike::Type *pointee = Desugar(tt.get())->GetDynamicTypeCandidate(
      (check_cplusplus ? clike::DynamicTypeCheck::CPlusPlus
                       : clike::DynamicTypeCheck::None) |
          (check_objc ? clike::DynamicTypeCheck::ObjC
                      : clike::DynamicTypeCheck::None),
      [this](clike::Type *t) { CompleteTypeAssumingWriteLocked(*t); });
  if (!pointee)
    return false;
  if (target_type)
    target_type->SetCompilerType(
        weak_from_this(), static_cast<lldb::opaque_compiler_type_t>(pointee));
  return true;
}

bool TypeSystemClike::IsPointerType(lldb::opaque_compiler_type_t type,
                                    CompilerType *pointee_type) {
  if (pointee_type)
    pointee_type->Clear();
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return false;
  const clike::Type *t = Desugar(tt.get());
  if (!t->IsPointer())
    return false;
  if (pointee_type)
    *pointee_type = GetCompilerType(t->GetPointeeType());
  return true;
}

bool TypeSystemClike::IsScalarType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && (t->GetTypeInfo() & lldb::eTypeIsScalar);
}

bool TypeSystemClike::IsVoidType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return clike::IsVoid(t.get());
}

bool TypeSystemClike::CanPassInRegisters(const CompilerType &type) {
  return false;
}

bool TypeSystemClike::SupportsLanguage(lldb::LanguageType language) {
  return Language::LanguageIsCFamily(language);
}

bool TypeSystemClike::GetCompleteType(lldb::opaque_compiler_type_t type) {
  if (!type)
    return false;
  LockedType t = GetTypeForWrite(type);
  return CompleteTypeAssumingWriteLocked(*t).IsComplete();
}

clike::Type &
TypeSystemClike::CompleteTypeAssumingWriteLocked(clike::Type &type) {
  // See through typedefs/qualifiers: it is the underlying record that carries
  // completion state.
  clike::Type &t = *type.Desugar();
  if (t.IsComplete())
    return t;
  // A type another instance owns is described by that instance's debug info
  // (and registered in its symbol file's forward-declaration map), so it has to
  // complete it -- e.g. a `-gmodules` record reached through a field or
  // pointee of one of our types.
  if (TypeSystemClike *owner = GetOwningTypeSystem(t); owner && owner != this) {
    assert(clike::HeldModeByThisThread(owner).value_or(false) &&
           "reached a type owned by an instance this query did not write-lock "
           "-- see TypeSystemClike::GetLockOrder");
    return owner->CompleteTypeAssumingWriteLocked(t);
  }
  // Ask our SymbolFile to fill in the members from the debug info.
  if (SymbolFile *sym_file = GetSymbolFile()) {
    CompilerType ct = GetCompilerType(&t);
    sym_file->CompleteType(ct);
  }
  // No definition exists anywhere (e.g. -flimit-debug-info). Unlike
  // TypeSystemClang the type stays incomplete instead of being completed as
  // empty, but it still counts for `debugInfoHadIncompleteTypes`.
  if (!t.IsComplete())
    m_has_forcefully_completed_types = true;
  return t;
}

bool TypeSystemClike::IsForcefullyCompleted(lldb::opaque_compiler_type_t type) {
  if (!type)
    return false;
  // Answer for non-records and complete records under the shared lock and only
  // take the exclusive one to complete a record.
  {
    SharedLockedType t = GetTypeForRead(type);
    const clike::Type *record = Desugar(t.get());
    if (!record->IsRecord() || record->IsComplete())
      return false;
  }
  LockedType t = GetTypeForWrite(type);
  // Records are never force-completed (see GetCompleteType), so report a
  // record that is still incomplete after completion. This makes the value
  // printer show "<incomplete type>". Like TypeSystemClang, only plain records
  // count, not references to them.
  return !CompleteTypeAssumingWriteLocked(*t).IsComplete();
}

void TypeSystemClike::CompleteMemberFunctions(clike::Type &type) {
  auto write_lock = LockForWrite();
  CompleteMemberFunctionsAssumingWriteLocked(type);
}

void TypeSystemClike::CompleteMemberFunctionsAssumingWriteLocked(
    clike::Type &type) {
  // See through typedefs/qualifiers to the underlying record, mirroring
  // GetCompleteType. Anything that isn't a record has no member functions, so
  // reports them as parsed already.
  clike::Type &record = *type.Desugar();
  if (record.AreMemberFunctionsParsed())
    return;
  // Like completion, parsing the member functions of a type another instance
  // owns needs that instance's parser (see CompleteTypeAssumingWriteLocked).
  if (TypeSystemClike *owner = GetOwningTypeSystem(record);
      owner && owner != this) {
    assert(clike::HeldModeByThisThread(owner).value_or(false) &&
           "reached a type owned by an instance this query did not write-lock "
           "-- see TypeSystemClike::GetLockOrder");
    return owner->CompleteMemberFunctionsAssumingWriteLocked(record);
  }
  // Member functions live on the completed record, and the parser may only
  // learn where they are described while completing it, so complete it first.
  CompleteTypeAssumingWriteLocked(record);
  if (clike::SymbolFileParser *parser = m_parser)
    parser->CompleteMemberFunctions(record);
}

std::vector<CompilerDeclContext>
TypeSystemClike::GetUsingDirectiveNamespaces(Block &block) {
  if (clike::SymbolFileParser *parser = m_parser)
    return parser->GetUsingDirectiveNamespaces(block);
  return {};
}

std::vector<std::pair<ConstString, CompilerDeclContext>>
TypeSystemClike::GetUsingDeclarations(Block &block) {
  if (clike::SymbolFileParser *parser = m_parser)
    return parser->GetUsingDeclarations(block);
  return {};
}

CompilerType TypeSystemClike::GetOwningClassForFunction(Block &function_block) {
  if (clike::SymbolFileParser *parser = m_parser)
    return parser->GetOwningClassForFunction(function_block);
  return CompilerType();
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
  SharedLockedType t = GetTypeForRead(type);
  if (t)
    if (std::optional<clike::PtrAuthQualifier> q = t->GetPtrAuthQualifier())
      return q->GetKey();
  return 0;
}

unsigned
TypeSystemClike::GetPtrAuthDiscriminator(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (t)
    if (std::optional<clike::PtrAuthQualifier> q = t->GetPtrAuthQualifier())
      return q->GetExtraDiscriminator();
  return 0;
}

bool TypeSystemClike::GetPtrAuthAddressDiversity(
    lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (t)
    if (std::optional<clike::PtrAuthQualifier> q = t->GetPtrAuthQualifier())
      return q->IsAddressDiscriminated();
  return false;
}

bool TypeSystemClike::HasPointerAuthQualifier(
    lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  return t && t->GetPtrAuthQualifier().has_value();
}

// The display name of a class-template instantiation is built from its modeled
// template arguments (e.g. to print enumerators instead of `(EnumType)0`), so
// complete it if its name contains `<`. Recurses into type arguments, as
// `Foo<Bar<1L>>` also needs `Bar`'s arguments.
void TypeSystemClike::CompleteTemplateInstantiationForNameAssumingWriteLocked(
    clike::Type &t) {
  if (!t.IsRecord() || !llvm::StringRef(t.GetName()).contains('<'))
    return;
  CompleteTypeAssumingWriteLocked(t);
  for (uint32_t i = 0, e = t.GetNumTemplateArguments(); i != e; ++i) {
    const clike::TemplateArgument *arg = t.GetTemplateArgumentAtIndex(i);
    if (arg->kind == lldb::eTemplateArgumentKindType)
      CompleteTemplateInstantiationForNameAssumingWriteLocked(arg->type->Get());
  }
}

/// Strips the sugar that TypeSystemClang looks through with
/// clang::QualType::getTypePtr(): cv-qualifiers and elaborated types, but not
/// typedefs.
static clike::Type &StripCVAndElaborated(clike::Type &t) {
  return *t.StripElaborated()->StripCVQualifiers()->StripElaborated();
}

std::string TypeSystemClike::GetTypeName(lldb::opaque_compiler_type_t type,
                                         bool BaseOnly) {
  // Naming may complete a template instantiation (see
  // CompleteTemplateInstantiationForNameAssumingWriteLocked), so this needs the
  // write lock.
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return {};
  return GetTypeNameAssumingWriteLocked(*t, BaseOnly);
}

std::string TypeSystemClike::GetTypeNameAssumingWriteLocked(clike::Type &t,
                                                            bool BaseOnly) {
  CompleteTemplateInstantiationForNameAssumingWriteLocked(t);
  if (BaseOnly) {
    // Like TypeSystemClang, BaseOnly only drops the scopes (and cv-qualifiers)
    // of a record or enum. Typedefs and compound types keep their full name.
    const clike::Type &base = StripCVAndElaborated(t);
    if (base.IsRecord() || base.GetEnumerationIntegerType())
      return base.GetBaseName();
  }
  return t.GetName();
}

std::string
TypeSystemClike::GetDisplayTypeName(lldb::opaque_compiler_type_t type) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return {};
  return GetDisplayTypeNameAssumingWriteLocked(*t);
}

std::string
TypeSystemClike::GetDisplayTypeNameAssumingWriteLocked(clike::Type &t) {
  CompleteTemplateInstantiationForNameAssumingWriteLocked(t);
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
  // Hand back the array element or pointee type when asked.
  if (pointee_or_element_compiler_type) {
    const clike::Type *desugared = Desugar(t);
    clike::Type *inner = desugared->GetArrayElementType();
    if (!inner)
      inner = desugared->GetPointeeType();
    if (inner)
      *pointee_or_element_compiler_type = GetCompilerType(inner);
  }
  return t->GetTypeInfo();
}

lldb::LanguageType
TypeSystemClike::GetMinimumLanguage(lldb::opaque_compiler_type_t type) {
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
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return CompilerType();
  return GetCompilerType(Desugar(t.get())->GetArrayElementType());
}

CompilerType TypeSystemClike::GetArrayType(lldb::opaque_compiler_type_t type,
                                           uint64_t size) {
  // Allocates a fresh ArrayType node.
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  // A size of 0 builds an unbounded array.
  return clike::Builder(*this).CreateArrayType(
      GetCompilerType(t.get()), size ? std::optional<uint64_t>(size)
                                     : std::optional<uint64_t>(std::nullopt));
}

CompilerType
TypeSystemClike::GetCanonicalType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return CompilerType();
  // The 'canonical type' in LLDB's TypeSystem semantics is the type with all
  // typedef/cv sugar stripped.
  return GetCompilerType(Desugar(t.get()));
}

CompilerType
TypeSystemClike::GetEnumerationIntegerType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return CompilerType();
  return GetCompilerType(Desugar(t.get())->GetEnumerationIntegerType());
}

void TypeSystemClike::ForEachEnumerator(
    lldb::opaque_compiler_type_t type,
    std::function<bool(const CompilerType &integer_type, llvm::StringRef name,
                       const llvm::APSInt &value)> const &callback) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return;
  const clike::Type *enum_type = Desugar(t.get());
  clike::Type *underlying = enum_type->GetEnumerationIntegerType();
  if (!underlying)
    return;

  CompilerType integer_type = GetCompilerType(underlying);
  const bool is_signed = underlying->GetEncoding() == lldb::eEncodingSint;
  // Enumerator values are raw bits; extend them using the underlying type's
  // width and signedness. Don't use integer_type.GetByteSize(), which would
  // re-acquire the lock held above.
  unsigned bit_width = 64;
  if (std::optional<uint64_t> byte_size = underlying->GetByteSize())
    bit_width = static_cast<unsigned>(*byte_size * 8);

  for (const clike::Enumerator &enumerator : enum_type->GetEnumerators()) {
    llvm::APSInt value =
        llvm::APSInt(enumerator.GetValue(), !is_signed).extOrTrunc(bit_width);
    if (!callback(integer_type, enumerator.GetName().GetName(), value))
      break;
  }
}

int TypeSystemClike::GetFunctionArgumentCount(
    lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return -1;
  const clike::Type *fn = Desugar(t.get());
  if (!fn->IsFunction())
    return -1;
  return static_cast<int>(fn->GetNumParameters());
}

CompilerType TypeSystemClike::GetFunctionArgumentTypeAtIndex(
    lldb::opaque_compiler_type_t type, size_t idx) {
  return GetFunctionArgumentAtIndex(type, idx);
}

CompilerType
TypeSystemClike::GetFunctionReturnType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return CompilerType();
  return GetCompilerType(Desugar(t.get())->GetReturnType());
}

size_t
TypeSystemClike::GetNumMemberFunctions(lldb::opaque_compiler_type_t type) {
  // Lazily parses member functions from DWARF, so this needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return 0;
  // Member functions of a record; ObjC methods of an interface (reached through
  // a pointer, as always for ObjC). They are parsed lazily. A record has one or
  // the other, never both, so at most one of the counts is nonzero.
  clike::Type &bearer = GetObjCBaseClassBearingType(*tt);
  CompleteMemberFunctionsAssumingWriteLocked(bearer);
  return bearer.GetNumObjCMethods() + bearer.GetNumMemberFunctions();
}

TypeMemberFunctionImpl
TypeSystemClike::GetMemberFunctionAtIndex(lldb::opaque_compiler_type_t type,
                                          size_t idx) {
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return TypeMemberFunctionImpl();
  // Objective-C methods of an interface (possibly reached via a pointer), or
  // member functions of a record (see GetNumMemberFunctions).
  clike::Type &bearer = GetObjCBaseClassBearingType(*tt);
  CompleteMemberFunctionsAssumingWriteLocked(bearer);
  if (const clike::ObjCMethod *method = bearer.GetObjCMethodAtIndex(idx)) {
    // Clang names the member function by the method's selector (e.g. `foo:` /
    // `init`). The stored name is the full `-[Class sel:]`; recover the
    // selector from it.
    std::string name = method->name.GetName().str();
    if (std::optional<const ObjCLanguage::ObjCMethodName> parsed =
            ObjCLanguage::ObjCMethodName::Create(name, /*strict=*/false))
      name = parsed->GetSelector().str();
    lldb::MemberFunctionKind kind =
        method->is_class_method ? lldb::eMemberFunctionKindStaticMethod
                                : lldb::eMemberFunctionKindInstanceMethod;
    return TypeMemberFunctionImpl(GetCompilerType(&method->type.Get()),
                                  CompilerDecl(), name, kind);
  }

  const clike::MemberFunction *method = bearer.GetMemberFunctionAtIndex(idx);
  if (!method)
    return TypeMemberFunctionImpl();

  lldb::MemberFunctionKind kind;
  switch (method->kind) {
  case clike::MemberFunctionKind::Constructor:
    kind = lldb::eMemberFunctionKindConstructor;
    break;
  case clike::MemberFunctionKind::Destructor:
    kind = lldb::eMemberFunctionKindDestructor;
    break;
  case clike::MemberFunctionKind::Method:
    kind = method->is_static ? lldb::eMemberFunctionKindStaticMethod
                             : lldb::eMemberFunctionKindInstanceMethod;
    break;
  }
  // Hand out a tagged Decl so GetMangledName/GetDemangledName can recover the
  // linkage name; the (return/argument) types come from the function type.
  CompilerDecl decl(
      this, const_cast<clike::Decl *>(m_context.GetOrCreateDecl(method)));
  return TypeMemberFunctionImpl(GetCompilerType(&method->type.Get()), decl,
                                method->name.GetName().str(), kind);
}

CompilerType
TypeSystemClike::GetPointeeType(lldb::opaque_compiler_type_t type) {
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return CompilerType();
  // Like TypeSystemClang, a `void *` yields the valid `void` type and a
  // reference yields the referenced type.
  return GetCompilerType(Desugar(tt.get())->GetPointeeType());
}

CompilerType
TypeSystemClike::GetPointerType(lldb::opaque_compiler_type_t type) {
  // Allocates a fresh PointerType node.
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  return clike::Builder(*this).CreatePointerType(GetCompilerType(t.get()));
}

CompilerType
TypeSystemClike::GetLValueReferenceType(lldb::opaque_compiler_type_t type) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  return clike::Builder(*this).CreateReferenceType(GetCompilerType(t.get()),
                                                   /*is_rvalue=*/false);
}

CompilerType
TypeSystemClike::GetRValueReferenceType(lldb::opaque_compiler_type_t type) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  return clike::Builder(*this).CreateReferenceType(GetCompilerType(t.get()),
                                                   /*is_rvalue=*/true);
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

  if (t->IsPointer()) {
    clike::Type *pointee = t->GetPointeeType();
    clike::Type *stripped = pointee->StripCVQualifiers();
    if (stripped != pointee)
      return clike::Builder(*this).CreatePointerType(GetCompilerType(stripped));
  }
  // Arrays carry cv-qualifiers on the element. Strip them too so that
  // `const char[N]` matches the `char[N]` summary.
  if (clike::Type *element = t->GetArrayElementType()) {
    clike::Type *stripped = element->StripCVQualifiers();
    if (stripped != element)
      return clike::Builder(*this).CreateArrayType(GetCompilerType(stripped),
                                                   t->GetNumElements());
  }
  return GetCompilerType(t);
}

const llvm::fltSemantics &
TypeSystemClike::GetFloatTypeSemantics(size_t byte_size, lldb::Format format) {
  return m_context.GetLanguageOpts().GetFloatTypeSemantics(byte_size, format);
}

// The DWARF byte size of an ObjC class can be missing or too small, e.g. when
// another image adds hidden ivars to a superclass, so prefer the runtime's
// instance size.
static std::optional<uint64_t>
GetObjCRuntimeInstanceByteSize(const clike::Type &t, Process *process) {
  if (!process)
    return std::nullopt;
  ObjCLanguageRuntime *objc_runtime = ObjCLanguageRuntime::Get(*process);
  if (!objc_runtime)
    return std::nullopt;
  ConstString class_name(t.GetName());
  ObjCLanguageRuntime::ClassDescriptorSP descriptor =
      objc_runtime->GetClassDescriptorFromClassName(class_name);
  if (!descriptor)
    return std::nullopt;
  uint64_t instance_size = descriptor->GetInstanceSize();
  if (instance_size == 0)
    return std::nullopt;
  return instance_size;
}

llvm::Expected<uint64_t>
TypeSystemClike::GetBitSize(lldb::opaque_compiler_type_t type,
                            ExecutionContextScope *exe_scope) {
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return llvm::createStringError("invalid type");
  const clike::Type *t = Desugar(tt.get());
  if (t->IsObjCInterface() && exe_scope) {
    if (lldb::ProcessSP process_sp = exe_scope->CalculateProcess()) {
      if (std::optional<uint64_t> instance_size =
              GetObjCRuntimeInstanceByteSize(*t, process_sp.get()))
        return *instance_size * 8;
    }
  }
  if (std::optional<uint64_t> byte_size = t->GetByteSize())
    return *byte_size * 8;
  // Like TypeSystemClang, function types have size 0 instead of an error, so
  // the dereferenced child of a function pointer doesn't show a size error.
  if (t->IsFunction())
    return 0;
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

namespace {
/// One Objective-C class's data as reported by the runtime's ClassDescriptor,
/// gathered without touching any TypeSystemClike (see
/// GatherRuntimeObjCClassChain).
struct RuntimeObjCClassData {
  ConstString class_name;
  struct Method {
    std::string selector;
    std::string types;
    bool is_class_method;
  };
  std::vector<Method> methods;
  struct Ivar {
    std::string name;
    std::string type;
    lldb::addr_t offset_ptr;
    uint64_t size;
  };
  std::vector<Ivar> ivars;
};

/// Resolve \p class_name to a ClassDescriptor via the runtime's name->isa map,
/// falling back to the `OBJC_CLASS_$_<name>` symbol's address (which is
/// exactly the isa an instance of the class carries) for a dynamically
/// registered class that map is missing.
ObjCLanguageRuntime::ClassDescriptorSP
ResolveObjCClassDescriptor(ConstString class_name, Process &process,
                           ObjCLanguageRuntime &runtime) {
  if (ObjCLanguageRuntime::ClassDescriptorSP descriptor =
          runtime.GetClassDescriptorFromClassName(class_name))
    return descriptor;
  ConstString class_symbol(("OBJC_CLASS_$_" + class_name.GetStringRef()).str());
  SymbolContextList sc_list;
  process.GetTarget().GetImages().FindSymbolsWithNameAndType(
      class_symbol, lldb::eSymbolTypeObjCClass, sc_list);
  for (const SymbolContext &sc : sc_list) {
    if (!sc.symbol)
      continue;
    lldb::addr_t isa = sc.symbol->GetLoadAddress(&process.GetTarget());
    if (isa == LLDB_INVALID_ADDRESS)
      continue;
    if (ObjCLanguageRuntime::ClassDescriptorSP descriptor =
            runtime.GetClassDescriptorFromISA(isa))
      return descriptor;
  }
  return ObjCLanguageRuntime::ClassDescriptorSP();
}

/// Gather \p class_name's data and that of its superclasses (derived first)
/// from the ObjC runtime. Only uses Process/ObjCLanguageRuntime, so it can and
/// must run before any TypeSystemClike lock is taken (see
/// CreateRuntimeObjCInterface). \p seen guards against corrupt cyclic metadata.
llvm::SmallVector<RuntimeObjCClassData, 4>
GatherRuntimeObjCClassChain(ConstString class_name, Process &process,
                            ObjCLanguageRuntime &runtime) {
  llvm::SmallVector<RuntimeObjCClassData, 4> chain;
  llvm::DenseSet<const char *> seen;
  ConstString cur_name = class_name;
  ObjCLanguageRuntime::ClassDescriptorSP descriptor =
      ResolveObjCClassDescriptor(cur_name, process, runtime);
  while (descriptor && seen.insert(cur_name.GetCString()).second) {
    RuntimeObjCClassData data;
    data.class_name = cur_name;
    descriptor->Describe(
        /*superclass_func=*/nullptr,
        /*instance_method_func=*/
        [&](const char *name, const char *types) -> bool {
          data.methods.push_back({name, types, /*is_class_method=*/false});
          return false;
        },
        /*class_method_func=*/
        [&](const char *name, const char *types) -> bool {
          data.methods.push_back({name, types, /*is_class_method=*/true});
          return false;
        },
        [&](const char *name, const char *type, lldb::addr_t offset_ptr,
            uint64_t size) -> bool {
          if (name && name[0])
            data.ivars.push_back({name, type ? type : "", offset_ptr, size});
          return false;
        });

    // Chase the runtime's own superclass chain (rather than relying on any
    // debug info) so a class whose ivars are recovered from the runtime still
    // reports its inheritance -- e.g. `NSObject` as a child -- matching the
    // DWARF-derived case.
    ObjCLanguageRuntime::ClassDescriptorSP super_descriptor =
        descriptor->GetSuperclass();
    ConstString super_name =
        super_descriptor ? super_descriptor->GetClassName() : ConstString();
    if (super_name == cur_name)
      super_name = ConstString();
    chain.push_back(std::move(data));
    if (!super_name)
      break;
    cur_name = super_name;
    descriptor = super_descriptor;
  }
  return chain;
}
} // namespace

CompilerType TypeSystemClike::CreateRuntimeObjCInterface(
    ConstString class_name, Process &process, ObjCLanguageRuntime &runtime) {
  // Fast path: an already-built runtime type needs no runtime interaction at
  // all -- check the cache before doing anything else.
  {
    auto read_lock = LockForRead();
    if (auto it = m_runtime_objc_types.find(class_name.GetStringRef());
        it != m_runtime_objc_types.end())
      return GetCompilerType(it->second);
  }

  // Phase 1: query the runtime without holding any TypeSystemClike lock. This
  // can JIT and run a utility expression, which reaches back into type
  // systems that may not be in any lock set computed so far. Only phase 2,
  // which builds the nodes, needs the lock.
  llvm::SmallVector<RuntimeObjCClassData, 4> chain =
      GatherRuntimeObjCClassChain(class_name, process, runtime);
  if (chain.empty())
    return CompilerType();

  // Phase 2: build the chain's types, from the ultimate (possibly
  // already-cached) base up to `class_name` itself, so each subclass can link
  // to its already-built superclass.
  auto write_lock = LockForWrite();
  clike::Type *previous_iface = nullptr;
  for (const RuntimeObjCClassData &data : llvm::reverse(chain)) {
    // Another lookup (on this or another thread) may have built this class --
    // including while phase 1 above ran unlocked -- so this recheck is not
    // just the class_name fast path above repeated: it is required for
    // correctness, not merely an optimization.
    if (auto it = m_runtime_objc_types.find(data.class_name.GetStringRef());
        it != m_runtime_objc_types.end()) {
      previous_iface = it->second;
      continue;
    }

    clike::Builder builder(*this);
    // Created through the Context directly (rather than the CompilerType-based
    // Builder::CreateObjCInterfaceType) since the interface is filled in right
    // below.
    clike::ObjCInterfaceType &iface = m_context.CreateObjCInterfaceType(
        m_context.GetGlobalScope(), data.class_name.GetStringRef(),
        std::nullopt);
    // Publish before filling so a self-referential ivar can't recurse forever.
    m_runtime_objc_types[data.class_name.GetStringRef()] = &iface;

    if (previous_iface)
      builder.SetObjCSuperClass(iface, *previous_iface);

    for (const RuntimeObjCClassData::Method &m : data.methods)
      clike::AddRuntimeObjCMethod(
          builder, iface, data.class_name.GetStringRef(), m.selector.c_str(),
          m.types.c_str(), m.is_class_method);

    for (const RuntimeObjCClassData::Ivar &ivar : data.ivars) {
      // The runtime stores a pointer to the ivar's (32-bit) byte offset. This
      // is a plain memory read (not a JIT'd call), so it is fine to do here
      // under the lock.
      Status error;
      uint64_t byte_offset =
          process.ReadUnsignedIntegerFromMemory(ivar.offset_ptr, 4, 0, error);
      llvm::StringRef enc(ivar.type);
      CompilerType ivar_type = clike::RealizeObjCEncoding(builder, enc);
      // Fall back to an opaque byte blob of the right size so a member we
      // can't decode still occupies its slot in the layout.
      if (!ivar_type)
        ivar_type = builder.CreateArrayType(
            builder.GetBuiltinType("char", 1, lldb::eEncodingSint,
                                   lldb::eFormatChar),
            ivar.size);
      auto *field_type = GetClikeType(ivar_type.GetOpaqueQualType());
      builder.AddField(iface, builder.GetIdentifier(ivar.name), field_type,
                       byte_offset);
    }
    builder.SetRecordComplete(iface);
    previous_iface = &iface;
  }
  return GetCompilerType(previous_iface);
}

CompilerType
TypeSystemClike::GetRuntimeCompletedObjCType(clike::Type &t,
                                             const ExecutionContext *exe_ctx) {
  // FIXME: All callers already hold this instance's lock, so the runtime query
  // in CreateRuntimeObjCInterface still runs under a lock and can re-enter a
  // type system via a JITed utility expression.
  if (!t.IsObjCInterface())
    return CompilerType();
  // A runtime-built scratch type is already authoritative; asking the runtime
  // again would just rebuild an identical copy.
  if (llvm::is_contained(llvm::make_second_range(m_runtime_objc_types), &t))
    return CompilerType();
  // Fall back to the last seen process (see m_last_seen_process_wp) as some
  // callers such as GetIndexOfChildMemberWithName have no exe_ctx.
  Process *process = exe_ctx ? exe_ctx->GetProcessPtr() : nullptr;
  lldb::ProcessSP process_sp;
  if (process)
    m_last_seen_process_wp = process->shared_from_this();
  else {
    process_sp = m_last_seen_process_wp.lock();
    process = process_sp.get();
  }
  if (!process)
    return CompilerType();
  ObjCLanguageRuntime *runtime = ObjCLanguageRuntime::Get(*process);
  if (!runtime)
    return CompilerType();
  Target &target = process->GetTarget();
  auto scratch_or =
      target.GetScratchTypeSystemForLanguage(lldb::eLanguageTypeObjC_plus_plus);
  if (!scratch_or) {
    llvm::consumeError(scratch_or.takeError());
    return CompilerType();
  }
  auto *scratch = llvm::dyn_cast_or_null<TypeSystemClike>(scratch_or->get());
  // Never redirect within the scratch context itself (that would recurse), and
  // require a distinct scratch context to hold the runtime data.
  if (!scratch || scratch == this)
    return CompilerType();
  ConstString class_name(t.GetName());
  if (!class_name)
    return CompilerType();
  CompilerType runtime_ct =
      scratch->CreateRuntimeObjCInterface(class_name, *process, *runtime);
  if (!runtime_ct)
    return CompilerType();
  // Ivars may be missing from the debug info, e.g. when a class extension in
  // another image adds them. Only use the runtime type if it has more ivars,
  // as the debug info fields are otherwise better typed.
  SharedLockedType runtime_iface =
      scratch->GetTypeForRead(runtime_ct.GetOpaqueQualType());
  if (runtime_iface->GetNumFields() <= t.GetNumFields())
    return CompilerType();
  return runtime_ct;
}

llvm::Expected<uint32_t>
TypeSystemClike::GetNumChildren(lldb::opaque_compiler_type_t type,
                                bool omit_empty_base_classes,
                                const ExecutionContext *exe_ctx) {
  // Lazily completes the type (and recurses through transparent
  // pointers/references), so this needs the write lock.
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return 0;
  return GetNumChildrenImpl(*t, omit_empty_base_classes, exe_ctx);
}

llvm::Expected<uint32_t>
TypeSystemClike::GetNumChildrenImpl(clike::Type &type,
                                    bool omit_empty_base_classes,
                                    const ExecutionContext *exe_ctx) {
  clike::Type *t = type.Desugar();
  // An array's children are its elements.
  if (t->GetArrayElementType()) {
    if (std::optional<uint64_t> n = t->GetNumElements())
      return *n;
    // No static bound: this may be a variable-length array whose length is only
    // known at runtime. Ask the symbol file to resolve it for this frame.
    if (!exe_ctx || t->GetDIEUID() == LLDB_INVALID_UID)
      return 0;
    SymbolFile *sym_file = GetSymbolFile();
    if (!sym_file)
      return 0;
    std::optional<SymbolFile::ArrayInfo> info =
        sym_file->GetDynamicArrayInfoForUID(t->GetDIEUID(), exe_ctx);
    if (!info || info->element_orders.empty())
      return 0;
    return info->element_orders.back().value_or(0);
  }
  // A pointer/reference is transparent when its children are the pointee's
  // members (see Type::GetTransparentChildPointee); otherwise its single child
  // is the dereferenced value -- except for `void *`, which has no pointee to
  // show and therefore no children (a reference can't be to void).
  if (clike::Type *pointee = t->GetPointeeType()) {
    if (clike::Type *transparent = t->GetTransparentChildPointee())
      return GetNumChildrenImpl(*transparent, omit_empty_base_classes, exe_ctx);
    return clike::IsVoid(pointee) ? 0 : 1;
  }
  if (!t->IsAggregate())
    return 0;
  // An ObjC interface with no debug-info ivars is completed from the runtime
  // (into the scratch context); answer from that completed type.
  if (CompilerType rt = GetRuntimeCompletedObjCType(*t, exe_ctx))
    return rt.GetNumChildren(omit_empty_base_classes, exe_ctx);
  CompleteTypeAssumingWriteLocked(type);
  // A type without any definition stays incomplete (see GetCompleteType).
  // Report zero children like TypeSystemClang does for its force-completed
  // records; pointers to such types still report an error in GetChildAtIndex.
  if (!t->IsComplete())
    return 0;
  // Children of a record are its direct base classes followed by its fields.
  // Empty base classes (no data members, recursively) are omitted when
  // requested, matching TypeSystemClang.
  uint32_t num_bases = t->GetNumBaseClasses();
  if (omit_empty_base_classes) {
    auto complete = [this](clike::Type *bt) {
      CompleteTypeAssumingWriteLocked(*bt);
    };
    uint32_t non_empty_bases = 0;
    for (uint32_t i = 0; i < num_bases; ++i) {
      if (t->GetBaseClassAtIndex(i)->GetType().Get().HasFields(complete))
        ++non_empty_bases;
    }
    num_bases = non_empty_bases;
  }
  return num_bases + t->GetNumFields();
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
  return t && IsPromotableIntegerTypeImpl(*t);
}

bool TypeSystemClike::IsPromotableIntegerTypeImpl(const clike::Type &t) {
  // Follows C++ [conv.prom]: integer types with a conversion rank less than
  // int, plus bool/character/unscoped-enum types, promote to int/unsigned int.
  return t.Desugar()->IsPromotableInteger();
}

/// Whether an `int` of \p int_bits bits can represent all enumerators of
/// \p enum_type, whose underlying type is \p integer_type.
static bool EnumeratorsFitInInt(const clike::Type &enum_type,
                                const clike::Type &integer_type,
                                unsigned int_bits) {
  const bool enum_signed = integer_type.GetEncoding() == lldb::eEncodingSint;
  // int can represent [-2^(n-1), 2^(n-1) - 1].
  return llvm::all_of(
      enum_type.GetEnumerators(), [&](const clike::Enumerator &e) {
        const llvm::APInt &v = e.GetValue();
        return enum_signed ? v.isSignedIntN(int_bits) : v.isIntN(int_bits - 1);
      });
}

CompilerType
TypeSystemClike::GetPromotedIntegerType(lldb::opaque_compiler_type_t type) {
  // GetBasicTypeFromASTAssumingWriteLocked needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt || !IsPromotableIntegerTypeImpl(*tt))
    return CompilerType();

  CompilerType int_type =
      GetBasicTypeFromASTAssumingWriteLocked(lldb::eBasicTypeInt);
  std::optional<uint64_t> int_size =
      GetClikeType(int_type.GetOpaqueQualType())->GetByteSize();

  // Like Clang, promote an unscoped enum without fixed underlying type to int,
  // or to unsigned int if int can't represent all enumerator values,
  // regardless of the signedness of the DWARF underlying type.
  const clike::Type *enum_type = Desugar(tt.get());
  if (clike::Type *enum_integer_type = enum_type->GetEnumerationIntegerType()) {
    if (int_size &&
        !EnumeratorsFitInInt(*enum_type, *enum_integer_type, *int_size * 8))
      return GetBasicTypeFromASTAssumingWriteLocked(
          lldb::eBasicTypeUnsignedInt);
    return int_type;
  }

  // The result of integer promotion is `int` if int can represent all values
  // of the source type, otherwise `unsigned int`. Compare byte sizes and
  // signedness against int.
  std::optional<uint64_t> src_size = tt.get()->GetByteSize();

  bool is_signed = false;
  bool src_is_integer = IsIntegerTypeImpl(*tt, is_signed);

  if (src_size && int_size && *src_size >= *int_size && src_is_integer &&
      !is_signed) {
    // An unsigned source that is at least as wide as int cannot be represented
    // by int; promote to unsigned int instead.
    return GetBasicTypeFromASTAssumingWriteLocked(lldb::eBasicTypeUnsignedInt);
  }
  return int_type;
}

uint32_t TypeSystemClike::GetNumFields(lldb::opaque_compiler_type_t type) {
  // Lazily completes the type, so this needs the write lock.
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return 0;
  CompleteTypeAssumingWriteLocked(*t);
  // A pointer to an ObjC interface answers field queries as the interface
  // itself would (an ObjC object is only ever accessed through a pointer).
  return GetObjCBaseClassBearingType(*t).GetNumFields();
}

CompilerType TypeSystemClike::GetFieldAtIndex(lldb::opaque_compiler_type_t type,
                                              size_t idx, std::string &name,
                                              uint64_t *bit_offset_ptr,
                                              uint32_t *bitfield_bit_size_ptr,
                                              bool *is_bitfield_ptr) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  CompleteTypeAssumingWriteLocked(*t);
  const Field *field = GetObjCBaseClassBearingType(*t).GetFieldAtIndex(idx);
  if (!field)
    return CompilerType();
  name = field->GetName().GetName().str();
  if (bit_offset_ptr) {
    *bit_offset_ptr = field->GetByteOffset() * 8;
    if (field->IsBitfield())
      *bit_offset_ptr += field->GetBitfieldBitOffset();
  }
  if (bitfield_bit_size_ptr)
    *bitfield_bit_size_ptr =
        field->IsBitfield() ? field->GetBitfieldBitSize() : 0;
  if (is_bitfield_ptr)
    *is_bitfield_ptr = field->IsBitfield();
  return GetCompilerType(&field->GetType().Get());
}

CompilerDecl
TypeSystemClike::GetStaticFieldWithName(lldb::opaque_compiler_type_t type,
                                        llvm::StringRef name) {
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return CompilerDecl();
  CompleteTypeAssumingWriteLocked(*tt);
  const clike::Type *record = Desugar(tt.get());
  for (uint32_t i = 0, n = record->GetNumStaticDataMembers(); i < n; ++i) {
    const clike::StaticDataMember *member =
        record->GetStaticDataMemberAtIndex(i);
    if (member->name.GetName() == name)
      return CompilerDecl(
          this, const_cast<clike::Decl *>(m_context.GetOrCreateDecl(member)));
  }
  return CompilerDecl();
}

clike::Type &TypeSystemClike::GetObjCBaseClassBearingType(clike::Type &type) {
  clike::Type &t = *type.Desugar();
  // An Objective-C object is always handled through a pointer (`Foo *`), so a
  // pointer to an ObjC interface answers base-class queries as the interface
  // `Foo` itself would. This does not apply to ordinary C++ pointers.
  if (t.IsPointer()) {
    clike::Type &pointee = *t.GetPointeeType();
    if (pointee.Desugar()->IsObjCInterface())
      return CompleteTypeAssumingWriteLocked(pointee);
  }
  return t;
}

uint32_t
TypeSystemClike::GetNumDirectBaseClasses(lldb::opaque_compiler_type_t type) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return 0;
  CompleteTypeAssumingWriteLocked(*t);
  return GetObjCBaseClassBearingType(*t).GetNumBaseClasses();
}

uint32_t
TypeSystemClike::GetNumVirtualBaseClasses(lldb::opaque_compiler_type_t type) {
  return 0;
}

bool TypeSystemClike::IsAnonymousType(lldb::opaque_compiler_type_t type) {
  SharedLockedType t = GetTypeForRead(type);
  if (!t)
    return false;
  // An anonymous struct/union (an unnamed record embedded as an unnamed member
  // of its parent) is marked as such by the DWARF parser. Look through sugar,
  // matching TypeSystemClang's RemoveWrappingTypes.
  return Desugar(t.get())->IsAnonymousStructOrUnion();
}

CompilerType TypeSystemClike::GetDirectBaseClassAtIndex(
    lldb::opaque_compiler_type_t type, size_t idx, uint32_t *bit_offset_ptr) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  CompleteTypeAssumingWriteLocked(*t);
  const clike::BaseClass *base =
      GetObjCBaseClassBearingType(*t).GetBaseClassAtIndex(idx);
  if (!base)
    return CompilerType();
  if (bit_offset_ptr)
    *bit_offset_ptr = base->GetByteOffset() * 8;
  return GetCompilerType(&base->GetType().Get());
}

CompilerType TypeSystemClike::GetVirtualBaseClassAtIndex(
    lldb::opaque_compiler_type_t type, size_t idx, uint32_t *bit_offset_ptr) {
  return CompilerType();
}

llvm::Expected<CompilerType> TypeSystemClike::GetDereferencedType(
    lldb::opaque_compiler_type_t type, ExecutionContext *exe_ctx,
    std::string &deref_name, uint32_t &deref_byte_size,
    int32_t &deref_byte_offset, ValueObject *valobj, uint64_t &language_flags) {
  // Only pointers, references and arrays can be dereferenced.
  if (!IsPointerOrReferenceType(type, nullptr) &&
      !IsArrayType(type, nullptr, nullptr, nullptr))
    return llvm::createStringError("not a pointer, reference or array type");

  // A `void *` cannot be dereferenced. Report a specific error (matching
  // TypeSystemClang) rather than falling through to a zero-sized child, which
  // would surface a generic "dereference failed" message.
  if (IsPointerType(type, nullptr) && GetPointeeType(type).IsVoidType())
    return llvm::createStringError("cannot dereference void *");

  // The dereferenced value is child 0. Ask for it non-transparently so a
  // pointer-to-aggregate yields the pointee itself rather than its members.
  llvm::Expected<ChildTypeInfo> child =
      GetChildAtIndex(type, exe_ctx, /*idx=*/0, /*transparent_pointers=*/false,
                      /*omit_empty_base_classes=*/true,
                      /*ignore_array_bounds=*/false, valobj);
  if (!child)
    return child.takeError();
  deref_name = child->name;
  deref_byte_size = child->byte_size;
  deref_byte_offset = child->byte_offset;
  language_flags = child->language_flags;
  return child->type;
}

llvm::Expected<ChildTypeInfo> TypeSystemClike::GetChildAtIndex(
    lldb::opaque_compiler_type_t type, ExecutionContext *exe_ctx, size_t idx,
    bool transparent_pointers, bool omit_empty_base_classes,
    bool ignore_array_bounds, ValueObject *valobj) {
  // Lazily completes the type (and recurses through transparent
  // pointers/references), so this needs the write lock.
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return ChildTypeInfo();
  return GetChildAtIndexImpl(*t, exe_ctx, idx, transparent_pointers,
                             omit_empty_base_classes, ignore_array_bounds,
                             valobj);
}

llvm::Expected<ChildTypeInfo> TypeSystemClike::GetChildAtIndexImpl(
    clike::Type &type, ExecutionContext *exe_ctx, size_t idx,
    bool transparent_pointers, bool omit_empty_base_classes,
    bool ignore_array_bounds, ValueObject *valobj) {
  CompleteTypeAssumingWriteLocked(type);
  clike::Type *t = type.Desugar();

  // Array elements: child N is the element at offset N * element_size.
  if (clike::Type *element_type = t->GetArrayElementType()) {
    if (!ignore_array_bounds) {
      std::optional<uint64_t> num_elements = t->GetNumElements();
      if (num_elements && idx >= *num_elements)
        return ChildTypeInfo();
    }
    ChildTypeInfo child;
    child.name = llvm::formatv("[{0}]", idx).str();
    if (std::optional<uint64_t> byte_size = element_type->GetByteSize()) {
      child.byte_size = *byte_size;
      child.byte_offset = idx * *byte_size;
    }
    child.type = GetCompilerType(element_type);
    return child;
  }

  if (t->IsPointer())
    return GetPointerChild(*t, exe_ctx, idx, transparent_pointers,
                           omit_empty_base_classes, ignore_array_bounds,
                           valobj);

  if (t->IsReference())
    return GetReferenceChild(*t, exe_ctx, idx, transparent_pointers,
                             omit_empty_base_classes, ignore_array_bounds,
                             valobj);

  // An ObjC interface with no debug-info ivars is completed from the runtime
  // (into the scratch context); resolve children against that completed type.
  if (CompilerType rt = GetRuntimeCompletedObjCType(*t, exe_ctx))
    return rt.GetChildAtIndex(exe_ctx, idx, transparent_pointers,
                              omit_empty_base_classes, ignore_array_bounds,
                              valobj);

  // Children are laid out as the direct base classes followed by the fields.
  // When omit_empty_base_classes is set, empty base classes (no data members,
  // recursively) are skipped and do not consume a child index, matching
  // TypeSystemClang.
  auto complete = [this](clike::Type *bt) {
    CompleteTypeAssumingWriteLocked(*bt);
  };
  uint32_t total_bases = t->GetNumBaseClasses();
  uint32_t visible_base_idx = 0;
  for (uint32_t i = 0; i < total_bases; ++i) {
    const clike::BaseClass *base = t->GetBaseClassAtIndex(i);
    if (omit_empty_base_classes && !base->GetType().Get().HasFields(complete))
      continue;
    if (visible_base_idx == idx)
      return GetBaseClassChild(*t, *base, valobj);
    ++visible_base_idx;
  }

  const Field *field = t->GetFieldAtIndex(idx - visible_base_idx);
  if (!field)
    return ChildTypeInfo();
  return GetFieldChild(*t, *field, exe_ctx);
}

/// A reference is transparent, just like a pointer: expanding it either shows
/// the referenced aggregate's members or the single referenced value.
llvm::Expected<ChildTypeInfo> TypeSystemClike::GetReferenceChild(
    clike::Type &t, ExecutionContext *exe_ctx, size_t idx,
    bool transparent_pointers, bool omit_empty_base_classes,
    bool ignore_array_bounds, ValueObject *valobj) {
  clike::Type &pointee = *t.GetPointeeType();

  // As with pointers, only expand an already-complete referent transparently
  // so that merely inspecting the reference doesn't force its completion.
  if (transparent_pointers && t.GetTransparentChildPointee()) {
    llvm::Expected<ChildTypeInfo> pointee_child = GetChildAtIndexImpl(
        pointee, exe_ctx, idx, transparent_pointers, omit_empty_base_classes,
        ignore_array_bounds, valobj);
    if (pointee_child)
      pointee_child->is_deref_of_parent = false;
    return pointee_child;
  }

  if (idx != 0)
    return ChildTypeInfo();
  ChildTypeInfo child;
  child.is_deref_of_parent = true;
  llvm::StringRef parent_name = valobj ? valobj->GetName() : "";
  if (!parent_name.empty()) {
    child.name.assign(1, '&');
    child.name += parent_name;
  }
  // As for pointers, materializing the referent forces its completion.
  CompleteTypeAssumingWriteLocked(pointee);
  if (std::optional<uint64_t> byte_size = pointee.GetByteSize())
    child.byte_size = *byte_size;
  child.type = GetCompilerType(&pointee);
  return child;
}

ChildTypeInfo TypeSystemClike::GetBaseClassChild(clike::Type &t,
                                                 const clike::BaseClass &base,
                                                 ValueObject *valobj) {
  ChildTypeInfo child;
  child.name = GetTypeNameAssumingWriteLocked(base.GetType().Get(),
                                              /*BaseOnly=*/false);
  child.byte_offset = base.GetByteOffset();
  // A virtual base has no constant offset, so read it from the live object's
  // vtable when possible. Otherwise fall back to byte_offset.
  if (base.IsVirtual()) {
    // ReadVirtualBaseOffset queries `valobj` and may build a Clang AST, both of
    // which call back into our locking API, so release the lock around it.
    // `t` and `base` stay valid as a completed record's bases never change.
    m_mutex.unlock();
    std::optional<int64_t> vbase_off =
        ReadVirtualBaseOffset(*this, t, base, valobj);
    m_mutex.lock();
    if (vbase_off)
      child.byte_offset = *vbase_off;
  }
  if (std::optional<uint64_t> byte_size = base.GetType().Get().GetByteSize())
    child.byte_size = *byte_size;
  child.is_base_class = true;
  child.type = GetCompilerType(&base.GetType().Get());
  return child;
}

// Lays out the ivars like clang's non-fragile Objective-C ABI does: after the
// superclass's instance, each at its natural alignment.
std::optional<uint64_t>
TypeSystemClike::GetObjCIvarByteOffsetFromLayout(clike::Type &t,
                                                 const Field &field) {
  uint64_t offset = 0;
  if (const clike::BaseClass *super = t.GetBaseClassAtIndex(0)) {
    clike::Type &super_type = super->GetType().Get();
    CompleteTypeAssumingWriteLocked(super_type);
    std::optional<uint64_t> super_size = super_type.Desugar()->GetByteSize();
    if (!super_size)
      return std::nullopt;
    offset = *super_size;
  }
  for (uint32_t i = 0, e = t.GetNumFields(); i != e; ++i) {
    const Field *ivar = t.GetFieldAtIndex(i);
    if (ivar->IsBitfield())
      return std::nullopt;
    clike::Type &ivar_type = ivar->GetType().Get();
    CompleteForAlignmentAssumingWriteLocked(ivar_type);
    std::optional<uint64_t> size = ivar_type.Desugar()->GetByteSize();
    std::optional<uint64_t> align = ivar_type.Desugar()->GetAlignmentInBits();
    if (!size || !align)
      return std::nullopt;
    offset = llvm::alignTo(offset, std::max<uint64_t>(*align / 8, 1));
    if (ivar == &field)
      return offset;
    offset += *size;
  }
  return std::nullopt;
}

ChildTypeInfo TypeSystemClike::GetFieldChild(clike::Type &t, const Field &field,
                                             ExecutionContext *exe_ctx) {
  ChildTypeInfo child;
  child.name = field.GetName().GetName().str();
  child.byte_offset = field.GetByteOffset();
  // An Objective-C ivar's byte offset is not reliably encoded in DWARF (the
  // compiler emits 0 for every ivar); the authoritative offset lives in the
  // ObjC runtime's `OBJC_IVAR_$_Class.ivar` symbols. Resolve it against the
  // live process when possible. Otherwise recompute the compiler's layout.
  if (t.IsObjCInterface()) {
    std::optional<uint64_t> ivar_offset;
    Process *process = exe_ctx ? exe_ctx->GetProcessPtr() : nullptr;
    if (ObjCLanguageRuntime *objc_runtime =
            process ? ObjCLanguageRuntime::Get(*process) : nullptr) {
      CompilerType parent_type = GetCompilerType(&t);
      size_t runtime_offset = objc_runtime->GetByteOffsetForIvar(
          parent_type, field.GetName().GetName().str().c_str());
      if (runtime_offset != static_cast<size_t>(LLDB_INVALID_IVAR_OFFSET))
        ivar_offset = runtime_offset;
    }
    if (!ivar_offset && child.byte_offset == 0)
      ivar_offset = GetObjCIvarByteOffsetFromLayout(t, field);
    if (ivar_offset)
      child.byte_offset = *ivar_offset;
  }
  if (std::optional<uint64_t> byte_size = field.GetType().Get().GetByteSize())
    child.byte_size = *byte_size;
  if (field.IsBitfield()) {
    child.bitfield_bit_size = field.GetBitfieldBitSize();
    child.bitfield_bit_offset = field.GetBitfieldBitOffset();
  }
  child.type = GetCompilerType(&field.GetType().Get());
  return child;
}

/// Like in TypeSystemClang, a transparent access to a pointer to a complete
/// aggregate yields the pointee's members. Otherwise child 0 is the
/// dereferenced value.
llvm::Expected<ChildTypeInfo> TypeSystemClike::GetPointerChild(
    clike::Type &t, ExecutionContext *exe_ctx, size_t idx,
    bool transparent_pointers, bool omit_empty_base_classes,
    bool ignore_array_bounds, ValueObject *valobj) {
  clike::Type &pointee = *t.GetPointeeType();
  if (clike::IsVoid(&pointee))
    return ChildTypeInfo(); // Can't dereference `void *`.

  // An ObjC interface pointee is transparent even while incomplete (see
  // PointerType::GetTransparentChildPointee), so complete it first to have its
  // ivars available.
  if (pointee.Desugar()->IsObjCInterface())
    CompleteTypeAssumingWriteLocked(pointee);
  if (transparent_pointers && t.GetTransparentChildPointee()) {
    llvm::Expected<ChildTypeInfo> pointee_child = GetChildAtIndexImpl(
        pointee, exe_ctx, idx, transparent_pointers, omit_empty_base_classes,
        ignore_array_bounds, valobj);
    if (pointee_child)
      pointee_child->is_deref_of_parent = false;
    return pointee_child;
  }

  if (idx != 0)
    return ChildTypeInfo();
  ChildTypeInfo child;
  child.is_deref_of_parent = true;
  llvm::StringRef parent_name = valobj ? valobj->GetName() : "";
  if (!parent_name.empty()) {
    child.name.assign(1, '*');
    child.name += parent_name;
  }
  // Dereferencing yields the pointee by value, so it must be complete now
  // (this is the explicit access that is allowed to force completion of an
  // otherwise-lazy pointee).
  CompleteTypeAssumingWriteLocked(pointee);
  clike::Type &desugared_pointee = *pointee.Desugar();
  // As in GetBitSize, prefer the runtime's size for an ObjC class, as its
  // DWARF size may be missing and the pointee would look incomplete.
  std::optional<uint64_t> byte_size;
  if (desugared_pointee.IsObjCInterface() && exe_ctx)
    byte_size = GetObjCRuntimeInstanceByteSize(desugared_pointee,
                                               exe_ctx->GetProcessPtr());
  if (!byte_size)
    byte_size = pointee.GetByteSize();
  if (!byte_size)
    return llvm::createStringError(
        "incomplete type \"" + GetDisplayTypeNameAssumingWriteLocked(pointee) +
        "\"");
  child.byte_size = *byte_size;
  child.type = GetCompilerType(&pointee);
  return child;
}

llvm::Expected<uint32_t>
TypeSystemClike::GetIndexOfChildWithName(lldb::opaque_compiler_type_t type,
                                         llvm::StringRef name,
                                         bool omit_empty_base_classes) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return llvm::createStringError("invalid type");
  return GetIndexOfChildWithNameImpl(*t, name, omit_empty_base_classes);
}

llvm::Expected<uint32_t> TypeSystemClike::GetIndexOfChildWithNameImpl(
    clike::Type &type, llvm::StringRef name, bool omit_empty_base_classes) {
  CompleteTypeAssumingWriteLocked(type);
  clike::Type *t = type.Desugar();
  // See GetIndexOfChildMemberWithNameImpl: redirect an ObjC interface whose
  // ivars come from the runtime (e.g. a hidden ivar in a stripped image) to the
  // runtime-completed scratch type so a by-name lookup finds it.
  if (CompilerType rt = GetRuntimeCompletedObjCType(*t, /*exe_ctx=*/nullptr))
    return rt.GetTypeSystem()->GetIndexOfChildWithName(
        rt.GetOpaqueQualType(), name, omit_empty_base_classes);
  // A pointer/reference is transparent for named lookups (mirroring
  // TypeSystemClang): its named children are the aggregate pointee's members,
  // so forward the lookup. A pointer to a non-aggregate has only its (unnamed)
  // deref child, so no named member is directly addressable.
  if (t->GetPointeeType()) {
    if (clike::Type *pointee = t->GetNamedMemberPointee())
      return GetIndexOfChildWithNameImpl(*pointee, name,
                                         omit_empty_base_classes);
    return llvm::createStringError(
        "TypeSystemClike::GetIndexOfChildWithName: no such child");
  }
  // Base classes are the first children (empty ones omitted when requested,
  // matching GetChildAtIndex); match them by their type name.
  auto complete = [this](clike::Type *bt) {
    CompleteTypeAssumingWriteLocked(*bt);
  };
  uint32_t total_bases = t->GetNumBaseClasses();
  uint32_t visible_base_idx = 0;
  for (uint32_t i = 0; i < total_bases; ++i) {
    const clike::BaseClass *base = t->GetBaseClassAtIndex(i);
    if (omit_empty_base_classes && !base->GetType().Get().HasFields(complete))
      continue;
    if (GetTypeNameAssumingWriteLocked(base->GetType().Get(),
                                       /*BaseOnly=*/false) == name)
      return visible_base_idx;
    ++visible_base_idx;
  }
  // Fields follow the base classes.
  for (uint32_t i = 0, e = t->GetNumFields(); i < e; ++i) {
    if (t->GetFieldAtIndex(i)->GetName().GetName() == name)
      return visible_base_idx + i;
  }
  return llvm::createStringError(
      "TypeSystemClike::GetIndexOfChildWithName: no such child");
}

size_t TypeSystemClike::GetIndexOfChildMemberWithName(
    lldb::opaque_compiler_type_t type, llvm::StringRef name,
    bool omit_empty_base_classes, std::vector<uint32_t> &child_indexes) {
  // Lazily completes the type, so this needs the write lock. The record the
  // lookup starts from is allowed to transparently search its anonymous
  // (unnamed union/struct) fields; recursion into base classes is not (see
  // GetIndexOfChildMemberWithNameImpl).
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return 0;
  return GetIndexOfChildMemberWithNameImpl(*t, name, omit_empty_base_classes,
                                           /*descend_anon_fields=*/true,
                                           child_indexes);
}

size_t TypeSystemClike::GetIndexOfChildMemberWithNameImpl(
    clike::Type &type, llvm::StringRef name, bool omit_empty_base_classes,
    bool descend_anon_fields, std::vector<uint32_t> &child_indexes) {
  CompleteTypeAssumingWriteLocked(type);
  clike::Type *t = type.Desugar();
  // Like GetNumChildren/GetChildAtIndex, redirect to the runtime-completed
  // ObjC type so indices match the child layout. There is no exe_ctx here, so
  // this uses the last seen process.
  if (CompilerType rt = GetRuntimeCompletedObjCType(*t, /*exe_ctx=*/nullptr))
    return rt.GetTypeSystem()->GetIndexOfChildMemberWithName(
        rt.GetOpaqueQualType(), name, omit_empty_base_classes, child_indexes);
  // Pointers and references forward the lookup to their pointee. A pointer is
  // transparent (see GetNumChildren), so no index-0 deref step is pushed.
  if (t->GetPointeeType()) {
    clike::Type *pointee = t->GetNamedMemberPointee();
    if (!pointee)
      return 0;
    return GetIndexOfChildMemberWithNameImpl(
        *pointee, name, omit_empty_base_classes, /*descend_anon_fields=*/true,
        child_indexes);
  }
  // Compute the number of visible base classes (empty ones omitted when
  // requested), since fields are laid out after them and their child indices
  // must match GetChildAtIndex.
  auto complete = [this](clike::Type *bt) {
    CompleteTypeAssumingWriteLocked(*bt);
  };
  uint32_t total_bases = t->GetNumBaseClasses();
  auto base_is_visible = [&](const clike::BaseClass *base) {
    return !omit_empty_base_classes ||
           base->GetType().Get().HasFields(complete);
  };
  uint32_t num_visible_bases = 0;
  for (uint32_t i = 0; i < total_bases; ++i)
    if (base_is_visible(t->GetBaseClassAtIndex(i)))
      ++num_visible_bases;

  // Fields follow the base classes. Unnamed fields are anonymous
  // structs/unions whose members are searched if `descend_anon_fields` is set.
  for (uint32_t i = 0, e = t->GetNumFields(); i < e; ++i) {
    const Field *field = t->GetFieldAtIndex(i);
    llvm::StringRef field_name = field->GetName().GetName();
    if (field_name == name) {
      child_indexes.push_back(num_visible_bases + i);
      return child_indexes.size();
    }
    if (descend_anon_fields && field_name.empty()) {
      std::vector<uint32_t> save_indices = child_indexes;
      child_indexes.push_back(num_visible_bases + i);
      // An anonymous field of the starting record still injects the members of
      // *its* anonymous fields, so keep descending transparently through it.
      if (GetIndexOfChildMemberWithNameImpl(
              field->GetType().Get(), name, omit_empty_base_classes,
              /*descend_anon_fields=*/true, child_indexes))
        return child_indexes.size();
      child_indexes = std::move(save_indices);
    }
  }

  // Otherwise search the base classes, whose child index is their visible
  // position. Their anonymous fields are not searched.
  uint32_t visible_base_idx = 0;
  for (uint32_t i = 0; i < total_bases; ++i) {
    const clike::BaseClass *base = t->GetBaseClassAtIndex(i);
    if (!base_is_visible(base))
      continue;
    std::vector<uint32_t> save_indices = child_indexes;
    child_indexes.push_back(visible_base_idx);
    if (GetIndexOfChildMemberWithNameImpl(
            base->GetType().Get(), name, omit_empty_base_classes,
            /*descend_anon_fields=*/false, child_indexes))
      return child_indexes.size();
    child_indexes = std::move(save_indices);
    ++visible_base_idx;
  }
  return 0;
}

#ifndef NDEBUG
LLVM_DUMP_METHOD void
TypeSystemClike::dump(lldb::opaque_compiler_type_t type) const {}
#endif

/// Render an enum value as an enumerator name when it matches one exactly. For
/// a "bitfield/flag" enum (every enumerator is a single bit or a union of
/// previously-seen bits) a combined value is decomposed into `A | B`. Mirrors
/// TypeSystemClang's DumpEnumValue.
static bool DumpEnumValue(const clike::Type &enum_type, Stream &s,
                          const DataExtractor &data, lldb::offset_t byte_offset,
                          size_t byte_size, uint32_t bitfield_bit_offset,
                          uint32_t bitfield_bit_size) {
  const bool is_signed = enum_type.GetEnumerationIntegerType()->GetEncoding() ==
                         lldb::eEncodingSint;
  const unsigned bit_width = byte_size * 8;
  Scalar scalar;
  if (!byte_size ||
      scalar
          .SetValueFromData(
              DataExtractor(data, byte_offset, byte_size),
              is_signed ? lldb::eEncodingSint : lldb::eEncodingUint, byte_size)
          .Fail())
    return false;
  llvm::APInt value = scalar.GetAPSInt();
  // The unsigned bits are used for flags; the (sign-extended if signed) value
  // for matching enumerators and printing numerically.
  llvm::APInt uvalue = value;
  if (bitfield_bit_size) {
    unsigned lsb = data.GetByteOrder() == lldb::eByteOrderBig
                       ? bit_width - bitfield_bit_offset - bitfield_bit_size
                       : bitfield_bit_offset;
    llvm::APInt bits = value.lshr(lsb).trunc(bitfield_bit_size);
    uvalue = bits.zext(bit_width);
    value = is_signed ? bits.sext(bit_width) : uvalue;
  }

  bool can_be_bitfield = true;
  llvm::APInt covered_bits(bit_width, 0);
  int num_enumerators = 0;

  // Look for an exact match while applying the bitfield heuristic: an enum is
  // likely a flag set if every enumerator is a single bit or a superset of the
  // bits seen so far.
  llvm::ArrayRef<clike::Enumerator> enumerators = enum_type.GetEnumerators();
  if (enumerators.empty())
    can_be_bitfield = false;
  auto get_bits = [&](const clike::Enumerator &e) {
    return llvm::APSInt(e.GetValue(), !is_signed).extOrTrunc(bit_width);
  };
  for (const clike::Enumerator &enumerator : enumerators) {
    llvm::APInt val = get_bits(enumerator);
    if (val.popcount() != 1 && !(val & ~covered_bits).isZero())
      can_be_bitfield = false;
    covered_bits |= val;
    ++num_enumerators;
    if (val == value) {
      s.PutCString(enumerator.GetName().GetName());
      return true;
    }
  }

  // No exact match and this isn't a flag enum: print the value numerically.
  if (!can_be_bitfield) {
    s << llvm::toString(value, 10, is_signed);
    return true;
  }

  auto print_hex = [&s](const llvm::APInt &v) {
    s << "0x"
      << llvm::toString(v, 16, /*Signed=*/false,
                        /*formatAsCLiteral=*/false,
                        /*UpperCase=*/false);
  };
  if (uvalue.isZero()) {
    // Flag enum, but the value is 0 and matched no enumerator above.
    print_hex(uvalue);
    return true;
  }

  llvm::APInt remaining_value = uvalue;
  std::vector<std::pair<llvm::APInt, llvm::StringRef>> values;
  values.reserve(num_enumerators);
  for (const clike::Enumerator &enumerator : enumerators) {
    llvm::APInt val = get_bits(enumerator);
    if (!val.isZero())
      values.emplace_back(val, enumerator.GetName().GetName());
  }

  // Sort by descending population count (stably) so that in
  // `enum { A, B, ALL = A|B }` we emit ALL before A/B, and `A | C` keeps the
  // declaration order for equal popcounts.
  llvm::stable_sort(values, [](const auto &a, const auto &b) {
    return a.first.popcount() > b.first.popcount();
  });

  for (const auto &val : values) {
    if ((remaining_value & val.first) != val.first)
      continue;
    remaining_value &= ~val.first;
    s.PutCString(val.second);
    if (!remaining_value.isZero())
      s.PutCString(" | ");
  }

  // Print any bits not covered by an enumerator as hex.
  if (!remaining_value.isZero())
    print_hex(remaining_value);

  return true;
}

bool TypeSystemClike::DumpTypeValue(
    lldb::opaque_compiler_type_t type, Stream &s, lldb::Format format,
    const DataExtractor &data, lldb::offset_t data_offset,
    size_t data_byte_size, uint32_t bitfield_bit_size,
    uint32_t bitfield_bit_offset, ExecutionContextScope *exe_scope) {
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return false;
  const clike::Type *t = Desugar(tt.get());
  // This API is only meant for non-aggregate types.
  if (t->IsAggregate())
    return false;
  if (format == lldb::eFormatDefault)
    format = t->GetFormat();
  // Enumerations: show the enumerator name when possible rather than the raw
  // integer value.
  if (t->GetEnumerationIntegerType()) {
    if (format == lldb::eFormatEnum)
      return DumpEnumValue(*t, s, data, data_offset, data_byte_size,
                           bitfield_bit_offset, bitfield_bit_size);
  }

  // Support larger data types as series of characters.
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

// Append a C declarator ("<type> <name>") for a record member, using array
// declarator syntax (`char padding[0]`) when the member's type is an array so
// the printed definition matches C source form. Assumes the write lock is held.
void TypeSystemClike::AppendMemberDeclAssumingWriteLocked(
    Stream &s, clike::Type &field_type, llvm::StringRef name) {
  std::string dims;
  clike::Type *cur = &field_type;
  while (clike::Type *element = cur->GetArrayElementType()) {
    if (std::optional<uint64_t> n = cur->GetNumElements())
      dims += llvm::formatv("[{0}]", *n).str();
    else
      dims += "[]";
    cur = element;
  }
  std::string base = GetTypeNameAssumingWriteLocked(*cur, /*BaseOnly=*/false);
  s << base;
  if (!name.empty())
    s << " " << name;
  s << dims;
}

// Append a clang-like member-function declaration ("<ret> <name>(<params>)
// <cv-qualifiers> <ref-qualifier>;") for a record's method, mirroring how
// clang::RecordDecl::print renders a CXXMethodDecl. Reuses BuildFunctionName's
// return-type/parameter rendering.
static void AppendMemberFunctionDecl(Stream &s,
                                     const clike::MemberFunction &m) {
  using namespace clike;
  if (m.is_static)
    s << "static ";
  clike::Type &fn = m.type.Get();
  std::string name = m.name.GetName().str();
  if (fn.IsFunction()) {
    s << clike::BuildFunctionName(fn, name);
  } else {
    s << name << "()";
  }
  if (m.is_const)
    s << " const";
  if (m.is_volatile)
    s << " volatile";
  switch (m.ref_qualifier) {
  case RefQualifier::None:
    break;
  case RefQualifier::LValue:
    s << " &";
    break;
  case RefQualifier::RValue:
    s << " &&";
    break;
  }
  s.PutCString(";\n");
}

void TypeSystemClike::DumpTypeDescription(lldb::opaque_compiler_type_t type,
                                          Stream &s,
                                          lldb::DescriptionLevel level) {
  // Lazily completes the type below, so this needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return;
  // Like TypeSystemClang, a typedef only prints "typedef <name>". This is
  // checked before desugaring, unlike the cases below.
  if (tt->GetTypedefedType()) {
    s.PutCString("typedef ");
    s.PutCString(GetTypeNameAssumingWriteLocked(*tt, /*BaseOnly=*/true));
    return;
  }
  clike::Type *t = Desugar(tt.get());

  if (clike::Type *enum_integer_type = t->GetEnumerationIntegerType()) {
    // Scoped enums (`enum class`) print their tag so the definition matches C++
    // source form. The class/struct distinction is not modeled, so scoped enums
    // always use `class` (clang's default spelling).
    const char *scope = t->IsScopedEnumeration() ? " class" : "";
    s.Printf("enum%s %s {\n", scope,
             GetTypeNameAssumingWriteLocked(*t, /*BaseOnly=*/false).c_str());
    const bool is_signed =
        enum_integer_type->GetEncoding() == lldb::eEncodingSint;
    for (const clike::Enumerator &e : t->GetEnumerators()) {
      llvm::SmallString<40> value;
      e.GetValue().toString(value, /*Radix=*/10, is_signed);
      s.Printf("    %s = %s,\n", e.GetName().GetName().str().c_str(),
               value.c_str());
    }
    s.PutCString("}");
    return;
  }

  if (t->IsObjCInterface()) {
    CompleteTypeAssumingWriteLocked(*t);
    // An ObjC interface is a RecordType (ivars modeled as fields, superclass
    // as its one base class), but its source-level spelling is `@interface`,
    // not `struct`/`class` -- dump it separately from the generic RecordType
    // branch below (which it would otherwise also match).
    s.Printf("@interface %s",
             GetTypeNameAssumingWriteLocked(*t, /*BaseOnly=*/true).c_str());
    if (const clike::BaseClass *super = t->GetBaseClassAtIndex(0))
      s.Printf(" : %s", GetTypeNameAssumingWriteLocked(super->GetType().Get(),
                                                       /*BaseOnly=*/true)
                            .c_str());
    s.PutCString(" {\n");
    for (uint32_t i = 0, e = t->GetNumFields(); i != e; ++i) {
      const clike::Field *field = t->GetFieldAtIndex(i);
      s.PutCString("    ");
      AppendMemberDeclAssumingWriteLocked(s, field->GetType().Get(),
                                          field->GetName().GetName());
      s.PutCString(";\n");
    }
    s.PutCString("}\n");
    CompleteMemberFunctionsAssumingWriteLocked(*t);
    for (uint32_t i = 0, e = t->GetNumObjCMethods(); i != e; ++i) {
      if (const clike::ObjCMethod *m = t->GetObjCMethodAtIndex(i))
        s.Printf("%s;\n", m->name.GetName().str().c_str());
    }
    return;
  }

  if (t->IsRecord()) {
    CompleteTypeAssumingWriteLocked(*t);
    // The source-spelling keyword (which doesn't affect layout) is tracked via
    // IsClassKeyword().
    const char *tag =
        t->IsUnion() ? "union" : (t->IsClassKeyword() ? "class" : "struct");
    // This dump context matches clang's printer, which uses the bare
    // (unqualified) tag name here, not the fully-qualified name.
    s.Printf("%s %s {\n", tag,
             GetTypeNameAssumingWriteLocked(*t, /*BaseOnly=*/true).c_str());
    for (uint32_t i = 0, e = t->GetNumFields(); i != e; ++i) {
      const clike::Field *field = t->GetFieldAtIndex(i);
      s.PutCString("    ");
      AppendMemberDeclAssumingWriteLocked(s, field->GetType().Get(),
                                          field->GetName().GetName());
      if (field->IsBitfield())
        s.Printf(" : %u", field->GetBitfieldBitSize());
      s.PutCString(";\n");
    }
    CompleteMemberFunctionsAssumingWriteLocked(*t);
    for (uint32_t i = 0, e = t->GetNumMemberFunctions(); i != e; ++i) {
      s.PutCString("    ");
      AppendMemberFunctionDecl(s, *t->GetMemberFunctionAtIndex(i));
    }
    s.PutCString("}");
    return;
  }

  // The current type description is just type type name.
  std::string name = GetTypeNameAssumingWriteLocked(*t, /*BaseOnly=*/false);
  if (!name.empty())
    s.PutCString(name);
}

void TypeSystemClike::Dump(llvm::raw_ostream &output, llvm::StringRef filter,
                           bool show_color) {
  // Collect every record type this system has produced and hand them to the
  // Clang-AST synthesizer (which lives in the expression-parser plugin, since
  // TypeSystem/Clike must not depend on the clang AST) to build and print a
  // throwaway clang AST.
  std::vector<CompilerType> records;
  {
    // Scoped so the read lock is released before DumpRecords, which calls
    // back into this instance's own (locking) public API per record.
    auto read_lock = LockForRead();
    m_context.ForEachRecordType([&](clike::RecordType *record) {
      records.push_back(GetCompilerType(record));
    });
  }
  ClangASTGenerator::DumpRecords(GetTriple(), records, output, filter,
                                 show_color);
}

bool TypeSystemClike::IsRuntimeGeneratedType(
    lldb::opaque_compiler_type_t type) {
  // An Objective-C class's layout (ivar offsets) is provided by the ObjC
  // runtime rather than being fixed by the debug info.
  SharedLockedType t = GetTypeForRead(type);
  return t && Desugar(t.get())->IsObjCInterface();
}

bool TypeSystemClike::IsPointerOrReferenceType(
    lldb::opaque_compiler_type_t type, CompilerType *pointee_type) {
  if (IsPointerType(type, pointee_type))
    return true;
  return IsReferenceType(type, pointee_type, /*is_rvalue=*/nullptr);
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
  CompleteForAlignmentAssumingWriteLocked(*tt);
  return Desugar(tt.get())->GetAlignmentInBits();
}

void TypeSystemClike::CompleteForAlignmentAssumingWriteLocked(
    clike::Type &type) {
  clike::Type *t = type.Desugar();
  while (t->GetArrayElementType())
    t = Desugar(t->GetArrayElementType());
  if (!t->IsRecord())
    return;
  CompleteTypeAssumingWriteLocked(*t);
  for (uint32_t i = 0, e = t->GetNumBaseClasses(); i != e; ++i)
    CompleteForAlignmentAssumingWriteLocked(
        t->GetBaseClassAtIndex(i)->GetType().Get());
  for (uint32_t i = 0, e = t->GetNumFields(); i != e; ++i)
    CompleteForAlignmentAssumingWriteLocked(
        t->GetFieldAtIndex(i)->GetType().Get());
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
  // The Objective-C object/class/selector basic types are not builtins here:
  // they are typedefs over a pointer to an opaque runtime record.
  switch (basic_type) {
  case lldb::eBasicTypeObjCID:
  case lldb::eBasicTypeObjCClass: {
    const bool is_class = basic_type == lldb::eBasicTypeObjCClass;
    clike::Builder builder(*this);
    CompilerType ptr =
        builder.CreatePointerType(clike::CreateOpaqueObjCRecordType(
            builder, is_class ? "objc_class" : "objc_object"));
    return builder.CreateTypedefType(builder.GetGlobalScope(),
                                     is_class ? "Class" : "id", ptr);
  }
  case lldb::eBasicTypeObjCSel: {
    clike::Builder builder(*this);
    CompilerType ptr = builder.CreatePointerType(
        clike::CreateOpaqueObjCRecordType(builder, "objc_selector"));
    return builder.CreateTypedefType(builder.GetGlobalScope(), "SEL", ptr);
  }
  default:
    break;
  }
  // Everything else the type system models is one of the enumerated builtins.
  std::optional<clike::BuiltinKind> kind =
      clike::KnownBuiltinTypes::KindForBasicType(basic_type);
  if (!kind)
    return CompilerType();
  return GetCompilerType(m_context.GetBuiltinType(*kind));
}

CompilerType TypeSystemClike::CreateGenericFunctionPrototype() {
  // Used e.g. by ValueObjectVTable for unknown vtable slots. A variadic
  // function without parameters is the closest to Clang's unprototyped
  // `void ()` that this model can express.
  auto write_lock = LockForWrite();
  clike::Builder builder(*this);
  return builder.CreateFunctionType(builder.GetVoidType(), {},
                                    /*is_variadic=*/true);
}

CompilerType
TypeSystemClike::GetBuiltinTypeForEncodingAndBitSize(lldb::Encoding encoding,
                                                     size_t bit_size) {
  if (encoding == lldb::eEncodingVector) {
    if (!bit_size || bit_size % 8)
      return CompilerType();
    auto write_lock = LockForWrite();
    clike::TypeRef element(
        *m_context.GetBuiltinType(clike::BuiltinKind::UnsignedChar));
    return GetCompilerType(
        &m_context.CreateArrayType(element, bit_size / 8, /*is_vector=*/true));
  }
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
  // Lazily completes the type, so this needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return 0;
  clike::Type *record = Desugar(tt.get());
  if (!record->IsRecord())
    return 0;
  if (!CompleteTypeAssumingWriteLocked(*record).IsComplete())
    return 0;
  uint32_t num_fields = 0;
  clike::Type *base_type = record->GetHomogeneousAggregateBase(num_fields);
  if (!base_type)
    return 0;
  if (base_type_ptr)
    *base_type_ptr = GetCompilerType(base_type);
  return num_fields;
}

bool TypeSystemClike::IsPolymorphicClass(lldb::opaque_compiler_type_t type) {
  // Whether a record is polymorphic is only known after completion, so this
  // needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return false;
  return CompleteTypeAssumingWriteLocked(*tt).IsPolymorphic();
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
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return false;
  const clike::Type *t = Desugar(tt.get());
  if (!t->IsVector())
    return false;
  if (element_type)
    *element_type = GetCompilerType(t->GetArrayElementType());
  if (size) {
    if (std::optional<uint64_t> num = t->GetNumElements())
      *size = *num;
  }
  return true;
}

CompilerType
TypeSystemClike::GetFullyUnqualifiedType(lldb::opaque_compiler_type_t type) {
  // GetFullyUnqualifiedTypeImpl may allocate fresh Pointer/Reference/Array
  // wrapper nodes, so this needs the write lock.
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  return GetCompilerType(&GetFullyUnqualifiedTypeImpl(*t));
}

clike::Type &TypeSystemClike::GetFullyUnqualifiedTypeImpl(clike::Type &type) {
  // Like TypeSystemClang, strip top-level cv-qualifiers and recurse through
  // pointers, references and arrays (`const char *` -> `char *`). Other sugar
  // such as typedefs is preserved.
  // Strip any stacked top-level cv-qualifiers.
  clike::Type &t = *type.StripCVQualifiers();

  clike::Builder builder(*this);
  if (t.IsPointer()) {
    clike::Type &pointee = *t.GetPointeeType();
    clike::Type &stripped = GetFullyUnqualifiedTypeImpl(pointee);
    if (&stripped != &pointee)
      return *static_cast<clike::Type *>(
          builder.CreatePointerType(GetCompilerType(&stripped))
              .GetOpaqueQualType());
    return t;
  }
  if (t.IsReference()) {
    clike::Type &pointee = *t.GetPointeeType();
    clike::Type &stripped = GetFullyUnqualifiedTypeImpl(pointee);
    if (&stripped != &pointee)
      return *static_cast<clike::Type *>(
          builder
              .CreateReferenceType(GetCompilerType(&stripped),
                                   t.IsRValueReference())
              .GetOpaqueQualType());
    return t;
  }
  if (clike::Type *element = t.GetArrayElementType()) {
    clike::Type &stripped = GetFullyUnqualifiedTypeImpl(*element);
    if (&stripped != element)
      return *static_cast<clike::Type *>(
          builder
              .CreateArrayType(GetCompilerType(&stripped), t.GetNumElements())
              .GetOpaqueQualType());
    return t;
  }
  return t;
}

CompilerType
TypeSystemClike::GetNonReferenceType(lldb::opaque_compiler_type_t type) {
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return CompilerType();
  // Desugar like IsReferenceType does, or callers looping on IsReferenceType
  // (e.g. FormatManager::GetPossibleMatches) never terminate for a typedef of
  // a reference. Only the reference itself is peeled, so `const int &` gives
  // `const int`.
  const clike::Type *t = Desugar(tt.get());
  if (t->IsReference())
    return GetCompilerType(t->GetPointeeType());
  return CompilerType(weak_from_this(), type);
}

bool TypeSystemClike::IsReferenceType(lldb::opaque_compiler_type_t type,
                                      CompilerType *pointee_type,
                                      bool *is_rvalue) {
  if (pointee_type)
    pointee_type->Clear();
  if (is_rvalue)
    *is_rvalue = false;
  SharedLockedType tt = GetTypeForRead(type);
  if (!tt)
    return false;
  const clike::Type *ref = Desugar(tt.get());
  if (!ref->IsReference())
    return false;
  if (pointee_type)
    *pointee_type = GetCompilerType(ref->GetPointeeType());
  if (is_rvalue)
    *is_rvalue = ref->IsRValueReference();
  return true;
}

bool TypeSystemClike::IsTemplateType(lldb::opaque_compiler_type_t type) {
  // Template arguments are only populated once the record is completed, so
  // this needs the write lock.
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return false;
  // Like TypeSystemClang, a typedef of an instantiation is not a template.
  clike::Type &t = StripCVAndElaborated(*tt);
  CompleteTypeAssumingWriteLocked(t);
  return t.IsTemplateInstantiation();
}

size_t
TypeSystemClike::GetNumTemplateArguments(lldb::opaque_compiler_type_t type,
                                         bool expand_pack) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return 0;
  CompleteTypeAssumingWriteLocked(*t);
  return Desugar(t.get())->GetNumTemplateArguments();
}

lldb::TemplateArgumentKind
TypeSystemClike::GetTemplateArgumentKind(lldb::opaque_compiler_type_t type,
                                         size_t idx, bool expand_pack) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return lldb::eTemplateArgumentKindNull;
  CompleteTypeAssumingWriteLocked(*t);
  if (const clike::TemplateArgument *arg =
          Desugar(t.get())->GetTemplateArgumentAtIndex(idx))
    return arg->kind;
  return lldb::eTemplateArgumentKindNull;
}

CompilerType
TypeSystemClike::GetTypeTemplateArgument(lldb::opaque_compiler_type_t type,
                                         size_t idx, bool expand_pack) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  CompleteTypeAssumingWriteLocked(*t);
  if (const clike::TemplateArgument *arg =
          Desugar(t.get())->GetTemplateArgumentAtIndex(idx)) {
    if (arg->kind != lldb::eTemplateArgumentKindType)
      return CompilerType();
    // A type argument always names a type -- a `void` argument (e.g.
    // `coroutine_handle<void>`, which DWARF spells by omitting DW_AT_type)
    // names the `void` builtin, so this is never an invalid CompilerType.
    // That matches TypeSystemClang, whose `void` QualType is always valid.
    return GetCompilerType(&arg->type->Get());
  }
  return CompilerType();
}

std::optional<CompilerType::IntegralTemplateArgument>
TypeSystemClike::GetIntegralTemplateArgument(lldb::opaque_compiler_type_t type,
                                             size_t idx, bool expand_pack) {
  LockedType tt = GetTypeForWrite(type);
  if (!tt)
    return std::nullopt;
  CompleteTypeAssumingWriteLocked(*tt);
  const clike::TemplateArgument *arg =
      Desugar(tt.get())->GetTemplateArgumentAtIndex(idx);
  if (!arg || arg->kind != lldb::eTemplateArgumentKindIntegral)
    return std::nullopt;
  // A pointer/reference-typed argument (e.g. `&temp1.member`) has no integral
  // value; report it as absent rather than a bogus scalar.
  if (arg->type && arg->type->Get().GetPointeeType())
    return std::nullopt;

  return CompilerType::IntegralTemplateArgument{
      Scalar(arg->integral_value),
      GetCompilerType(arg->type ? &arg->type->Get() : nullptr)};
}

CompilerType
TypeSystemClike::GetDirectNestedTypeWithName(lldb::opaque_compiler_type_t type,
                                             llvm::StringRef name) {
  LockedType t = GetTypeForWrite(type);
  if (!t)
    return CompilerType();
  CompleteTypeAssumingWriteLocked(*t);
  return GetCompilerType(Desugar(t.get())->GetNestedTypeWithName(name));
}
