import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class UniqueTypesLocalLambdaTestCase(TestBase):
    def test(self):
        """
        Parse a member function template instantiated with a lambda that is
        local to a method of a class uniqued to its definition in another
        compile unit. Completing that class completes a member type uniqued
        in the opposite direction, which reaches the template's in-class
        declaration while its parameter type is still being resolved.
        """
        self.build()
        target = self.createTestTarget()

        def get_function_type(name):
            sc_list = target.FindFunctions(name)
            self.assertEqual(sc_list.GetSize(), 1, name)
            function = sc_list[0].GetFunction()
            self.assertTrue(function, name)
            return function.GetType()

        # The order matters: C must be parsed from other.cpp first and M
        # from main.cpp first.
        self.assertTrue(get_function_type("touch_c"))
        self.assertTrue(get_function_type("touch_m"))

        line = line_number("common.h", "// break in each")
        bkpt = target.BreakpointCreateByLocation("common.h", line)
        self.assertEqual(bkpt.GetNumLocations(), 1)

        lldbutil.run_to_breakpoint_do_run(self, target, bkpt)
        self.expect_expr("x", result_type="int", result_value="1")
