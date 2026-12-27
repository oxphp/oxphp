import unittest

from perf.parse import UnknownThread, callgrind_roles, comms, role, scheduler_lwps, strace_roles

SCHED = (
    "sched status:\n  running_tid=1\n\n"
    "Thread 1: status = VgTs_Runnable (lwpid 1)\n==1==    at 0x4E3CAE8: clock_gettime\n"
    "Thread 4: status = VgTs_WaitSys syscall 98 (lwpid 15)\n"
)
NAMES = {
    1: "callgrind-amd64",
    13: "tracing-appende",
    14: "oxphp-superviso",
    15: "php-worker-0",
    21: "async-worker-0",
    22: "tokio-rt-worker",
}


class ParseTest(unittest.TestCase):
    def test_scheduler_maps_valgrind_threads_to_lwps(self):
        self.assertEqual(scheduler_lwps(SCHED), {1: 1, 4: 15})

    def test_slot_of_a_finished_thread_is_not_a_thread(self):
        self.assertEqual(scheduler_lwps("Thread 5: status = VgTs_Empty (lwpid 0)\n"), {})

    def test_comms(self):
        self.assertEqual(comms("1 oxphp\n15 php-worker-0\n"), {1: "oxphp", 15: "php-worker-0"})

    def test_roles(self):
        self.assertEqual(
            [role(NAMES[t], main=t == 1) for t in NAMES],
            ["runtime", "other", "other", "php", "async", "runtime"],
        )
        for comm in (None, "surprise"):
            with self.assertRaises(UnknownThread):
                role(comm, main=False)

    def test_callgrind_sums_by_role(self):
        dumps = ["thread: 1\ntotals: 1439407\n", "thread: 4\ntotals: 5205566\n"]
        self.assertEqual(callgrind_roles(dumps, {1: 1, 4: 15}, NAMES), {"runtime": 1439407, "php": 5205566})

    def test_idle_thread_without_a_name_is_ignored_but_a_busy_one_is_not(self):
        self.assertEqual(callgrind_roles(["thread: 9\ntotals: 0\n"], {}, NAMES), {})
        with self.assertRaises(UnknownThread):
            callgrind_roles(["thread: 9\ntotals: 1\n"], {}, NAMES)

    def test_strace_counts_each_call_once(self):
        lines = [
            "15 futex(0x1, FUTEX_WAIT <unfinished ...>",
            '1 recvfrom(9, "GET", 8192) = 80',
            "15 <... futex resumed>) = 0",
            "15 --- SIGPROF {si_signo=SIGPROF} ---",
            '15 write(7, "\\1", 8) = 8',
        ]
        self.assertEqual(
            strace_roles(lines, NAMES),
            {"php": {"futex": 1, "write": 1}, "runtime": {"recvfrom": 1}},
        )

    def test_wakeup_is_told_from_a_write(self):
        lines = [
            r'9 write(7, "\1\0\0\0\0\0\0\0", 8) = 8',
            r'9 write(7, "\1\0\0\0\0\0\0\0", 8 <unfinished ...>',
            r'9 write(7, "12345678", 8) = 8',
        ]
        self.assertEqual(strace_roles(lines, {9: "php-worker-0"}), {"php": {"wakeup": 2, "write": 1}})

    def test_strace_names_a_thread_born_and_gone_during_the_run(self):
        lines = ['30 prctl(PR_SET_NAME, "tokio-rt-worker") = 0', "30 exit(0) = ?"]
        self.assertEqual(strace_roles(lines, NAMES), {"runtime": {"prctl": 1, "exit": 1}})


if __name__ == "__main__":
    unittest.main()
