"""Check the archived measurement, its fixed schedule and paired phase bounds."""

import csv
import io
from pathlib import Path
import unittest

import shorafs_overlap as overlap


ROOT = Path(__file__).parent / "results"


class Overlap(unittest.TestCase):
    def setUp(self):
        self.input = (ROOT / "s6-append-overlap.csv").read_text()

    def test_replay(self):
        output = io.StringIO()
        overlap.report(io.StringIO(self.input), output)
        self.assertEqual(output.getvalue(), (ROOT / "s6-append-overlap-summary.csv").read_text())

    def test_incomplete(self):
        with self.assertRaisesRegex(ValueError, "incomplete"):
            overlap.results(io.StringIO(self.input.rsplit("\n", 2)[0]))

    def test_mislabelled_or_inconsistent_row(self):
        for key, value, message in (
            ("rep", "2", "order"), ("variant", "exp", "order"),
            ("layout", "raid6", "unknown"), ("cold_bytes", "1024", "geometry"),
            ("member_bytes", "0", "geometry"), ("tickets", "1", "geometry"),
            ("data_crc_ns", "-1", "invalid append row"), ("other_ns", "0", "phase"),
            ("hold_ns", "9999999999", "phase"), ("busy_ns", "0", "interval"),
            ("overlap_ns", "99999999", "interval"), ("peak", "5", "interval"),
        ):
            with self.subTest(key=key):
                rows = list(csv.reader(io.StringIO(self.input)))
                rows[1][rows[0].index(key)] = value
                source = io.StringIO()
                csv.writer(source, lineterminator="\n").writerows(rows)
                source.seek(0)
                with self.assertRaisesRegex(ValueError, message):
                    overlap.results(source)


if __name__ == "__main__":
    unittest.main()
