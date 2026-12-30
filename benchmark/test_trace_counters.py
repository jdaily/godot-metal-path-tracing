import unittest

from trace_counters import summarize


def sample(slot: int, start: int, duration: int = 1_000_000) -> str:
    return f"METAL_RT_ENCODER size=1280x720 slot={slot} start={start} duration={duration}\n"


class TraceCountersTest(unittest.TestCase):
    def test_slots_can_change_after_warmup_and_callbacks_can_arrive_late(self):
        log = sample(6, 40, 2_000_000) + sample(20, 10) + sample(22, 20) + sample(4, 30)
        result = summarize(log, frames=2, warmup=1, guides=True)
        self.assertEqual(result, {"trace": (1, 1, 1), "guides": (1, 2, 2)})

    def test_raw(self):
        self.assertEqual(summarize(sample(8, 10), 1, 0, False), {"trace": (1, 1, 1)})

    def test_incomplete_or_ambiguous_capture(self):
        first = sample(2, 10)
        for second in ("", sample(6, 20), sample(4, 10), sample(4, 20, 0),
                       sample(4, 20).replace("1280", "640"), sample(4, 20) + "ERROR: fault"):
            with self.subTest(second=second), self.assertRaises(ValueError):
                summarize(first + second, 1, 0, True)
