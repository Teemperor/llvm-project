; RUN: llc -O2 -stop-after=livedebugvalues -o - %s | FileCheck %s
; RUN: llc -O2 -filetype=obj -o /dev/null %s

; Reduced from SwiftPM's BuildTests (rdar://195373931). In this Swift async
; funclet the async context (swiftasync, $x22) live range is split by the
; register allocator, so $x22 is redefined by a copy ("$x22 = COPY $x25") ahead
; of an entry-value DBG_VALUE for the variable "graph". MachineCopyPropagation
; used to forward the copy and retarget its debug users, which turned
;   DBG_VALUE $x22, ..., !DIExpression(DW_OP_LLVM_entry_value, 1, ...)
; into a DBG_VALUE of $x25. That is a different entry value; it also hid the
; DBG_VALUE from the Swift async handling in InstrRefBasedLDV, which then tried
; to move the "entry value" into a spill slot and asserted with
; "not an expression".

; CHECK: DBG_VALUE $x22, $noreg, !{{[0-9]+}}, !DIExpression(DW_OP_LLVM_entry_value, 1, DW_OP_plus_uconst, 2304, DW_OP_deref)
; CHECK-NOT: DBG_VALUE $x{{[0-9]+}}, $noreg, !{{[0-9]+}}, !DIExpression(DW_OP_LLVM_entry_value

target triple = "aarch64-unknown-linux-gnu"

declare swiftcc { i64, ptr } @makePath()

declare swiftcc void @makeProduct(i64, ptr, ptr swiftself, ptr swifterror)

declare void @swift_release(ptr)

; Function Attrs: nocallback nofree nosync nounwind willreturn memory(argmem: readwrite)
declare void @llvm.memcpy.p0.p0.i64(ptr noalias writeonly captures(none), ptr noalias readonly captures(none), i64, i1 immarg) #0

declare swiftcc void @makeTarget(ptr)

define swifttailcc void @testTY0_(ptr swiftasync %0, ptr %1, ptr %2, { i64, ptr } %3, ptr %p6, ptr %4, ptr %5, ptr %p7, i1 %cond) #1 !dbg !4 {
entryresume.0:
  %6 = alloca swifterror ptr, align 8
  %7 = call swiftcc { i64, ptr } @makePath()
  call swiftcc void @makeProduct(i64 0, ptr null, ptr null, ptr %6)
  %.not = icmp eq ptr null, null
  br i1 %.not, label %8, label %.from.296

8:                                                ; preds = %entryresume.0
  tail call void @llvm.memcpy.p0.p0.i64(ptr %p7, ptr null, i64 1, i1 false)
  call swiftcc void @makeTarget(ptr null)
  %.not199 = icmp eq ptr %2, null
  br i1 %.not199, label %9, label %MustTailCall.Before.CoroEnd255

9:                                                ; preds = %8
  tail call void @llvm.memset.p0.i64(ptr %5, i8 0, i64 1, i1 false)
  tail call void @llvm.memcpy.p0.p0.i64(ptr null, ptr %0, i64 1, i1 false)
  %10 = extractvalue { i64, ptr } %7, 0
  %11 = call swiftcc ptr @makeManifest(i64 %10)
  br i1 %cond, label %13, label %12

common.ret1:                                      ; preds = %MustTailCall.Before.CoroEnd255, %.from.296, %CoroSuspend245, %18, %16, %15, %12
  ret void

12:                                               ; preds = %9
  tail call void @swift_release(ptr null)
  br label %common.ret1

13:                                               ; preds = %9
  call swiftcc void @makeProduct(i64 0, ptr null, ptr null, ptr %6)
  call swiftcc void @makeProduct(i64 8237209498262857042, ptr %0, ptr null, ptr %6)
  %.not203 = icmp eq ptr null, null
  br i1 %.not203, label %14, label %MustTailCall.Before.CoroEnd255

14:                                               ; preds = %13
  tail call void @llvm.memcpy.p0.p0.i64(ptr null, ptr null, i64 0, i1 false)
  br i1 %cond, label %15, label %MustTailCall.Before.CoroEnd255

15:                                               ; preds = %14
  %.not206 = icmp eq ptr null, null
  br i1 %.not206, label %16, label %common.ret1

16:                                               ; preds = %15
  tail call void @llvm.memcpy.p0.p0.i64(ptr null, ptr %0, i64 1, i1 false)
  call swiftcc void @makeProduct(i64 0, ptr null, ptr %2, ptr %6)
  %17 = load volatile ptr, ptr null, align 8
  store i64 8237209498262857042, ptr %4, align 8
  %.not209 = icmp eq ptr %0, null
  br i1 %.not209, label %18, label %common.ret1

18:                                               ; preds = %16
  tail call void @llvm.memcpy.p0.p0.i64(ptr %0, ptr %1, i64 1, i1 false)
  call swiftcc void @makeTarget(ptr null)
    #dbg_value(ptr %0, !9, !DIExpression(DW_OP_LLVM_entry_value, 1, DW_OP_plus_uconst, 2304, DW_OP_deref), !17)
  %19 = load volatile ptr, ptr null, align 8, !dbg !18
  store ptr %0, ptr %p6, align 8
  br i1 %cond, label %CoroSuspend245, label %common.ret1

CoroSuspend245:                                   ; preds = %18
  store ptr null, ptr %0, align 8
  br label %common.ret1

.from.296:                                        ; preds = %entryresume.0
  store i32 0, ptr %0, align 4
  br label %common.ret1

MustTailCall.Before.CoroEnd255:                   ; preds = %14, %13, %8
  %20 = phi ptr [ null, %14 ], [ null, %13 ], [ %0, %8 ]
  store ptr %20, ptr %0, align 8
  br label %common.ret1
}

declare swiftcc ptr @makeManifest(i64)

; Function Attrs: nocallback nofree nosync nounwind willreturn memory(argmem: write)
declare void @llvm.memset.p0.i64(ptr writeonly captures(none), i8, i64, i1 immarg) #2

attributes #0 = { nocallback nofree nosync nounwind willreturn memory(argmem: readwrite) }
attributes #1 = { "frame-pointer"="non-leaf-no-reserve" }
attributes #2 = { nocallback nofree nosync nounwind willreturn memory(argmem: write) }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!3}

!0 = distinct !DICompileUnit(language: DW_LANG_Swift, file: !1, producer: "Swift version 6.5-dev effective-5.10 (LLVM a100509213461dd, Swift 76453fdde1c598a)", isOptimized: true, runtimeVersion: 6, emissionKind: FullDebug, retainedTypes: !2, imports: !2)
!1 = !DIFile(filename: "/src/swiftpm/Tests/BuildTests/ModuleAliasingBuildTests.swift", directory: "/src/swiftpm")
!2 = !{}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "testModuleAliasingAddOverrideAliasesUpstream", linkageName: "testTY0_", scope: !5, file: !1, line: 2458, type: !7, scopeLine: 2459, flags: DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0, declaration: !8, retainedNodes: !2, thrownTypes: !2)
!5 = !DICompositeType(tag: DW_TAG_structure_type, name: "ModuleAliasingBuildTests", scope: !6, file: !1, size: 64, runtimeLang: DW_LANG_Swift, identifier: "$s10BuildTests014ModuleAliasingaB0CD")
!6 = !DIModule(scope: null, name: "BuildTests", includePath: "/src/swiftpm/Tests/BuildTests")
!7 = !DISubroutineType(types: !2)
!8 = !DISubprogram(name: "testModuleAliasingAddOverrideAliasesUpstream", linkageName: "testTY0_", scope: !5, file: !1, line: 2458, type: !7, scopeLine: 2458, spFlags: DISPFlagOptimized, thrownTypes: !2)
!9 = !DILocalVariable(name: "graph", scope: !10, file: !1, line: 2471, type: !13)
!10 = distinct !DILexicalBlock(scope: !11, file: !1, line: 2471, column: 13)
!11 = distinct !DILexicalBlock(scope: !12, file: !1, line: 2470, column: 13)
!12 = distinct !DILexicalBlock(scope: !4, file: !1, line: 2459, column: 13)
!13 = !DIDerivedType(tag: DW_TAG_const_type, baseType: !14)
!14 = !DICompositeType(tag: DW_TAG_structure_type, name: "ModulesGraph", scope: !16, file: !15, size: 1408, runtimeLang: DW_LANG_Swift, identifier: "$s12PackageGraph07ModulesB0VD")
!15 = !DIFile(filename: "/root/spm/aarch64-unknown-linux-gnu/release/Modules/PackageGraph.swiftmodule", directory: "")
!16 = !DIModule(scope: null, name: "PackageGraph", includePath: "/root/spm/aarch64-unknown-linux-gnu/release/Modules/PackageGraph.swiftmodule")
!17 = !DILocation(line: 2471, column: 13, scope: !10)
!18 = !DILocation(line: 2558, column: 46, scope: !10)
