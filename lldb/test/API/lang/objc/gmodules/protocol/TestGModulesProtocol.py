"""
Test Objective-C protocols from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesProtocol(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "*person",
            type="Person",
            children=[
                ValueCheck(name="NSObject"),
                ValueCheck(name="_years", value="36"),
            ],
        )

        frame = self.frame()
        for name in ["named", "object"]:
            value = frame.FindVariable(name).GetDynamicValue(lldb.eDynamicCanRunTarget)
            self.assertEqual(value.GetTypeName(), "Person *")

        self.expect_expr("person.years", result_type="int", result_value="36")
        self.expect_expr("(int)[named age]", result_type="int", result_value="36")
        self.expect_expr("(NSString *)[named name]", result_summary='@"Ada"')
        self.expect_expr("(NSString *)[object name]", result_summary='@"Ada"')
