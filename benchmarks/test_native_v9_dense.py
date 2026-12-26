"""Check the archived, full-geometry native-v9-dense runs without allocating member files."""

from pathlib import Path
import re
import unittest


DATA = Path(__file__).resolve().parents[1] / "docs/evidence/native-v9-dense-four"
ZONES = 51632 - 4
KEYS = ZONES * 4096
USED = 3356641


class DenseRecovery(unittest.TestCase):
    def check_run(self, name, lanes, missing):
        layout = "raid6" if name == "control" else name
        stride = 1 << (lanes - 1).bit_length()
        lines = (DATA / (name + ".log")).read_text(encoding="ascii").splitlines()
        expected = "36bca587f79fedf30063952fb9991ecf15639285" if name == "control" else (
            "7ceb55dbfef18c332675881b85c198e3f60c23a7")
        self.assertEqual(lines[0], f"revision={expected}")
        for line, path in zip(lines[1:5], ("benchmarks/native-v9-dense.cpp", "tests/support/dense_index.hpp",
                                          "src/meta/paged_index.cpp", "dense"), strict=True):
            self.assertRegex(line, rf"^[0-9a-f]{{64}}  {re.escape(path)}$")
        self.assertEqual(lines[5], f"layout={layout} rotate={int(layout == 'raid5')} zones={ZONES} "
                         f"physical={ZONES + 4} keys={KEYS} logical_bytes={KEYS * lanes * 65536} "
                         f"address_bytes={KEYS * stride * 65536} scratch_budget=57142689792")
        replay = "degraded" if missing else "replay"
        phases = ["reference", "seed", "seal", "bad_map", "bad_index", "torn", "excess_loss", replay,
                  "fold", "cold"]
        sections = {}
        for line in lines[6:-1]:
            if line.startswith("phase="):
                key = line[6:]
                self.assertNotIn(key, sections)
                sections[key] = []
            else:
                sections[key].append(line)
        self.assertEqual(list(sections), phases)
        for phase, rows in sections.items():
            self.assertRegex(rows[-1], rf"^ok={phase} seconds=[0-9]+(?:\.[0-9]+)? peak_kib=[1-9][0-9]*$")
        self.assertEqual(sections["reference"][0], "native_reference_shards=1536 native_reference_keys=384")
        self.assertTrue(sections["seed"][-2].startswith(f"checkpoint=206 entries={KEYS - 1} "))
        for phase in ("seal", "bad_map", "bad_index", "torn", replay, "fold"):
            self.assertEqual(sections[phase][0], f"checkpoint_entries={KEYS - 1}")
        self.assertIn("rejected=no valid replica for native map page map_hits=4 index_hits=0", sections["bad_map"])
        self.assertIn("rejected=no valid HDD copy of index page map_hits=0 index_hits=4", sections["bad_index"])
        self.assertRegex(sections["torn"][1], r"^cut_at=[1-9][0-9]* prefix=512 request=12288$")
        self.assertIn("rejected=interrupted recovery checkpoint map_hits=0 index_hits=0", sections["torn"])
        self.assertIn(f"missing={missing + 1} assembly=rejected", sections["excess_loss"])
        self.assertIn("map_hits=1 index_hits=2", sections[replay])
        self.assertIn(f"verified_final_shards=4 recovered_bad_data={missing} rejected_bad_data={missing + 1}",
                      sections["cold"])
        self.assertEqual(sections["cold"][-2], f"checkpoint_entries={KEYS}")
        reads = {}
        for phase, epoch, writable, absent in (("seal", 208, 1, 0), (replay, 209, 0, missing),
                                              ("fold", 209, 1, 0), ("cold", 210, 0, 0)):
            opened, = [r for r in sections[phase] if r.startswith("epoch=")]
            self.assertRegex(opened, rf"^epoch={epoch} writable={writable} missing={absent} "
                                     r"open_s=[0-9]+(?:\.[0-9]+)? open_peak_kib=[1-9][0-9]*$")
            stats, = [r for r in sections[phase] if r.startswith("owners=")]
            match = re.fullmatch(rf"owners={ZONES} entries={KEYS} used={USED} read_pages=([0-9]+) "
                                 r"verified_stripes=268 exhaustive_keys=0", stats)
            self.assertIsNotNone(match)
            reads[phase] = int(match[1])
            self.assertGreaterEqual(reads[phase], USED)
        self.assertEqual(reads["seal"], USED + 4)
        self.assertEqual(reads["seal"], reads["fold"])
        self.assertEqual(reads["cold"], USED + 5)
        self.assertRegex(lines[-1], r"^allocated_bytes=[1-9][0-9]*$")
        self.assertLessEqual(int(lines[-1].split("=")[1]), 57142689792)
        return lines[:5], reads[replay]

    def test_complete_set(self):
        control, old = self.check_run("control", 2, 2)
        version, new = self.check_run("raid6", 2, 2)
        self.assertEqual(control[1:3], version[1:3])
        self.assertNotEqual(control[3], version[3])
        self.assertLess(new, old)
        for layout, lanes, missing in (("raid0", 4, 0), ("raid10", 2, 1), ("raid5", 3, 1)):
            with self.subTest(layout=layout):
                self.assertEqual(self.check_run(layout, lanes, missing)[0], version)


if __name__ == "__main__":
    unittest.main()
