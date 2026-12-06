//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGASTGENERATOR_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGASTGENERATOR_H

#include "lldb/Symbol/CompilerType.h"
#include "lldb/lldb-forward.h"

#include "clang/AST/CharUnits.h"
#include "clang/AST/Type.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/TargetParser/Triple.h"

#include <memory>

namespace clang {
class ASTContext;
class DeclContext;
class DeclarationName;
class NamespaceDecl;
class RecordDecl;
class CXXRecordDecl;
class FieldDecl;
class FunctionDecl;
class TagDecl;
class ObjCInterfaceDecl;
class LinkageSpecDecl;
class ClassTemplateSpecializationDecl;
} // namespace clang

namespace lldb_private {

class TypeSystemClike;

namespace clike {
class Type;
class PointerType;
class ReferenceType;
class CVQualifiedType;
class TypedefType;
class EnumType;
class ArrayType;
class ComplexType;
class PtrAuthType;
class RecordType;
class ObjCInterfaceType;
class Field;
struct StaticDataMember;
struct MemberFunction;
class Namespace;
class DeclarationContext;
class FunctionType;
struct ObjCMethod;
} // namespace clike

/// Translates types from the module-level TypeSystemClike (see the
/// clike::Type hierarchy) into a Clang AST, so that LLDB's Clang-based
/// expression parser can reason about them.
///
/// This is the TypeSystemClike counterpart of what the ASTImporter does for the
/// Clang module type system: it materializes clang::Decls/QualTypes for the
/// entities referenced by an expression. Unlike the importer, it never copies
/// from another Clang AST; it synthesizes the AST from scratch out of the
/// (Clang-AST-free) clike description, writing directly into a
/// clang::ASTContext. It intentionally does not depend on TypeSystemClang.
///
/// Records are created lazily as forward declarations and are completed (and
/// laid out) on demand, mirroring how debug info is parsed lazily. The
/// generator also keeps the reverse mapping (generated Clang type ->
/// originating clike type) so an expression's result type can be
/// mapped back onto a TypeSystemClike type without ever translating Clang types
/// back.
class ClangASTGenerator {
  // Reads the reverse map (m_reverse / m_cross_module_complete) and the
  // ASTContext to map generated Clang types back to their clike origin.
  friend class ClangTypeConverter;

public:
  explicit ClangASTGenerator(clang::ASTContext &ast) : m_ast(ast) {}
  /// Provide the target whose module list is searched when a record can only
  /// be completed from a *different* module than the one it was parsed from
  /// (e.g. a type forward-declared in a shared library but fully defined in the
  /// main executable). TypeSystemClike has no cross-module ASTImporter, so this
  /// generator resolves such records by finding the complete definition among
  /// the target's other modules. Optional: without it, cross-module completion
  /// is simply skipped (the record stays a forward declaration).
  void SetTarget(const lldb::TargetSP &target) { m_target = target; }

  /// Dump a Clang AST of \p records (record CompilerTypes owned by \p ts) to
  /// \p output, applying \p filter (a name substring; empty means no filter).
  /// Builds a standalone, throwaway clang::ASTContext for the module's \p
  /// triple, synthesizes a definition for each record into it, and prints it
  /// with clang's AST dumper. This backs `target modules dump ast` for
  /// TypeSystemClike (the Clang-AST synthesis has to live in this plugin).
  static void DumpRecords(TypeSystemClike &ts, const llvm::Triple &triple,
                          llvm::ArrayRef<CompilerType> records,
                          llvm::raw_ostream &output, llvm::StringRef filter,
                          bool show_color);

  /// Compute the Itanium virtual-base-offset-offset for the virtual base \p
  /// vbase of the derived record \p derived, in bytes. This is the (positive)
  /// value that, subtracted from the derived object's vtable pointer, yields
  /// the address of the slot holding the vbase's runtime offset (see
  /// clike::BaseClass::vbase_offset_offset and
  /// TypeSystemClike::ReadVirtualBaseOffset). It is normally recovered directly
  /// from the DWARF DW_AT_data_member_location expression on the inheritance
  /// DIE, but Darwin's dsymutil strips that expression from the .dSYM. This
  /// recomputes it the way TypeSystemClang does: build a throwaway
  /// clang::ASTContext for \p triple, synthesize + lay out the derived record
  /// into it (which makes clang compute the Itanium vtable layout, including
  /// virtual bases -- see LayoutRecord, which omits virtual bases so clang lays
  /// them out itself), and query clang::ItaniumVTableContext. \p derived and
  /// \p vbase must be record CompilerTypes owned by \p ts, with \p vbase a
  /// (direct or indirect) virtual base of \p derived. Returns std::nullopt when
  /// the layout can't be built or the target ABI isn't Itanium.
  static std::optional<uint64_t>
  ComputeVBaseOffsetOffset(TypeSystemClike &ts, const llvm::Triple &triple,
                           const CompilerType &derived,
                           const CompilerType &vbase);

  /// Translate \p clike_type (a CompilerType owned by a TypeSystemClike) into a
  /// clang::QualType. Returns a null QualType on failure.
  clang::QualType Generate(const CompilerType &clike_type);

  /// Complete a record previously handed out by Generate(). Called by the
  /// external source when Clang requires the full definition. Returns true if
  /// \p tag_decl was created by this generator (and is now complete).
  bool CompleteRecord(clang::TagDecl *tag_decl);

  /// Complete an Objective-C interface previously handed out by Generate().
  /// Called by the external source (via
  /// ExternalASTSource::CompleteType(ObjCInterfaceDecl*)) when Clang requires
  /// the full definition (its ivars/superclass). Returns true if \p iface_decl
  /// was created by this generator (and is now complete).
  bool CompleteObjCInterface(clang::ObjCInterfaceDecl *iface_decl);

  /// Resolve a type declared inside a record created by this generator (a
  /// nested class/union/enum/typedef) by its unqualified \p name, so a
  /// qualified reference like `Record::Nested` resolves. Returns the generated
  /// clang decl (a TagDecl or TypedefNameDecl) parented to \p record_decl, or
  /// null if the record is unknown or has no such nested type. The nested type
  /// is generated lazily (on first lookup) rather than while completing the
  /// record, so a self-referential nested type (common in libc++ containers)
  /// does not drive completion into an infinite recursion.
  clang::NamedDecl *LookupNestedType(const clang::RecordDecl *record_decl,
                                     llvm::StringRef name);

  /// Provide the debug-info layout for a record created by this generator.
  /// Returns false when the record is unknown (letting Clang lay it out).
  bool LayoutRecord(
      const clang::RecordDecl *record_decl, uint64_t &size, uint64_t &alignment,
      llvm::DenseMap<const clang::FieldDecl *, uint64_t> &field_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &base_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &vbase_offsets);

  /// Build a clang::FunctionDecl (in the translation unit) for a free function
  /// with the given signature and asm label; the JIT resolves the call through
  /// the label. Returns null on failure. When \p is_extern_c is set the decl is
  /// given C language linkage (placed in an `extern "C"` context), matching a
  /// function transported from a Clang C module (e.g. `printf`, `getpid`) so it
  /// merges with -- rather than conflicts against -- the same `extern "C"`
  /// declaration in the expression's wrapper prefix.
  clang::FunctionDecl *GenerateFunction(llvm::StringRef name,
                                        const CompilerType &function_clike_type,
                                        llvm::StringRef asm_label,
                                        bool is_extern_c = false);

  /// As above, but names the function with an explicit clang::DeclarationName
  /// (e.g. a CXXOperatorName for a free `operator==`) so operator syntax /
  /// overload resolution binds to it. Returns null on failure.
  clang::FunctionDecl *GenerateFunction(clang::DeclarationName name,
                                        const CompilerType &function_clike_type,
                                        llvm::StringRef asm_label);

  /// Build a generic variadic `__unknown_anytype ()` FunctionDecl (in the
  /// translation unit) for a code symbol with no debug info (e.g. a libc
  /// function like `strlen`). The expression must cast the call to a concrete
  /// type; the JIT resolves the callee through the symbol's materialized load
  /// address rather than an asm label. Returns null on failure.
  clang::FunctionDecl *GenerateGenericFunction(llvm::StringRef name);

  /// True while this generator is actively synthesizing clang decls. Adding a
  /// named decl to the (external-visible) translation unit makes clang
  /// reconcile that name against the external source; those reentrant lookups
  /// are internal bookkeeping, not genuine references from the expression, so
  /// callers use this to skip expensive global searches while it is set. See
  /// ClikeExpressionDeclMap::FindExternalVisibleDecls.
  bool IsGenerating() const { return m_generation_depth != 0; }

  /// Register the clang::NamespaceDecl that the decl map created for the
  /// clike namespace \p clike_ns. Types whose declaration context is
  /// \p clike_ns are then generated inside \p clang_ns (rather than the
  /// translation unit) so their qualified names mangle correctly for the JIT.
  void RegisterNamespace(const clike::Namespace *clike_ns,
                         clang::NamespaceDecl *clang_ns);

  /// The clang DeclContext a type declared in \p clike_ns should be placed in:
  /// the registered clang::NamespaceDecl if one exists, otherwise the
  /// translation unit (the global namespace, or a namespace not yet mapped).
  clang::DeclContext *
  GetDeclContextForNamespace(const clike::Namespace *clike_ns);

  /// The clang::NamespaceDecl already registered for \p clike_ns, or null if
  /// none exists yet. Unlike GetDeclContextForNamespace this never materializes
  /// a new decl, so the decl map can reuse an existing one rather than create a
  /// duplicate NamespaceDecl (which would become a redeclaration whose primary
  /// context lacks the map's external visible storage).
  clang::NamespaceDecl *
  GetRegisteredNamespace(const clike::Namespace *clike_ns) const;

  /// The clike::Namespace a generator-created clang::NamespaceDecl
  /// stands for, or null if \p clang_ns was not produced here. Lets the decl
  /// map build the namespace's lookup map on demand so member lookups (types,
  /// functions, operators) inside a namespace the generator materialized still
  /// route back to it.
  const clike::Namespace *
  GetNamespaceForDecl(const clang::NamespaceDecl *clang_ns) const;

private:
  /// RAII marker for IsGenerating(): held for the duration of each public
  /// AST-synthesizing entry point (so nested/recursive generation stays
  /// "generating" until the outermost call returns).
  class GenerationGuard {
  public:
    explicit GenerationGuard(ClangASTGenerator &gen) : m_gen(gen) {
      ++m_gen.m_generation_depth;
    }
    ~GenerationGuard() { --m_gen.m_generation_depth; }
    GenerationGuard(const GenerationGuard &) = delete;
    GenerationGuard &operator=(const GenerationGuard &) = delete;

  private:
    ClangASTGenerator &m_gen;
  };

  /// Generate the clang type for \p clike_type, which is owned by \p ts.
  ///
  /// \p build_template_spec controls whether a template-instantiation record
  /// (a name containing `<`) is eagerly force-completed to read its template
  /// arguments and built as a ClassTemplateSpecializationDecl. This is required
  /// only when the record is the type directly requested by the expression
  /// parser (via Generate()), so that a template-id named in the expression
  /// source resolves through template-id name lookup. It defaults to false: for
  /// every type reached *transitively* (a field/base/pointee/reference/template
  /// argument/member-function signature of the requested type) a plain record
  /// suffices, and force-completing such a record just to build a
  /// specialization decl would break lazy completion and, on a densely
  /// cross-referenced type graph (e.g. clang's own Sema), cascade into
  /// completing nearly every reachable template type. A transitively-reached
  /// record is still completed on demand (via the CompleteType callback) if it
  /// is ever actually used by value or dereferenced, and a plain complete
  /// record supports `.`/`->` member access without needing the specialization
  /// decl.
  clang::QualType GenerateType(TypeSystemClike &ts, clike::Type *clike_type,
                               bool build_template_spec = false);

  /// GenerateType for the individual kinds of clike types.
  /// @{
  clang::QualType GenerateObjCInterfaceType(TypeSystemClike &ts,
                                            clike::ObjCInterfaceType *iface,
                                            clang::DeclContext *decl_ctx);
  clang::QualType GenerateRecordType(TypeSystemClike &ts,
                                     clike::RecordType *rec,
                                     clang::DeclContext *decl_ctx,
                                     bool build_template_spec);
  clang::QualType GeneratePointerType(TypeSystemClike &ts,
                                      clike::PointerType *ptr);
  clang::QualType GenerateReferenceType(TypeSystemClike &ts,
                                        clike::ReferenceType *ref);
  clang::QualType GenerateArrayType(TypeSystemClike &ts, clike::ArrayType *arr);
  clang::QualType GenerateTypedefType(TypeSystemClike &ts,
                                      clike::TypedefType *td,
                                      clang::DeclContext *decl_ctx);
  clang::QualType GenerateCVQualifiedType(TypeSystemClike &ts,
                                          clike::CVQualifiedType *cv);
  clang::QualType GeneratePtrAuthType(TypeSystemClike &ts,
                                      clike::PtrAuthType *pa);
  clang::QualType GenerateEnumType(TypeSystemClike &ts, clike::EnumType *en,
                                   clang::DeclContext *decl_ctx);
  clang::QualType GenerateFunctionType(TypeSystemClike &ts,
                                       clike::FunctionType *fn);
  clang::QualType GenerateComplexType(TypeSystemClike &ts,
                                      clike::ComplexType *cx);
  /// @}

  /// The clang DeclContext to create a type declared in \p clike_ctx in: the
  /// clang::NamespaceDecl of a namespace (see GetDeclContextForNamespace) or
  /// the generated clang::CXXRecordDecl of a record. Types declared in a
  /// function, or in a record we can't generate a CXXRecordDecl for, are
  /// placed in the translation unit.
  clang::DeclContext *
  GetDeclContextFor(TypeSystemClike &ts,
                    const clike::DeclarationContext *clike_ctx);

  /// Add \p decl to \p decl_ctx. Clang only allows adding a member to a
  /// record with a definition, so a type nested in a record that is still a
  /// forward declaration is only added once PopulateRecord starts the record's
  /// definition.
  void AddDeclToContext(clang::DeclContext *decl_ctx, clang::Decl *decl);

  /// Add the type \p decl nested in \p record, which must have a definition,
  /// to \p record.
  void AddNestedDecl(clang::CXXRecordDecl *record, clang::Decl *decl);

  /// Complete a record's fields/bases from its clike description.
  void PopulateRecord(clang::RecordDecl *record_decl);

  /// Delete \p decl's implicit copy constructor/assignment operator if it
  /// declares a move constructor or move assignment operator (the cheap,
  /// no-overload-resolution-needed rule from C++11 [class.copy]p7,p18 /
  /// [class.copy.assign]p2). Called once a record's members are all in place,
  /// so a *different* record that later embeds this one as a field/base gets
  /// a correct answer from hasSimpleCopyConstructor() instead of tripping the
  /// "not yet been computed by Sema" assert in DeclCXX.h.
  void MarkImplicitCopyOpsDeletedByUserMove(clang::CXXRecordDecl *decl);

  /// Complete an Objective-C interface's ivars/superclass from its
  /// clike description. The ivars are added as clang::ObjCIvarDecls
  /// (not FieldDecls) and the superclass wired up via setSuperClass, so clang
  /// lays it out with the Objective-C runtime ABI rather than as a C++ record
  /// (which would misclassify runtime-offset bitfield ivars and assert in
  /// checkBitfieldClipping during expression codegen).
  void PopulateObjCInterface(clang::ObjCInterfaceDecl *iface_decl);

  /// Add a single Objective-C method (\p method, owned by \p ts) to the
  /// generated \p iface_decl as an ObjCMethodDecl, so the expression parser can
  /// type-check and lower a message send. Mirrors
  /// TypeSystemClang::AddMethodToObjCObjectType.
  void AddObjCMethod(clang::ObjCInterfaceDecl *iface_decl, TypeSystemClike &ts,
                     const clike::ObjCMethod &method);

  /// If \p rec (owned by \p ts) is an incomplete record whose complete
  /// definition lives in a *different* module of the target, find that complete
  /// record and rebind \p ts / \p rec to it. Returns true if a cross-module
  /// complete definition was found and \p ts / \p rec now refer to it. This is
  /// how TypeSystemClike completes a type that is only forward-declared in the
  /// module it was parsed from (no ASTImporter is involved). Only called from
  /// the by-value completion path (PopulateRecord), never for a type reached
  /// solely through a pointer/reference, so it preserves lazy completion.
  bool RedirectToCrossModuleDefinition(TypeSystemClike *&ts,
                                       clike::RecordType *&rec);

  /// Like RedirectToCrossModuleDefinition, but for an Objective-C interface
  /// (\p iface, owned by \p ts): if the ObjC runtime knows about more ivars
  /// than \p iface currently has (e.g. some are only visible in the debug
  /// info of a class extension defined in a *different* image/module -- the
  /// "hidden ivars" scenario -- so no same-module or debug-map DWARF search
  /// finds them), rebind \p ts / \p iface to a scratch-context copy completed
  /// from the runtime. Mirrors TypeSystemClike::GetRuntimeCompletedObjCType,
  /// which ValueObject::GetCompilerType() applies transparently on the
  /// frame-variable/DIL path (via ObjCLanguageRuntime::GetRuntimeType) but
  /// which this expression-evaluator path must apply explicitly since it
  /// operates on the bare clike::Type, not a ValueObject. Returns
  /// true if \p ts / \p iface were rebound.
  bool
  RedirectObjCInterfaceToRuntimeDefinition(TypeSystemClike *&ts,
                                           clike::ObjCInterfaceType *&iface);

  /// If a Clang module was imported this session (`@import Foundation`), find
  /// the interface named \p class_name in the ClangModulesDeclVendor and
  /// transport it into a fully-populated TypeSystemClike ObjCInterfaceType
  /// (owned by the returned-through \p ts scratch TypeSystemClike) via
  /// ClangTypeConverter. Used to complete an interface's methods with their
  /// real typedef'd signatures (`-(NSUInteger)length`), which the ObjC
  /// runtime's type-encoding path can't recover. Returns null when no module
  /// was imported or the class isn't in any imported module.
  clike::ObjCInterfaceType *GetModuleObjCInterface(llvm::StringRef class_name,
                                                   TypeSystemClike *&ts);

  /// Build a clang::ClassTemplateSpecializationDecl (backed by a synthesized
  /// ClassTemplateDecl) for the class-template instantiation \p rec, so a
  /// template-id such as `TestObj<int>` written in an expression resolves: the
  /// parser looks the bare template name (`TestObj`) up as a ClassTemplateDecl
  /// and applies the arguments. \p rec must be a template instantiation
  /// (RecordType::IsTemplateInstantiation()). \p kind is the record's
  /// clang::TagTypeKind, \p decl_ctx its declaration context. Returns the
  /// specialization decl (a CXXRecordDecl), created as a forward declaration
  /// like every other generated record.
  clang::CXXRecordDecl *BuildClassTemplateSpecializationDecl(
      TypeSystemClike &ts, clike::RecordType *rec, clang::TagTypeKind kind,
      clang::DeclContext *decl_ctx, llvm::StringRef base_name);

  /// When `target.import-std-module` is active (the parser's LangOpts have
  /// Modules on and a std module was loaded as the priority external AST
  /// source), try to obtain \p rec's class-template specialization straight
  /// from that loaded module instead of synthesizing one from debug info.
  ///
  /// This mirrors the classic TypeSystemClang CxxModuleHandler path: a std
  /// container/pointer template (`std::unique_ptr<int>`) from the module
  /// carries the *definitions* of its member functions (`operator bool`,
  /// `reset()`, ...), which are mostly inline libc++ functions with no emitted
  /// symbol in the target. A debug-info-synthesized record only produces method
  /// *declarations* with asm labels that reference those (absent) symbols, so a
  /// call like `(bool)s` fails to link at JIT time. Using the module's
  /// specialization lets clang codegen the inline bodies directly.
  ///
  /// \p rec must be a template instantiation living in the `std` namespace and
  /// naming one of the handful of supported std templates. \p base_name is the
  /// bare template name (`unique_ptr`). Returns the module's specialization
  /// decl, or null if no module is available / the template isn't supported /
  /// the lookup or instantiation failed (the caller then falls back to
  /// BuildClassTemplateSpecializationDecl).
  clang::CXXRecordDecl *
  TryGetStdModuleSpecialization(TypeSystemClike &ts, clike::RecordType *rec,
                                llvm::StringRef qualified_name,
                                llvm::StringRef base_name);

  /// Complete any record type embedded by value in \p qt (the type itself, or
  /// an array element) so it can be used as a base/field.
  void EnsureComplete(clang::QualType qt);

  /// Map a clike builtin type to a Clang builtin QualType.
  clang::QualType GenerateBuiltin(clike::Type *clike_type);

  /// Create ParmVarDecls for \p func from the parameter types of \p function_qt
  /// (a FunctionProtoType). If \p clike_fn is non-null, each ParmVarDecl is
  /// given the corresponding parameter's declared name (so diagnostics can
  /// refer to it, e.g. "requires single argument 'x'").
  void BuildParams(clang::FunctionDecl *func, clang::QualType function_qt,
                   const clike::FunctionType *clike_fn = nullptr);

  /// Shared implementation for the GenerateFunction overloads: build a
  /// clang::FunctionDecl in the translation unit with the given name, signature
  /// and (optional) asm label. When \p is_extern_c is set the decl is placed in
  /// a shared `extern "C"` LinkageSpecDecl so it has C language linkage.
  /// \p clike_fn (if non-null) supplies the parameter names for the
  /// ParmVarDecls.
  clang::FunctionDecl *
  BuildFunction(clang::DeclarationName name, clang::QualType function_qt,
                llvm::StringRef asm_label, bool is_extern_c = false,
                const clike::FunctionType *clike_fn = nullptr);

  /// The shared `extern "C"` LinkageSpecDecl in the translation unit (created
  /// on first use), used to give transported C-module functions C language
  /// linkage.
  clang::DeclContext *GetOrCreateExternCContext();
  clang::LinkageSpecDecl *m_extern_c_decl = nullptr;

  clang::ASTContext &m_ast;

  /// Target whose modules are searched for a cross-module complete definition
  /// (see SetTarget / RedirectToCrossModuleDefinition). May be null.
  lldb::TargetSP m_target;

  /// Nonzero while inside a public AST-synthesizing entry point. See
  /// IsGenerating() / GenerationGuard.
  unsigned m_generation_depth = 0;

  /// clike::Type -> produced clang QualType (opaque pointer).
  llvm::DenseMap<clike::Type *, void *> m_generated;

  /// Named records generated so far, keyed by fully-qualified name. The same
  /// C/C++ record can be described by distinct clike::RecordType
  /// instances in different modules (e.g. a type forward-declared in the main
  /// executable but fully defined in a shared library). Each module has its own
  /// TypeSystemClike, so those are different cpp types and m_generated (keyed
  /// by cpp type) would materialize a *separate* clang::RecordDecl for each --
  /// making them distinct, incompatible types to Clang's overload resolution
  /// ("no known conversion from 'foo *' to 'foo *'"). There is no ASTImporter
  /// to unify them, so unify by name here: a record whose fully-qualified name
  /// was already generated reuses that first clang decl (ODR: one C/C++ record
  /// per name in a program). Records with an empty name (unnamed /
  /// expression-local) are never entered here.
  llvm::StringMap<void *> m_records_by_name;

  /// Like m_records_by_name, but for Objective-C interfaces (keyed by class
  /// name). ObjC classes have no ASTImporter to unify them either, and the same
  /// class can arrive from several sources with no shared cpp type: the ObjC
  /// runtime (LookupType), an imported Clang module (GetModuleObjCInterface),
  /// and plain debug info. Without unification each produces a distinct
  /// clang::ObjCInterfaceDecl, so a name lookup finds several `NSString` (a
  /// spurious "ambiguous" reference) and `NSString *` from two sources are
  /// incompatible types. Reuse the first decl generated for a given class name.
  llvm::StringMap<clang::ObjCInterfaceDecl *> m_objc_interfaces_by_name;

  /// clike::Namespace -> the clang::NamespaceDecl the decl map created
  /// for it, so generated types are placed in the matching namespace.
  llvm::DenseMap<const clike::Namespace *, clang::NamespaceDecl *> m_namespaces;

  /// Reverse of m_namespaces for decls this generator created itself, so the
  /// decl map can recover the cpp namespace behind a clang::NamespaceDecl it
  /// finds during a qualified lookup.
  llvm::DenseMap<const clang::NamespaceDecl *, const clike::Namespace *>
      m_namespace_decls;

  /// Reverse map: opaque QualType (quals included) -> originating
  /// clike::Type, so cv-qualified variants stay distinct.
  llvm::DenseMap<void *, clike::Type *> m_reverse;

  /// The TypeSystemClike that actually owns each clike::Type reachable
  /// through m_reverse (i.e. the `ts` GenerateType was called with for it).
  /// ConvertViaReverseMap must build the returned CompilerType against this
  /// TypeSystem rather than always m_target: a type that merely passed through
  /// the expression (e.g. the plain DeclRefExpr type of a local variable) keeps
  /// pointing at the same clike::Type node its owning module parsed,
  /// and that node's completion state lives in that module's TypeSystemClike
  /// (SymbolFile, forward-decl map, etc.) -- tagging it with m_target instead
  /// would silently make it uncompletable (m_target, the scratch
  /// TypeSystemClike, has no SymbolFile of its own). Only a type the parser or
  /// this generator actually synthesized into the scratch TS (ConvertRecord et
  /// al., which don't go through this map) should carry m_target.
  llvm::DenseMap<clike::Type *, TypeSystemClike *> m_type_owner;

  /// For a record that was only forward-declared in the module it was parsed
  /// from but completed from a *different* module (see
  /// RedirectToCrossModuleDefinition), maps that incomplete cpp record to the
  /// complete definition (as a CompilerType carrying the defining module's
  /// TypeSystemClike). Used by ClangTypeConverter so an expression whose result
  /// type is such a record is sized from the complete definition rather than
  /// the incomplete forward declaration.
  llvm::DenseMap<clike::Type *, CompilerType> m_cross_module_complete;

  /// Per-record bookkeeping for lazy completion and layout.
  struct RecordInfo {
    TypeSystemClike *ts = nullptr;
    clike::RecordType *clike_record = nullptr;
    clang::CXXRecordDecl *clang_decl = nullptr;
    bool completed = false;
    /// The record the layout (size, field/base offsets) was actually read
    /// from. Normally the same as clike_record, but for a record only
    /// forward-declared in its own module it is the complete definition found
    /// in another module (see RedirectToCrossModuleDefinition). LayoutRecord
    /// must read the size/base offsets from the same record PopulateRecord read
    /// the fields from, or Clang's record layout asserts on a size mismatch.
    clike::RecordType *layout_record = nullptr;
    /// Bit offset of every field decl we added while populating this record,
    /// including the synthetic unnamed bitfields inserted to fill the gaps left
    /// by DWARF's omitted padding bitfields. LayoutRecord reports these to
    /// Clang (a plain parallel walk of the cpp fields wouldn't account for the
    /// synthetic ones).
    llvm::DenseMap<const clang::FieldDecl *, uint64_t> field_bit_offsets;
    /// Byte offset of every *non-virtual* base subobject we wired into this
    /// record. LayoutRecord reports these to Clang. Recorded here rather than
    /// re-derived by walking `clang_decl->bases()` in parallel with the cpp
    /// record's base list, because PopulateRecord may skip a base (its type
    /// could not be generated, or its offset is inconsistent -- see the overlap
    /// bookkeeping there), which would desynchronize such a parallel walk.
    llvm::DenseMap<const clang::CXXRecordDecl *, uint64_t> base_byte_offsets;
    /// Nested types (by unqualified name) already resolved and parented into
    /// this record via LookupNestedType, so a repeated lookup reuses the decl.
    llvm::StringMap<clang::NamedDecl *> nested_types;
  };
  // Values are held behind unique_ptr so a RecordInfo& stays valid across the
  // recursive GenerateType/completion calls that insert new entries here (a
  // DenseMap rehash would otherwise invalidate references into it).
  llvm::DenseMap<const clang::RecordDecl *, std::unique_ptr<RecordInfo>>
      m_records;

  /// Nested types created in a generated record before the record had a
  /// definition (see AddDeclToContext), added to it by PopulateRecord.
  llvm::DenseMap<const clang::RecordDecl *, llvm::SmallVector<clang::Decl *, 1>>
      m_pending_nested_decls;

  /// Per-interface bookkeeping for lazy completion of Objective-C classes,
  /// mirroring m_records but for ObjCInterfaceDecls (which are not RecordDecls
  /// so they don't route through m_records / CompleteRecord).
  struct ObjCInterfaceInfo {
    TypeSystemClike *ts = nullptr;
    clike::ObjCInterfaceType *clike_iface = nullptr;
    clang::ObjCInterfaceDecl *clang_decl = nullptr;
    bool completed = false;
  };
  llvm::DenseMap<const clang::ObjCInterfaceDecl *,
                 std::unique_ptr<ObjCInterfaceInfo>>
      m_objc_interfaces;
  // Helpers of PopulateRecord.
  struct RecordLayoutState;
  clang::FieldDecl *AddField(TypeSystemClike &ts, RecordInfo &info,
                             const clike::Field &field,
                             RecordLayoutState &layout);
  void AddPaddingBitfield(RecordInfo &info, uint64_t bit_offset,
                          uint64_t bit_size);
  void AddBaseClasses(TypeSystemClike &ts, RecordInfo &info,
                      RecordLayoutState &layout);
  bool FitFieldStorage(RecordInfo &info, const clike::Field &field,
                       clang::QualType field_qt, uint64_t offset,
                       RecordLayoutState &layout, uint64_t &storage_bits,
                       bool &mark_no_unique_address);
  void AddStaticDataMember(TypeSystemClike &ts, clang::CXXRecordDecl *decl,
                           const clike::StaticDataMember &sm);
  void AddMemberFunction(TypeSystemClike &ts, clang::CXXRecordDecl *decl,
                         const clike::MemberFunction &mf);
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_CLANGASTGENERATOR_H
