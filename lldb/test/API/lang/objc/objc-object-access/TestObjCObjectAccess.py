"""
Test accessing Objective-C objects via the SB API and 'frame variable'.

Every check runs directly after the process stopped, so that the access under
test is the first thing that needs information from the Objective-C runtime.
This means LLDB has to fetch the runtime's class information as part of the
access, which is what these tests exercise (e.g., this previously deadlocked
when LLDB tried to run code in the process while holding a Module's lock).
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestObjCObjectAccess(TestBase):
    NO_DEBUG_INFO_TESTCASE = True

    def setUp(self):
        TestBase.setUp(self)
        self.build()
        (self.target, self.process, _, self.bkpt) = lldbutil.run_to_source_breakpoint(
            self, "// break here", lldb.SBFileSpec("main.m")
        )

    def fresh_frame(self):
        """Continue to the next stop and return the stopped frame."""
        threads = lldbutil.continue_to_breakpoint(self.process, self.bkpt)
        self.assertEqual(len(threads), 1)
        return threads[0].GetFrameAtIndex(0)

    def check_derived(self, value):
        self.assertSuccess(value.GetError())
        self.assertEqual(
            value.GetChildMemberWithName("_base_value").GetValueAsSigned(), 1
        )
        self.assertEqual(
            value.GetChildMemberWithName("_letter").GetValueAsSigned(), ord("x")
        )
        self.assertEqual(
            value.GetChildMemberWithName("_impl_value").GetValueAsSigned(), 3
        )

    @add_test_categories(["objc"])
    def test_dereference(self):
        for dynamic in [lldb.eNoDynamicValues, lldb.eDynamicDontRunTarget]:
            frame = self.fresh_frame()
            obj = frame.FindVariable("obj", dynamic)
            self.check_derived(obj.Dereference())

    @add_test_categories(["objc"])
    def test_dereference_base_ptr(self):
        # Dereferencing a pointer to the base class with dynamic types enabled
        # needs to find the real class of the object via the runtime.
        frame = self.fresh_frame()
        base_ptr = frame.FindVariable("base_ptr", lldb.eDynamicDontRunTarget)
        self.check_derived(base_ptr.Dereference())

        frame = self.fresh_frame()
        base_ptr = frame.FindVariable("base_ptr", lldb.eNoDynamicValues)
        deref = base_ptr.Dereference()
        self.assertSuccess(deref.GetError())
        self.assertEqual(
            deref.GetChildMemberWithName("_base_value").GetValueAsSigned(), 1
        )

    @add_test_categories(["objc"])
    def test_child_through_pointer(self):
        for dynamic in [lldb.eNoDynamicValues, lldb.eDynamicDontRunTarget]:
            frame = self.fresh_frame()
            obj = frame.FindVariable("obj", dynamic)
            self.assertEqual(
                obj.GetChildMemberWithName("_impl_value").GetValueAsSigned(), 3
            )

    @add_test_categories(["objc"])
    def test_children_by_index(self):
        frame = self.fresh_frame()
        deref = frame.FindVariable("obj", lldb.eNoDynamicValues).Dereference()
        names = [deref.GetChildAtIndex(i).GetName() for i in range(deref.GetNumChildren())]
        self.assertIn("_derived_value", names)
        self.assertIn("_letter", names)
        self.assertIn("_impl_value", names)

    @add_test_categories(["objc"])
    def test_byte_size(self):
        frame = self.fresh_frame()
        deref = frame.FindVariable("obj", lldb.eNoDynamicValues).Dereference()
        self.assertGreater(deref.GetByteSize(), 0)

    @add_test_categories(["objc"])
    def test_value_for_variable_path(self):
        for dynamic in [lldb.eNoDynamicValues, lldb.eDynamicDontRunTarget]:
            frame = self.fresh_frame()
            value = frame.GetValueForVariablePath("obj->_impl_value", dynamic)
            self.assertEqual(value.GetValueAsSigned(), 3)

            frame = self.fresh_frame()
            self.check_derived(frame.GetValueForVariablePath("*obj", dynamic))

    @add_test_categories(["objc"])
    def test_frame_variable(self):
        for dynamic in ["no-dynamic-values", "no-run-target"]:
            self.fresh_frame()
            self.expect(
                "frame variable --dynamic-type " + dynamic + " *obj",
                substrs=["_base_value = 1", "_letter = 'x'", "_impl_value = 3"],
            )

            self.fresh_frame()
            self.expect(
                "frame variable --dynamic-type " + dynamic + " obj->_impl_value",
                substrs=["_impl_value = 3"],
            )

            self.fresh_frame()
            self.expect(
                "frame variable --dynamic-type " + dynamic + " *base_ptr",
                substrs=["_base_value = 1"],
            )

    @add_test_categories(["objc"])
    def test_frame_variable_raw(self):
        self.fresh_frame()
        self.expect(
            "frame variable --raw-output --dynamic-type no-dynamic-values *obj",
            substrs=["_impl_value = 3"],
        )
