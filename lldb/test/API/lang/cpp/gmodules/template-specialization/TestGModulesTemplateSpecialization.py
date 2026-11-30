"""
Test template specializations from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesTemplateSpecialization(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "boxed_int", type="Box<int>", children=[ValueCheck(name="value", value="1")]
        )
        self.expect_var_path(
            "uses_box",
            type="UsesBox",
            children=[
                ValueCheck(
                    name="boxed_long",
                    type="Box<long>",
                    children=[ValueCheck(name="value", value="3")],
                ),
                ValueCheck(name="shorts", type="Array<short, 2>"),
            ],
        )
        self.expect_var_path("uses_box.shorts.elements[1]", value="5")
        self.expect_var_path("chars", type="Array<char, 3>")

        frame = self.frame()
        boxed_int = frame.FindVariable("boxed_int").GetType()
        self.assertEqual(boxed_int.GetNumberOfTemplateArguments(), 1)
        self.assertEqual(boxed_int.GetTemplateArgumentType(0).GetName(), "int")
        boxed_long = frame.GetValueForVariablePath("uses_box.boxed_long").GetType()
        self.assertEqual(boxed_long.GetTemplateArgumentType(0).GetName(), "long")
        self.assertEqual(
            frame.FindVariable("chars").GetType().GetNumberOfTemplateArguments(), 2
        )

        self.expect_expr("boxed_int.get()", result_type="int", result_value="1")
        self.expect_expr(
            "uses_box.boxed_long.value", result_type="long", result_value="3"
        )
        self.expect_expr(
            "uses_box.shorts.elements[1]", result_type="short", result_value="5"
        )

    # The object file names the declaration of an explicit specialization with a
    # simple template name ("Box"), while the module's debug info uses the full
    # name ("Box<bool>"), so the definition isn't found in the module.
    @expectedFailureAll(
        bugnumber="gmodules: explicit specialization not found in the module"
    )
    @add_test_categories(["gmodules", "typesystem-clike"])
    def test_explicit_specialization(self):
        self.build_and_run()

        self.expect_var_path(
            "boxed_bool",
            type="Box<bool>",
            children=[ValueCheck(name="bits", value="2")],
        )
        self.assertTrue(
            self.frame().FindVariable("boxed_bool").GetType().IsTypeComplete()
        )
