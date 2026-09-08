"""
Test GetRuntimeCompletedObjCType when reached from GetNumChildren/
GetChildAtIndex, which hold the TypeSystemClike lock, for ivars only known to
the ObjC runtime. Blocking in a syscall first keeps the runtime's isa map cold,
so it is built from inside the locked call.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class RuntimeCompletionInSyscallTestCase(TestBase):
    @skipUnlessDarwin
    @expectedFailureNetBSD
    def test_frame_variable_children(self):
        self.build()

        # Stop once `object` is actually initialized (a plain source
        # breakpoint -- resolving it does not touch the ObjC runtime), so the
        # interrupt below cannot land before the assignment and see `object`
        # still NULL.
        target, process, thread, bkpt = lldbutil.run_to_source_breakpoint(
            self, "// breakpoint1", lldb.SBFileSpec("main.mm")
        )
        target.BreakpointDelete(bkpt.GetID())

        listener = self.dbg.GetListener()
        self.dbg.SetAsync(True)
        process.Continue()

        event = lldb.SBEvent()
        # Give the child enough time to reach the syscall, while clearing out
        # all the pending events. The last WaitForEvent call times out after
        # 2 seconds.
        while listener.WaitForEvent(2, event):
            pass

        self.assertEqual(process.GetState(), lldb.eStateRunning, "Process is running")

        process.SendAsyncInterrupt()
        while listener.WaitForEvent(2, event):
            pass

        self.assertEqual(process.GetState(), lldb.eStateStopped, PROCESS_STOPPED)

        # HiddenClass's ivars are not in the debug info (HiddenClass.m is -g0),
        # so enumerating them via the SB API reaches GetRuntimeCompletedObjCType
        # while TypeSystemClike's lock is held. Use a global since the interrupt
        # may leave the selected frame inside the sleep syscall.
        object_val = target.FindFirstGlobalVariable("object")
        self.assertTrue(object_val.IsValid())
        self.assertEqual(object_val.GetNumChildren(), 3)

        children_by_name = {
            object_val.GetChildAtIndex(i).GetName(): object_val.GetChildAtIndex(i)
            for i in range(object_val.GetNumChildren())
        }
        self.assertIn("foo", children_by_name, "foo (runtime-only ivar) not found")
        self.assertEqual(children_by_name["foo"].GetValueAsUnsigned(), 2)
        self.assertIn("bar", children_by_name, "bar (runtime-only ivar) not found")
        self.assertEqual(children_by_name["bar"].GetValueAsUnsigned(), 3)

        # Let the inferior fall out of its wait loop and exit.
        release_flag = target.FindFirstGlobalVariable("release_flag")
        release_flag.SetValueFromCString("1")
        process.Continue()
        while listener.WaitForEvent(10, event):
            new_state = lldb.SBProcess.GetStateFromEvent(event)
            if new_state == lldb.eStateExited:
                break
        self.assertState(process.GetState(), lldb.eStateExited)
