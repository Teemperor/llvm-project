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
