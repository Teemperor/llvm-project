import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class SubroutineTypeCycleTestCase(TestBase):
    NO_DEBUG_INFO_TESTCASE = True

    def start_listening_for_errors(self):
        broadcaster = self.dbg.GetBroadcaster()
        listener = lldbutil.start_listening_from(
            broadcaster, lldb.SBDebugger.eBroadcastBitError
        )
        return broadcaster, listener

    def check_error_reported(self, broadcaster, listener):
        event = lldbutil.fetch_next_event(self, listener, broadcaster)
        diagnostic = lldb.SBDebugger.GetDiagnosticFromEvent(event)
        self.assertIn(
            "DW_TAG_subprogram 'erase<lambda>' has a return or parameter type "
            "that cannot be resolved",
            diagnostic.GetValueForKey("message").GetStringValue(1024),
        )

    @skipIf(compiler="gcc")
    def test(self):
        """A function type whose parameter type is already being resolved
        further up the stack cannot be built. Check that this is reported
        instead of crashing."""
        self.build()
        broadcaster, listener = self.start_listening_for_errors()
        self.createTestTarget()

        self.expect(
            "image lookup -v -n erase_lambda",
            patterns=['Function: id = .*, name = ".*erase<lambda>'],
        )

        self.check_error_reported(broadcaster, listener)

    @skipIf(compiler="gcc")
    def test_breakpoint_by_file_and_line(self):
        """Setting a breakpoint by file and line resolves the type of each
        matching function to find its declaration line. Check that the
        function type that cannot be built is reported instead of crashing."""
        self.build()
        broadcaster, listener = self.start_listening_for_errors()
        target = self.createTestTarget()

        bkpt = target.BreakpointCreateByLocation("a.cpp", 4)
        self.assertTrue(bkpt.IsValid(), VALID_BREAKPOINT)
        self.assertEqual(bkpt.GetNumLocations(), 1)
        self.assertEqual(
            bkpt.GetLocationAtIndex(0).GetAddress().GetFunction().GetName(),
            "erase<lambda>",
        )

        self.check_error_reported(broadcaster, listener)
