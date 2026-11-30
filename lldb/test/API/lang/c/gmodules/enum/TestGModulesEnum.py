"""
Test enums from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesEnum(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path("color", type="Color", value="Green")
        self.expect_var_path("sign", type="Signed", value="Negative")
        self.expect_var_path("flags", type="Flags", value="FlagA | FlagC")
        self.expect_var_path("small", type="Small", value="SmallB")
        self.expect_var_path("has_enums.color", value="Blue")
        self.expect_var_path("has_enums.small", value="SmallA")

        self.expect_expr("color", result_type="Color", result_value="Green")
        self.expect_expr("(int)sign", result_type="int", result_value="-5")
        self.expect_expr("sizeof(small)", result_value="1")
        self.expect_expr("has_enums.small", result_type="Small", result_value="SmallA")

        signed_type = self.target().FindFirstType("Signed")
        self.assertEqual(
            {e.GetName(): e.GetValueAsSigned() for e in signed_type.GetEnumMembers()},
            {"Negative": -5, "Positive": 5},
        )
