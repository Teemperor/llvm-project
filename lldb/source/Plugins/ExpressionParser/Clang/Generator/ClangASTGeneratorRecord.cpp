//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "ClangASTGeneratorInternal.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/TypeMap.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/RecordLayout.h"
#include "clang/Basic/Specifiers.h"

#include <algorithm>

using namespace lldb_private;
namespace ct = clike;

clang::QualType ClangASTGenerator::GenerateTemplateSpecialization(
    TypeSystemClike &ts, ct::RecordType &rec, clang::TagTypeKind kind,
    clang::DeclContext *decl_ctx, llvm::StringRef name,
    llvm::StringRef full_name) {
  ts.GetCompilerType(&rec).GetCompleteType();
  if (!rec.IsTemplateInstantiation())
    return {};
  llvm::StringRef base_name = name.substr(0, name.find('<'));
  // Prefer the std module's specialization, which has the inline member
  // function bodies.
  if (clang::CXXRecordDecl *mod_spec =
          TryGetStdModuleSpecialization(ts, rec, full_name, base_name)) {
    clang::QualType result = m_ast.getCanonicalTagType(mod_spec);
    // Do NOT register a RecordInfo/completion callback for a module decl: its
    // definition comes from the module's ASTReader, not our PopulateRecord.
    // Still record the clike<->clang mapping so repeat lookups and
    // MapClangTypeToClike round-trip.
    m_generated[&rec] = result.getAsOpaquePtr();
    m_reverse[result.getAsOpaquePtr()] = &rec;
    m_type_owner[&rec] = &ts;
    if (!full_name.empty())
      m_records_by_name[full_name] = result.getAsOpaquePtr();
    return result;
  }
  clang::CXXRecordDecl *spec =
      BuildClassTemplateSpecializationDecl(ts, rec, kind, decl_ctx, base_name);
  if (!spec)
    return {};
  clang::QualType result = m_ast.getCanonicalTagType(spec);
  auto info = std::make_unique<RecordInfo>();
  info->ts = &ts;
  info->clike_record = &rec;
  info->clang_decl = spec;
  m_records[spec] = std::move(info);
  m_generated[&rec] = result.getAsOpaquePtr();
  m_reverse[result.getAsOpaquePtr()] = &rec;
  m_type_owner[&rec] = &ts;
  return result;
}

clang::QualType
ClangASTGenerator::GenerateRecordType(TypeSystemClike &ts, ct::RecordType &rec,
                                      clang::DeclContext *decl_ctx,
                                      bool build_template_spec) {
  clang::ASTContext &ast = m_ast;
  clang::QualType result;
  // Records are created as forward declarations and completed on demand (see
  // PopulateRecord). This mirrors lazy DWARF parsing and keeps cycles finite.
  clang::TagTypeKind kind =
      rec.IsUnion() ? clang::TagTypeKind::Union
                    : (rec.IsClassKeyword() ? clang::TagTypeKind::Class
                                            : clang::TagTypeKind::Struct);
  // A class-template instantiation becomes a ClassTemplateSpecializationDecl so
  // template-ids like `TestObj<int>` resolve. That requires completing the
  // record, so only try if its own name component is a template-id. The
  // qualified name keeps the `<...>` even with -gsimple-template-names.
  llvm::StringRef name = unqualifiedName(rec);
  // Unnamed records get no full name so they are never unified by name.
  std::string full_name = rec.IsUnnamed() ? std::string() : rec.GetName();
  llvm::StringRef last_component = full_name;
  if (size_t scope = full_name.rfind("::"); scope != llvm::StringRef::npos)
    last_component = last_component.substr(scope + 2);
  if (build_template_spec &&
      (name.contains('<') || last_component.contains('<'))) {
    clang::QualType spec = GenerateTemplateSpecialization(
        ts, rec, kind, decl_ctx, name, full_name);
    if (!spec.isNull())
      return spec;
  }
  // Unify named records by qualified name, see m_records_by_name.
  if (!full_name.empty()) {
    auto by_name = m_records_by_name.find(full_name);
    if (by_name != m_records_by_name.end()) {
      result = clang::QualType::getFromOpaquePtr(by_name->second);
      m_generated[&rec] = result.getAsOpaquePtr();
      // Do not overwrite m_reverse: leave it pointing at the clike type the
      // decl was first generated for (its RecordInfo drives completion).
      return result;
    }
  }

  auto *decl =
      clang::CXXRecordDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  decl->setTagKind(kind);
  decl->setDeclContext(decl_ctx);
  if (!name.empty())
    decl->setDeclName(&ast.Idents.get(name));
  decl->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, decl);
  // Ask Clang to call back into us (CompleteType) before it needs the
  // definition.
  decl->setHasExternalLexicalStorage(true);
  decl->setHasExternalVisibleStorage(true);

  result = ast.getCanonicalTagType(decl);
  auto info = std::make_unique<RecordInfo>();
  info->ts = &ts;
  info->clike_record = &rec;
  info->clang_decl = decl;
  m_records[decl] = std::move(info);
  if (!full_name.empty())
    m_records_by_name[full_name] = result.getAsOpaquePtr();
  m_generated[&rec] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, rec);
  return result;
}

bool ClangASTGenerator::RedirectToCrossModuleDefinition(TypeSystemClike *&ts,
                                                        ct::RecordType *&rec) {
  if (!m_target)
    return false;
  // Only records with a name can be looked up in another module; an unnamed /
  // expression-local record can't have a matching definition elsewhere.
  if (rec->IsUnnamed())
    return false;
  std::string name = rec->GetName();

  Log *log = GetLog(LLDBLog::Expressions);

  // Search every module of the target for a type with this fully-qualified
  // name. The complete definition may live in a different module than the one
  // this (forward-declared) record was parsed from (e.g. a type declared in a
  // shared library but defined in the main executable).
  TypeResults results;
  TypeQuery query(name, TypeQueryOptions::e_exact_match);
  m_target->GetImages().FindTypes(nullptr, query, results);

  for (const lldb::TypeSP &type_sp : results.GetTypeMap().Types()) {
    if (!type_sp)
      continue;
    CompilerType candidate = type_sp->GetFullCompilerType();
    auto candidate_ts = candidate.GetTypeSystem<TypeSystemClike>();
    if (!candidate_ts)
      continue;
    ct::Type *cand =
        TypeSystemClike::GetClikeType(candidate.GetOpaqueQualType());
    auto *cand_rec = llvm::dyn_cast_or_null<ct::RecordType>(cand);
    if (!cand_rec || cand_rec == rec)
      continue;
    // Ask this candidate's own module to complete it; if it succeeds we have a
    // usable, fully-defined record to read the layout from.
    candidate.GetCompleteType();
    if (!cand_rec->IsComplete())
      continue;
    LLDB_LOG(log,
             "ClangASTGenerator: completing forward-declared record '{0}' "
             "from a cross-module definition",
             name);
    // Remember the complete definition (carrying its own module's TypeSystem)
    // so a result type that maps back to the incomplete record can be sized
    // from it (see ClangTypeConverter::ConvertViaReverseMap).
    m_cross_module_complete[rec] = candidate;
    ts = candidate_ts.get();
    rec = cand_rec;
    return true;
  }
  return false;
}

static bool IsEmptyFieldForLayout(const clang::FieldDecl *fd);

/// Whether a field of type \p qt gets no storage in record lowering. Duplicates
/// CodeGen's private isEmptyRecordForLayout. Such fields are excluded from the
/// overlap checks, as an empty member may share another member's offset.
static bool IsEmptyRecordForLayout(clang::QualType qt) {
  const clang::RecordDecl *rd = qt->getAsRecordDecl();
  if (!rd)
    return false;
  rd = rd->getDefinition();
  if (!rd)
    return false;

  if (const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(rd)) {
    if (cxx->isDynamicClass())
      return false;
    for (const clang::CXXBaseSpecifier &base : cxx->bases())
      if (!IsEmptyRecordForLayout(base.getType()))
        return false;
  }
  for (const clang::FieldDecl *fd : rd->fields())
    if (!IsEmptyFieldForLayout(fd))
      return false;
  return true;
}

static bool IsEmptyFieldForLayout(const clang::FieldDecl *fd) {
  if (fd->isZeroLengthBitField())
    return true;
  if (fd->isUnnamedBitField())
    return false;
  return IsEmptyRecordForLayout(fd->getType());
}

/// The size in bits of \p qt as a potentially-overlapping
/// (`[[no_unique_address]]`) subobject: the larger of its dsize and nvsize.
/// Returns 0 for non-class types.
static uint64_t PotentiallyOverlappingSizeInBits(clang::ASTContext &ast,
                                                 clang::QualType qt) {
  const clang::CXXRecordDecl *rd = qt->getAsCXXRecordDecl();
  if (!rd || !rd->isCompleteDefinition())
    return 0;
  const clang::ASTRecordLayout &layout = ast.getASTRecordLayout(rd);
  return ast.toBits(std::max(layout.getNonVirtualSize(), layout.getDataSize()));
}

/// The bits of storage Clang gives a field of type \p qt. This must be Clang's
/// size, not the DWARF size, as a clang decl is shared by same-named types
/// across modules, which can differ in inconsistent debug info. Falls back to
/// the LLDB size while \p qt is incomplete or still being populated.
static uint64_t FieldStorageSizeInBits(clang::ASTContext &ast,
                                       clang::QualType qt,
                                       const ct::Type &clike_type) {
  if (!qt->isIncompleteType() && !qt->isDependentType())
    return ast.toBits(ast.getTypeSizeInChars(qt));
  return clike_type.GetByteSize().value_or(0) * 8;
}

/// State carried from one member of a record to the next while PopulateRecord
/// adds them.
struct ClangASTGenerator::RecordLayoutState {
  // Overlap bookkeeping: Clang's record lowering asserts that member storage
  // doesn't overlap and fits in the record. A member starting in the previous
  // one's tail padding implies `[[no_unique_address]]` (not in DWARF), so the
  // previous field is made potentially-overlapping; members or bases too big
  // for their slot (bad ODR-uniquing) are dropped. Unions are exempt.
  // `storage_tail` is the bit offset past the last member's storage.
  bool is_union = false;
  uint64_t record_size_bits = 0;
  uint64_t storage_tail = 0;
  clang::FieldDecl *last_storage_field = nullptr;
  uint64_t last_storage_offset = 0;

  // DWARF omits unnamed padding bitfields, but Clang's lowering needs bitfield
  // runs to be contiguous. Fill a resulting gap with an unnamed bitfield, only
  // when a bitfield starts mid-byte right after another, as anything else
  // starts a new access unit.
  bool prev_is_bitfield = false;
  uint64_t prev_bitfield_end = 0; // Bit offset just past the previous bitfield.
};

namespace {
struct BaseEntry {
  const ct::BaseClass *base;
  clang::QualType qt;
  clang::CXXRecordDecl *rd;
  uint64_t offset_bits;
  /// Bits of storage Clang gives the subobject; 0 when it gives it none (an
  /// empty base, or a base we must not ask for a layout).
  uint64_t size_bits;
  bool dropped;
};
} // namespace

/// Walk the bases in \p entries that get storage in offset order and drop any
/// whose subobject overlaps a previous one or runs past the end of the
/// \p record_size_bits bit large record \p rec.
static void DropOverlappingBases(llvm::MutableArrayRef<BaseEntry> entries,
                                 const ct::RecordType &rec,
                                 uint64_t record_size_bits,
                                 uint64_t &storage_tail) {
  llvm::SmallVector<unsigned, 4> order;
  for (unsigned i = 0; i < entries.size(); ++i)
    if (entries[i].size_bits)
      order.push_back(i);
  llvm::stable_sort(order, [&entries](unsigned a, unsigned b) {
    return entries[a].offset_bits < entries[b].offset_bits;
  });
  for (unsigned i : order) {
    BaseEntry &e = entries[i];
    if (e.offset_bits < storage_tail ||
        (record_size_bits && e.offset_bits + e.size_bits > record_size_bits)) {
      LLDB_LOG(GetLog(LLDBLog::Expressions),
               "ClangASTGenerator: dropping base class '{0}' of '{1}': its "
               "subobject ({2} bits at bit {3}) does not fit after bit {4} in "
               "the {5}-bit record",
               e.base->GetType().Get().GetName(), rec.GetName(), e.size_bits,
               e.offset_bits, storage_tail, record_size_bits);
      e.dropped = true;
      continue;
    }
    storage_tail = e.offset_bits + e.size_bits;
  }
}

/// Add the base classes of the record \p info describes. A base subobject is
/// embedded by value, so Clang requires its full definition when finalizing
/// this record; complete each base before wiring it up.
void ClangASTGenerator::AddBaseClasses(TypeSystemClike &ts, RecordInfo &info,
                                       RecordLayoutState &layout) {
  clang::ASTContext &ast = m_ast;
  ct::RecordType *rec = info.layout_record;
  clang::CXXRecordDecl *decl = info.clang_decl;

  // Generate all base types before deciding which can be laid out, as the
  // overlap check must run in offset order, which can differ from declaration
  // order (Itanium places the primary base first).
  llvm::SmallVector<BaseEntry, 4> entries;
  for (uint32_t i = 0; i < rec->GetNumBaseClasses(); ++i) {
    const ct::BaseClass *base = rec->GetBaseClassAtIndex(i);
    clang::QualType base_qt = GenerateType(ts, base->GetType().Get());
    if (base_qt.isNull())
      continue;
    EnsureComplete(base_qt);
    clang::CXXRecordDecl *base_rd = base_qt->getAsCXXRecordDecl();
    // The storage Clang gives this base (CGRecordLowering::accumulateBases):
    // its nvsize, or none if empty. Virtual bases are laid out by Clang itself.
    // Records still being populated (even this one, if it claims to derive from
    // itself) must not be laid out, as that would cache a half-built layout.
    uint64_t size_bits = 0;
    if (!base->IsVirtual() && base_rd && base_rd != decl &&
        base_rd->isCompleteDefinition() && !IsEmptyRecordForLayout(base_qt))
      size_bits =
          ast.toBits(ast.getASTRecordLayout(base_rd).getNonVirtualSize());
    entries.push_back({base, base_qt, base_rd, base->GetByteOffset() * 8,
                       size_bits, /*dropped=*/false});
  }

  DropOverlappingBases(entries, *rec, layout.record_size_bits,
                       layout.storage_tail);

  std::vector<clang::CXXBaseSpecifier *> bases;
  for (const BaseEntry &e : entries) {
    if (e.dropped)
      continue;
    bases.push_back(new (ast) clang::CXXBaseSpecifier(
        clang::SourceRange(), /*is_virtual=*/e.base->IsVirtual(),
        /*base_of_class=*/true, clang::AS_public,
        ast.getTrivialTypeSourceInfo(e.qt), clang::SourceLocation()));
    if (!e.base->IsVirtual() && e.rd)
      info.base_byte_offsets[e.rd] = e.base->GetByteOffset();
  }
  if (!bases.empty())
    decl->setBases(bases.data(), bases.size());
}

static uint64_t GetFieldBitOffset(const ct::Field &field) {
  uint64_t offset = field.GetByteOffset() * 8;
  if (field.IsBitfield())
    offset += field.GetBitfieldBitOffset();
  return offset;
}

/// The bit-width expression of a bitfield that is \p bit_size bits wide.
static clang::Expr *CreateBitWidthExpr(clang::ASTContext &ast,
                                       uint64_t bit_size) {
  llvm::APInt width(ast.getIntWidth(ast.IntTy), bit_size);
  clang::Expr *literal = clang::IntegerLiteral::Create(ast, width, ast.IntTy,
                                                       clang::SourceLocation());
  return clang::ConstantExpr::Create(ast, literal,
                                     clang::APValue(llvm::APSInt(width)));
}

void ClangASTGenerator::AddPaddingBitfield(RecordInfo &info,
                                           uint64_t bit_offset,
                                           uint64_t bit_size) {
  clang::ASTContext &ast = m_ast;
  auto *pad = clang::FieldDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  pad->setDeclContext(info.clang_decl);
  pad->setType(ast.IntTy);
  pad->setBitWidth(CreateBitWidthExpr(ast, bit_size));
  pad->setAccess(clang::AS_public);
  info.clang_decl->addDecl(pad);
  info.field_bit_offsets[pad] = bit_offset;
}

/// Make room in \p layout for the field \p field at bit \p offset, whose own
/// storage is \p storage_bits bits (0 for a bitfield). Returns false if the
/// field cannot be laid out and has to be dropped. Otherwise \p storage_bits
/// and \p mark_no_unique_address describe how the field fits.
bool ClangASTGenerator::FitFieldStorage(
    RecordInfo &info, const ct::Field &field, clang::QualType field_qt,
    uint64_t offset, RecordLayoutState &layout, uint64_t &storage_bits,
    bool &mark_no_unique_address) {
  clang::ASTContext &ast = m_ast;
  const ct::RecordType *rec = info.layout_record;
  if (offset < layout.storage_tail) {
    // A member starting inside the previous one means the previous member was
    // `[[no_unique_address]]`, which DWARF can't express, so mark it as such
    // and Clang only gives it its dsize/nvsize. This also applies to a bitfield
    // in that tail padding.
    bool resolved = false;
    if (layout.last_storage_field &&
        !layout.last_storage_field->hasAttr<clang::NoUniqueAddressAttr>()) {
      uint64_t shrunk = PotentiallyOverlappingSizeInBits(
          ast, layout.last_storage_field->getType());
      if (shrunk && layout.last_storage_offset + shrunk <= offset) {
        layout.last_storage_field->addAttr(
            clang::NoUniqueAddressAttr::CreateImplicit(ast));
        layout.storage_tail = layout.last_storage_offset + shrunk;
        resolved = true;
      }
    }
    if (!resolved) {
      LLDB_LOG(GetLog(LLDBLog::Expressions),
               "ClangASTGenerator: dropping member '{0}' of '{1}': its "
               "storage starts at bit {2}, inside the preceding member "
               "(which ends at bit {3})",
               field.GetName().GetName(), rec->GetName(), offset,
               layout.storage_tail);
      return false;
    }
  }
  // A member whose storage runs past the end of the record is either a
  // potentially-overlapping subobject or inconsistent debug info. Bitfields are
  // exempt, as Clang clips their access units itself.
  const uint64_t record_size_bits = layout.record_size_bits;
  if (storage_bits && record_size_bits &&
      offset + storage_bits > record_size_bits) {
    uint64_t shrunk = PotentiallyOverlappingSizeInBits(ast, field_qt);
    if (shrunk && offset + shrunk <= record_size_bits) {
      storage_bits = shrunk;
      mark_no_unique_address = true;
    } else {
      LLDB_LOG(GetLog(LLDBLog::Expressions),
               "ClangASTGenerator: dropping member '{0}' of '{1}': its "
               "storage ({2} bits at bit {3}) does not fit in the {4}-bit "
               "record",
               field.GetName().GetName(), rec->GetName(), storage_bits, offset,
               record_size_bits);
      return false;
    }
  }
  return true;
}

clang::FieldDecl *ClangASTGenerator::AddField(TypeSystemClike &ts,
                                              RecordInfo &info,
                                              const ct::Field &field,
                                              RecordLayoutState &layout) {
  clang::ASTContext &ast = m_ast;
  clang::QualType field_qt = GenerateType(ts, field.GetType().Get());
  if (field_qt.isNull())
    return nullptr;
  // A field held by value (directly or as an array element) is embedded in
  // this record, so it must be complete before we finalize the definition.
  EnsureComplete(field_qt);

  const uint64_t this_offset = GetFieldBitOffset(field);

  // Keep the layout self-consistent (see RecordLayoutState). `storage_bits` is
  // the storage Clang gives this field on its own; bitfields have none, as the
  // size of their access unit is up to Clang.
  uint64_t storage_bits = 0;
  if (!field.IsBitfield() && !IsEmptyRecordForLayout(field_qt))
    storage_bits = FieldStorageSizeInBits(ast, field_qt, field.GetType().Get());
  bool mark_no_unique_address = false;

  // Bitfields still take part in the overlap check, as the access unit of their
  // run starts at the byte holding its first bit. Comparing the bit offset is
  // enough: `storage_tail` is byte-aligned unless the previous member is a
  // bitfield in the same byte, in which case both share the access unit.
  if (!layout.is_union && (storage_bits || field.IsBitfield()) &&
      !FitFieldStorage(info, field, field_qt, this_offset, layout, storage_bits,
                       mark_no_unique_address))
    return nullptr;

  // Fill the gap left by an omitted padding bitfield between two bitfields in
  // the same storage unit (see RecordLayoutState).
  if (field.IsBitfield() && layout.prev_is_bitfield && (this_offset % 8) != 0 &&
      this_offset > layout.prev_bitfield_end)
    AddPaddingBitfield(info, layout.prev_bitfield_end,
                       this_offset - layout.prev_bitfield_end);

  clang::Expr *bit_width = nullptr;
  if (field.IsBitfield())
    bit_width = CreateBitWidthExpr(ast, field.GetBitfieldBitSize());

  clang::CXXRecordDecl *decl = info.clang_decl;
  auto *fd = clang::FieldDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  fd->setDeclContext(decl);
  if (!field.GetName().GetName().empty())
    fd->setDeclName(&ast.Idents.get(field.GetName().GetName()));
  fd->setType(field_qt);
  if (bit_width)
    fd->setBitWidth(bit_width);
  fd->setAccess(clang::AS_public);
  if (mark_no_unique_address)
    fd->addAttr(clang::NoUniqueAddressAttr::CreateImplicit(ast));
  decl->addDecl(fd);
  info.field_bit_offsets[fd] = this_offset;

  if (!layout.is_union) {
    if (storage_bits) {
      layout.last_storage_field = fd;
      layout.last_storage_offset = this_offset;
      layout.storage_tail = this_offset + storage_bits;
    } else if (field.IsBitfield()) {
      // A bitfield shares its access unit with its neighbours, so it is not a
      // candidate for the `[[no_unique_address]]` rewrite; just don't let a
      // following member be judged against a stale tail.
      layout.storage_tail = std::max(layout.storage_tail,
                                     this_offset + field.GetBitfieldBitSize());
      layout.last_storage_field = nullptr;
    }
  }

  layout.prev_is_bitfield = field.IsBitfield();
  if (field.IsBitfield())
    layout.prev_bitfield_end = this_offset + field.GetBitfieldBitSize();
  return fd;
}

/// Make \p member reachable on \p decl through the anonymous member \p anon
/// followed by \p member_chain.
static void AddIndirectField(clang::ASTContext &ast, clang::CXXRecordDecl *decl,
                             clang::FieldDecl *anon, clang::ValueDecl *member,
                             llvm::ArrayRef<clang::NamedDecl *> member_chain) {
  const size_t chain_size = member_chain.size() + 1;
  auto **chain = new (ast) clang::NamedDecl *[chain_size];
  chain[0] = anon;
  llvm::copy(member_chain, chain + 1);
  auto *ifd = clang::IndirectFieldDecl::Create(
      ast, decl, clang::SourceLocation(),
      member->getDeclName().getAsIdentifierInfo(), member->getType(),
      {chain, chain_size});
  ifd->setAccess(clang::AS_public);
  ifd->setImplicit();
  decl->addDecl(ifd);
}

/// C11 anonymous struct/union member promotion: make the members of each
/// anonymous member in \p anon_fields reachable on \p decl via
/// IndirectFieldDecls. Nested anonymous members already have
/// IndirectFieldDecls, so extending those chains handles multiple levels.
static void
PromoteAnonymousMembers(clang::ASTContext &ast, clang::CXXRecordDecl *decl,
                        llvm::ArrayRef<clang::FieldDecl *> anon_fields) {
  for (clang::FieldDecl *anon : anon_fields) {
    const auto *rt = anon->getType()->getAs<clang::RecordType>();
    if (!rt)
      continue;
    clang::RecordDecl *nested = rt->getDecl()->getDefinition();
    if (!nested)
      continue;
    for (clang::Decl *d : nested->decls()) {
      // Skip unnamed nested fields (e.g. a nested anonymous member or
      // padding); a nested anonymous member's own members are promoted via
      // its IndirectFieldDecls.
      if (auto *nf = llvm::dyn_cast<clang::FieldDecl>(d);
          nf && nf->getDeclName()) {
        clang::NamedDecl *link = nf;
        AddIndirectField(ast, decl, anon, nf, link);
      } else if (auto *nifd = llvm::dyn_cast<clang::IndirectFieldDecl>(d)) {
        AddIndirectField(ast, decl, anon, nifd, nifd->chain());
      }
    }
  }
}

/// Reproduce the record's argument-passing ABI from DW_AT_calling_convention,
/// or calls passing or returning e.g. a non-trivially-copyable struct by value
/// are miscompiled. Mirrors DWARFASTParserClang's setArgPassingRestrictions.
static void SetArgPassingKind(clang::CXXRecordDecl &cxx,
                              ct::RecordType::ArgPassingKind kind) {
  switch (kind) {
  case ct::RecordType::ArgPassingKind::PassByValue:
    cxx.setHasTrivialSpecialMemberForCall();
    break;
  case ct::RecordType::ArgPassingKind::CannotPassInRegs:
    cxx.setArgPassingRestrictions(
        clang::RecordArgPassingKind::CannotPassInRegs);
    break;
  case ct::RecordType::ArgPassingKind::Unspecified:
    break;
  }
}

void ClangASTGenerator::PopulateRecord(clang::RecordDecl *record_decl) {
  auto it = m_records.find(record_decl);
  if (it == m_records.end())
    return;
  RecordInfo &info = *it->second;
  if (info.completed)
    return;
  info.completed = true;

  TypeSystemClike *ts = info.ts;
  ct::RecordType *rec = info.clike_record;
  clang::CXXRecordDecl *decl = info.clang_decl;

  // Make sure the record's members are parsed from debug info before we read
  // them out.
  CompilerType clike_ct = ts->GetCompilerType(rec);
  clike_ct.GetCompleteType();

  // The record may only be forward-declared in this module. Clang needs its
  // definition here, so take it from another module if possible; the clang decl
  // and reverse mapping stay as they are.
  if (!rec->IsComplete())
    RedirectToCrossModuleDefinition(ts, rec);

  // No definition exists anywhere. Leave the decl incomplete so e.g. `fwd->i`
  // is diagnosed as access into an incomplete type rather than a missing
  // member, and stop Clang from asking us to complete it.
  if (!rec->IsComplete()) {
    decl->setHasExternalLexicalStorage(false);
    decl->setHasExternalVisibleStorage(false);
    return;
  }

  // Record which clike record the layout is actually derived from, so
  // LayoutRecord reports a size/base offsets consistent with the fields added
  // below (they may come from a cross-module definition).
  info.layout_record = rec;

  decl->startDefinition();

  // Add the nested types that were generated before the record had a
  // definition (see AddDeclToContext), unless LookupNestedType has moved them
  // to another record since.
  if (auto pending = m_pending_nested_decls.find(decl);
      pending != m_pending_nested_decls.end()) {
    llvm::SmallVector<clang::Decl *, 1> nested = std::move(pending->second);
    m_pending_nested_decls.erase(pending);
    for (clang::Decl *nested_decl : nested)
      if (nested_decl->getLexicalDeclContext() == decl &&
          !decl->containsDecl(nested_decl))
        AddNestedDecl(decl, nested_decl);
  }

  RecordLayoutState layout;
  layout.is_union = record_decl->isUnion();
  layout.record_size_bits = rec->GetByteSize().value_or(0) * 8;

  // Base classes (C++ classes only).
  if (rec->GetNumBaseClasses())
    AddBaseClasses(*ts, info, layout);

  // Unnamed struct/union members, collected so their members can be promoted
  // (C11 anonymous struct/union) after the field loop.
  llvm::SmallVector<clang::FieldDecl *, 4> anon_fields;

  for (uint32_t i = 0; i < rec->GetNumFields(); ++i) {
    const ct::Field *field = rec->GetFieldAtIndex(i);
    clang::FieldDecl *fd = AddField(*ts, info, *field, layout);
    // A field with no name whose type is a struct/union is a C11 anonymous
    // struct/union member; remember it so we can promote its members below.
    if (fd && field->GetName().GetName().empty() &&
        fd->getType()->isRecordType())
      anon_fields.push_back(fd);
  }

  PromoteAnonymousMembers(m_ast, decl, anon_fields);

  // Member functions. Declaring them (with the asm label the JIT resolves)
  // lets an expression call `obj.method()` / `this->method()`. They are parsed
  // lazily -- separately from the record's fields/bases -- so make sure they've
  // been filled in now that we're building the clang decl.
  ts->CompleteMemberFunctions(*rec);
  for (uint32_t i = 0; i < rec->GetNumMemberFunctions(); ++i)
    AddMemberFunction(*ts, decl, *rec->GetMemberFunctionAtIndex(i));

  // Static data members become static VarDecls in the record. Constant integral
  // members get an initializer so they fold; others are resolved at runtime by
  // their mangled name or asm label.
  for (uint32_t i = 0; i < rec->GetNumStaticDataMembers(); ++i)
    AddStaticDataMember(*ts, decl, *rec->GetStaticDataMemberAtIndex(i));

  if (!decl->isCompleteDefinition())
    decl->completeDefinition();

  SetArgPassingKind(*decl, rec->GetArgPassingKind());

  // The members were added directly, so clear external lexical storage;
  // iterating them would otherwise consult an external source, which e.g.
  // `target modules dump ast` doesn't have.
  decl->setHasLoadedFieldsFromExternalStorage(true);
  decl->setHasExternalLexicalStorage(false);
  // Keep external visible storage if the record has nested types, so lookups
  // like `Record::Nested` reach LookupNestedType.
  decl->setHasExternalVisibleStorage(rec->GetNumNestedTypes() != 0);

  // Wire up virtual-method overrides now that the class (and its bases) are
  // complete. Clang derives the vtable layout from these override links; an
  // overriding method must share its base method's slot, otherwise a virtual
  // call dispatches through a wrong/out-of-range slot and crashes.
  for (clang::CXXMethodDecl *method : decl->methods())
    AddOverridesForMethod(method);

  MarkImplicitCopyOpsDeletedByUserMove(decl);
}

bool ClangASTGenerator::CompleteRecord(clang::TagDecl *tag_decl) {
  GenerationGuard guard(*this);
  auto *record_decl = llvm::dyn_cast<clang::RecordDecl>(tag_decl);
  if (!record_decl)
    return false;
  if (m_records.find(record_decl) == m_records.end())
    return false;
  PopulateRecord(record_decl);
  return true;
}

bool ClangASTGenerator::LayoutRecord(
    const clang::RecordDecl *record_decl, uint64_t &size, uint64_t &alignment,
    llvm::DenseMap<const clang::FieldDecl *, uint64_t> &field_offsets,
    llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
        &base_offsets,
    llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
        &vbase_offsets) {
  GenerationGuard guard(*this);
  auto it = m_records.find(record_decl);
  if (it == m_records.end())
    return false;
  RecordInfo &info = *it->second;
  ct::RecordType *rec = info.clike_record;

  // Make sure the record is populated so we can iterate its clang fields.
  PopulateRecord(const_cast<clang::RecordDecl *>(record_decl));

  // PopulateRecord may have read the layout from a cross-module complete
  // definition rather than info.clike_record (which can be a forward
  // declaration in its own module); use that same record for the size/base
  // offsets.
  if (info.layout_record)
    rec = info.layout_record;

  uint64_t byte_size = rec->GetByteSize().value_or(0);
  size = byte_size * 8;

  // RecordType::GetAlignmentInBits prefers DW_AT_alignment, else derives one
  // consistent with the size as Clang requires. Records without a size are
  // byte-aligned.
  alignment = rec->GetAlignmentInBits().value_or(8);

  // Field offsets (in bits). PopulateRecord recorded the offset of every field
  // decl it added -- including the synthetic unnamed bitfields -- so report
  // those directly (a parallel walk of the clike fields would miss the
  // synthetic ones and misalign the rest).
  for (const clang::FieldDecl *fd : record_decl->fields()) {
    auto offset_it = info.field_bit_offsets.find(fd);
    if (offset_it != info.field_bit_offsets.end())
      field_offsets[fd] = offset_it->second;
  }

  // Base offsets in bytes of the non-virtual bases PopulateRecord actually
  // added. Virtual bases have no constant offset and are laid out by Clang,
  // like in DWARFASTParserClang.
  if (const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(record_decl)) {
    for (const clang::CXXBaseSpecifier &base : cxx->bases()) {
      auto *base_rd = base.getType()->getAsCXXRecordDecl();
      if (!base_rd)
        continue;
      auto base_it = info.base_byte_offsets.find(base_rd);
      if (base_it != info.base_byte_offsets.end())
        base_offsets[base_rd] = clang::CharUnits::fromQuantity(base_it->second);
    }
  }
  (void)vbase_offsets;
  return true;
}
