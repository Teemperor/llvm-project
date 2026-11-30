"""
Test scoped enums from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesScopedEnum(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path("color", type="Color", value="Blue")
        self.expect_var_path("sign", type="ns::Signed", value="Min")
        self.expect_var_path("holder.mode", type="Holder::Mode", value="On")
        self.expect_var_path("mode", type="Holder::Mode", value="Off")

        self.expect_expr("color", result_type="Color", result_value="Blue")
        self.expect_expr("sign", result_type="ns::Signed", result_value="Min")
        self.expect_expr("sizeof(color)", result_value="1")
        self.expect_expr("(int)Color::Green", result_type="int", result_value="1")

        signed_type = self.target().FindFirstType("ns::Signed")
        self.assertEqual(
            {e.GetName(): e.GetValueAsSigned() for e in signed_type.GetEnumMembers()},
            {"Min": -9000000000, "Max": 9000000000},
        )
