"""
Test unnamed bitfields (absent from DWARF) right after two non-virtual
polymorphic bases that are not nearly-empty. LLDB must synthesize padding for
the gap after the bases, or Clang codegen asserts in CGRecordLayoutBuilder.
"""

import lldb
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestMultipleNonEmptyBaseBitfieldGap(TestBase):
    def test(self):
        # TypeSystemClang has the same bug and crashes in Clang codegen on this
        # input, which would kill the whole test process, so skip it there.
        if not self.dbg.GetSetting(
            "symbols.experimental.enable-typesystem-clike"
        ).GetBooleanValue():
            self.skipTest(
                "TypeSystemClang still crashes on this input; only "
                "TypeSystemClike is fixed"
            )

        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "// break here", lldb.SBFileSpec("main.cpp")
        )

        # Calling the virtual methods exercises dynamic dispatch through both
        # bases' own (real, explicit) vtable pointers; the bitfield accesses
        # exercise the reconstructed unnamed-bitfield gap and everything
        # after it.
        self.expect_expr("g_derived.id()", result_type="int", result_value="1")
        self.expect_expr("g_derived.prio()", result_type="int", result_value="2")
        self.expect_expr(
            "g_derived.ring_", result_type="unsigned int", result_value="3"
        )
        self.expect_expr(
            "g_derived.kernel_", result_type="unsigned int", result_value="0"
        )
        self.expect_expr(
            "g_derived.flags_", result_type="unsigned int", result_value="5"
        )
        self.expect_expr("g_derived.tail", result_type="int", result_value="99")

        # `frame variable` uses the DIL evaluator by default; exercise the
        # TypeSystemClike frame-variable path directly too (see
        # TestCppSmokeTest.py for the same pattern).
        self.runCmd("settings set target.experimental.use-DIL false")
        self.expect_var_path("g_derived.ring_", type="unsigned int:2", value="3")
        self.expect_var_path("g_derived.kernel_", type="unsigned int:1", value="0")
        self.expect_var_path("g_derived.flags_", type="unsigned int:5", value="5")
        self.expect_var_path("g_derived.tail", type="int", value="99")
