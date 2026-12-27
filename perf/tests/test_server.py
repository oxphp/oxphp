import os
import socket
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

from perf.matrix import Cell
from perf.server import CommandFailed, Server

# Runs what the container would run on this machine.
DOCKER = """#!/bin/sh
case "$1" in
  exec) shift 2; exec "$@" ;;
  logs) echo "said on stdout"; echo "said on stderr" >&2 ;;
esac
"""


class SilentServerTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        Path(tmp.name, "docker").write_text(DOCKER)
        Path(tmp.name, "docker").chmod(0o755)
        # Connections are completed by the kernel and nobody answers them. It
        # goes away by itself, so a client that waits forever fails the test.
        listener = socket.create_server(("127.0.0.1", 0))
        gone = threading.Timer(8, listener.close)
        gone.start()
        self.addCleanup(listener.close)
        self.addCleanup(gone.cancel)
        for patch in (
            mock.patch.dict(os.environ, {"PATH": f"{tmp.name}:{os.environ['PATH']}"}),
            mock.patch.multiple(
                "perf.server", URL=f"http://127.0.0.1:{listener.getsockname()[1]}",
                READY_SECONDS=2, FIRST_ANSWER_SECONDS=1, ANSWER_SECONDS=1,
            ),
        ):
            patch.start()
            self.addCleanup(patch.stop)
        self.server = Server("img", Cell("counts", "worker", "disable", "hello"), "none")

    def assertGivesUp(self, call):
        start = time.monotonic()
        with self.assertRaises(CommandFailed) as caught:
            call()
        self.assertLess(time.monotonic() - start, 5)
        return str(caught.exception)

    def test_run_of_requests_stops_at_the_first_one_left_unanswered(self):
        self.assertGivesUp(lambda: self.server.load("hello", 1, 1000))

    def test_single_request_left_unanswered_is_given_up(self):
        self.assertGivesUp(lambda: self.server.get("probe"))

    def test_start_is_given_up_and_shows_both_output_streams(self):
        message = self.assertGivesUp(self.server._wait_until_ready)
        self.assertIn("said on stdout", message)
        self.assertIn("said on stderr", message)


if __name__ == "__main__":
    unittest.main()
