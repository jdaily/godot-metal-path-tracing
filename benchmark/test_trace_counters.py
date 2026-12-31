import unittest

from trace_counters import summarize, summarize_wavefront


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

    def test_split_strips_are_summed_per_draw_before_statistics(self):
        # One warm-up and two measured draws. Completion order and slots are unreliable.
        log = "METAL_RT_WAVEFRONT=active\n"
        rows = []
        for frame in (9, 1, 3):
            for height in (544, 536):
                for stage in range(1, 8):
                    rows.append(sample(0, len(rows), frame * stage * 1_000_000).replace("720", str(height)))
        result = summarize_wavefront(log + "".join(reversed(rows)), 3, 1, True, 2, 1080)
        self.assertEqual(result["trace_0"], (2, 4, 6))
        self.assertEqual(result["guides"], (2, 8, 12))
        self.assertEqual(result["shade_2"], (2, 28, 42))

    def test_wavefront_raw_and_invalid_captures(self):
        log = "METAL_RT_WAVEFRONT=active\n" + sample(2, 10) + sample(0, 20)
        self.assertEqual(summarize_wavefront(log, 1, 0, False, 0, 720),
                         {"trace_0": (1, 1, 1), "shade_0": (1, 1, 1)})
        for bad in (log.split("\n", 1)[1], log + sample(4, 30), log.replace("720", "719"),
                    log.replace("1280", "640", 1), log + "timeout waiting for fence"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                summarize_wavefront(bad, 1, 0, False, 0, 720)

    def test_split_rejects_strip_changes_after_warmup(self):
        first = sample(0, 1) + sample(0, 2)
        second = (sample(0, 3) + sample(0, 4)).replace("1280", "640")
        with self.assertRaisesRegex(ValueError, "dimensions changed"):
            summarize_wavefront("METAL_RT_WAVEFRONT=active\n" + first + second, 2, 1, False, 0, 720)
