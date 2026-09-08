"""
Test an unnamed bitfield right after the vtable pointer a class shares with
its nearly-empty primary base, so DWARF has neither a `_vptr$Derived` member
nor the bitfield. Covers both a virtual and a non-virtual primary base.
"""

import lldb
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestVirtualPrimaryBaseBitfieldGap(TestBase):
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

        # Calling the virtual method through the implicitly-shared vtable
        # pointer exercises dynamic dispatch; the bitfield accesses exercise
        # the reconstructed unnamed-bitfield gap and everything after it.
        self.expect_expr("g_virtual.foo()", result_type="int", result_value="1")
        self.expect_expr("g_virtual.x", result_type="short", result_value="3")
        self.expect_expr("g_virtual.y", result_type="char", result_value="'\\x02'")

        self.expect_expr("g_nonvirtual.foo()", result_type="int", result_value="1")
        self.expect_expr("g_nonvirtual.x", result_type="short", result_value="3")
        self.expect_expr(
            "g_nonvirtual.y", result_type="char", result_value="'\\x03'"
        )
        self.expect_expr("g_nonvirtual.z", result_type="int", result_value="4")

        # `frame variable` uses the DIL evaluator by default; exercise the
        # TypeSystemClike frame-variable path directly too (see
        # TestCppSmokeTest.py for the same pattern).
        self.runCmd("settings set target.experimental.use-DIL false")
        self.expect_var_path("g_virtual.x", type="short:3", value="3")
        self.expect_var_path("g_virtual.y", type="char", value="'\\x02'")
        self.expect_var_path("g_nonvirtual.x", type="short:3", value="3")
        self.expect_var_path("g_nonvirtual.y", type="char", value="'\\x03'")
        self.expect_var_path("g_nonvirtual.z", type="int", value="4")
