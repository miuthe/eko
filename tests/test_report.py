"""The verdict must be able to fail: each test breaks one behaviour."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts"))
import report  # noqa: E402

EVENTS = [(1000, "i2c0", "inject", "fault imu errno EIO"), (2000, "i2c0", "inject", "clear")]


def run(bad_from, bad_to, events=EVENTS, extra=()):
    """A 4 s run at 100 Hz, not OK from bad_from to bad_to."""
    samples = [{"t_ms": float(t), "accel_x_g": 0.0,
                "state": "SAFE" if bad_from <= t < bad_to or t in extra else "OK",
                "diag": "bus-error" if bad_from <= t < bad_to or t in extra else "none"}
               for t in range(0, 4000, 10)]
    rows = [dict(zip(("t_ms", "device", "event", "detail"), e)) for e in events]
    return report.judge(samples, rows, 500, 500)


class Verdict(unittest.TestCase):
    def check(self, result, problem, unexplained=0):
        self.assertEqual(result[0][0]["problem"], problem)
        self.assertEqual(len(result[1]), unexplained)

    def test_pass(self):
        faults, unexplained = run(1010, 2100)
        self.assertIsNone(faults[0]["problem"])
        self.assertEqual((faults[0]["detect"], faults[0]["recover"]), (10, 100))
        self.assertEqual(unexplained, [])

    def test_fault_ignored(self):
        self.check(run(9000, 9000), "not detected")

    def test_detected_too_late(self):
        self.check(run(1700, 2100), "not detected")

    def test_never_recovers(self):
        self.check(run(1010, 9000), "did not recover")

    def test_recovers_too_late(self):
        self.check(run(1010, 2700), "recovered too late")

    def test_fault_never_cleared(self):
        self.check(run(1010, 9000, EVENTS[:1]), "never ended")

    def test_false_alarm(self):
        self.check(run(1010, 2100, extra=(3000, 3010)), None, 2)

    def test_killed_driver(self):
        events = [(1000, "i2c0", "kill", "SIGKILL"),
                  (1002, "i2c0", "restart", "pid 7 back in 1.90 ms")]
        faults, _ = run(1010, 1110, events)
        self.assertIsNone(faults[0]["problem"])
        self.assertEqual(faults[0]["restart_ms"], 1.9)

    def test_driver_not_restarted(self):
        self.check(run(1010, 9000, [(1000, "i2c0", "kill", "SIGKILL")]), "never ended")

    def test_no_fault_is_not_a_pass(self):
        with self.assertRaises(report.InputError):
            run(9000, 9000, [(0, "i2c0", "start", "pid 1")])

    def test_bad_files(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "x.csv")
            for text in ("", "t_ms,state\n", "t_ms,accel_x_g,state,diag\n1,2\n",
                         "t_ms,accel_x_g,state,diag\nx,0,OK,none\n",
                         "t_ms,accel_x_g,state,diag\n1,0,LOST,none\n"):
                with open(path, "w", encoding="utf-8") as fp:
                    fp.write(text)
                with self.assertRaises(report.InputError):
                    report.load(path, ("t_ms", "accel_x_g", "state", "diag"))


if __name__ == "__main__":
    unittest.main()
