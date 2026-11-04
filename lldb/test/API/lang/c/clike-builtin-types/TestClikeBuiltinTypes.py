"""
Test the builtin types that TypeSystemClike synthesizes on demand.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestCase(TestBase):
    NO_DEBUG_INFO_TESTCASE = True

    @add_test_categories(["typesystem-clike"])
    def test_sizeof(self):
        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "break here", lldb.SBFileSpec("main.c")
        )
        self.expect_var_path("sizeof(c)", value="1", type="__size_t")
        self.expect_var_path("sizeof(s)", value="2", type="__size_t")
        self.expect_var_path("sizeof(d)", value="8", type="__size_t")

    @add_test_categories(["typesystem-clike"])
    def test_pointer_difference(self):
        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "break here", lldb.SBFileSpec("main.c")
        )
        self.expect_var_path("p1 - p0", value="1", type="__ptrdiff_t")
        self.expect_var_path("p0 - p1", value="-1", type="__ptrdiff_t")

    @add_test_categories(["typesystem-clike"])
    def test_bitint(self):
        self.build()
        target = self.dbg.CreateTarget(self.getBuildArtifact("a.out"))
        self.assertTrue(target, VALID_TARGET)

        signed = target.FindFirstType("_BitInt(65)")
        self.assertEqual(signed.name, "_BitInt(65)")
        self.assertEqual(signed.size, 16)
        self.assertTrue(signed.GetTypeFlags() & lldb.eTypeIsSigned)

        unsigned = target.FindFirstType("unsigned _BitInt(7)")
        self.assertEqual(unsigned.name, "unsigned _BitInt(7)")
        self.assertEqual(unsigned.size, 1)
        self.assertFalse(unsigned.GetTypeFlags() & lldb.eTypeIsSigned)

        self.assertFalse(target.FindFirstType("_BitInt"))
        self.assertFalse(target.FindFirstType("_BitInt()"))
        self.assertFalse(target.FindFirstType("_BitInt(65"))
        self.assertFalse(target.FindFirstType("_BitInt(0x41)"))
