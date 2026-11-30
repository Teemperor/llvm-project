"""
Test categories and class extensions of an Objective-C class from a Clang
module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesCategory(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "*account",
            type="Account",
            children=[
                ValueCheck(name="NSObject"),
                ValueCheck(name="_secret", value="6"),
                ValueCheck(name="_balance", value="100"),
                ValueCheck(name="_extensionProperty", value="5"),
            ],
        )

        self.expect_expr(
            "[account balanceWithInterest]", result_type="int", result_value="110"
        )
        self.expect_expr(
            "account.extensionProperty", result_type="int", result_value="5"
        )
        self.expect_expr("account->_secret", result_type="int", result_value="6")
        self.expect_expr("(NSString *)[string shouted]", result_summary='@"HELLO"')
