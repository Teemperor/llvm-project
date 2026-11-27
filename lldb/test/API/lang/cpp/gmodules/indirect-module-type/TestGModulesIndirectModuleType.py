"""
Test completing a record from a Clang module (-gmodules) that is reached only
through a type of another module's debug info: `l` is described by the
program's debug info, `*l.po` and `*l.po->pi` by the module's. The record has to
be completed (and its member functions parsed) from the module's debug info,
whichever type the query started at.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestGModulesIndirectModuleType(TestBase):
    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "// break here", lldb.SBFileSpec("main.cpp")
        )

        self.expect_var_path(
            "*l.po->pi", type="Inner", children=[ValueCheck(name="q", value="42")]
        )
        self.expect_var_path("l.po->pi->q", type="int", value="42")

        inner_type = self.frame().GetValueForVariablePath("*l.po->pi").GetType()
        self.assertTrue(inner_type.IsTypeComplete())
        member_functions = [
            inner_type.GetMemberFunctionAtIndex(i).GetName()
            for i in range(inner_type.GetNumberOfMemberFunctions())
        ]
        self.assertIn("get", member_functions)
