import unittest

import fullscale as f
import steady


class Scale(unittest.TestCase):
    def test_recovery(self):
        stats = f.exercise()
        self.assertEqual(stats["verified"], 51632)
        self.assertLessEqual(stats["cold_pages"], 128)
        self.assertEqual(stats["peak_pages"], 32)
        for width in f.LAYOUTS.values():
            profile = f.budget(width)
            self.assertLess(profile["native_cmr_mib"], 131 * 1024)
            self.assertFalse(profile["translated_cmr_fits"])
            self.assertLess(profile["memory_mib"], 2048)
        with self.assertRaises(ValueError):
            f.replay_cost(f.LOG_BYTES + 1, 0)

    def test_reject_bad_pointer_and_corruption(self):
        t = f.Table({}, {})
        with self.assertRaises(ValueError):
            t.stage({0: (0,0,0,0,1,7,8,1)}, 1)
        root = t.stage({0: (0,0,0,0,1,8,7,1)}, 1)
        t.media[0,1] = bytes(f.PAGE)
        with self.assertRaises(ValueError):
            f.Table(t.media,root).read(0)

    def test_matched_rounds(self):
        cases = list(steady.acceptance_cases())
        self.assertEqual(len({c[0] for c in cases}), 18)
        for mib in (512,16384):
            group = [c for c in cases if c[3] == mib]
            for i in range(3):
                self.assertEqual({c[1] for c in group[i::3]}, set(steady.MODES))
            self.assertTrue(all(c[4] == group[0][4] for c in group))

    def test_longrun(self):
        import longrun
        self.assertEqual(longrun.profile("raid6", "raw"), 64 << 30)
        lines = [f"member_latency slot=0 op={op} 12=99 28=1" for op in ("read", "write", "flush")]
        stats = list(longrun.members(lines, 1))
        self.assertEqual(stats[0]["p99_ns_upper"], 12)
        self.assertEqual(stats[2]["p999_ns_upper"], 28)
        with self.assertRaises(ValueError):
            list(longrun.members(lines[:-1], 1))
        with self.assertRaises(ValueError):
            list(longrun.members(lines + lines, 1))
        self.assertEqual(longrun.foreground([12]*99+[28], 1400)["read_4k_p99_ns"], 12)

    def test_cut_witness(self):
        import powercheck
        common = dict(run="test", array="demo", members=list("abcd"))
        witness = dict(**common, boot="a", stripe_blocks=32, event="physical-cut", outside_power_domain=True,
                       wp=[16]*4, ack=[dict(lba=0, op="flush", sha256=["a"*64]*32),
                                       dict(lba=32, op="fua", sha256=["b"*64])])
        recovery = dict(**common, boot="b", wp_before_repair=[32,16,16,16], cache_attached=False,
                        durable_blocks=33, scrub="pass", sha256={str(i):"a"*64 for i in range(32)})
        recovery["sha256"]["32"] = "b"*64
        self.assertEqual(powercheck.check(witness, recovery)["verified_blocks"], 33)
        for change in [dict(boot="a"), dict(sha256={}), dict(cache_attached=True),
                       dict(wp_before_repair=[16]*4), dict(durable_blocks=32)]:
            with self.assertRaises(ValueError):
                powercheck.check(witness, recovery | change)
        with self.assertRaises(ValueError):
            powercheck.check(witness | dict(event="SIGKILL"), recovery)
