"""Isolated table-generator regression tests (no FreeSpace executable)."""

import sys
import subprocess
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import make_alcubierre_mod as generator


class LegacyCaseTest(unittest.TestCase):
    def test_case_insensitive_tokens_and_class_identity(self):
        with tempfile.TemporaryDirectory() as work:
            upper = Path(work) / "upper-shp.tbm"
            lower = Path(work) / "lower-shp.tbm"
            upper.write_text(
                "#SHIP CLASSES\n$name: @Gtf Ulysses\n$name: GTF Ulysses#Test\n"
                "$name: gtb Ursa\n#end\n",
                encoding="ascii",
            )
            lower.write_text(
                '#Ship Classes\n$NAME: GTF ULYSSES\n$fLaGs: ( "Capital" )\n#End\n',
                encoding="ascii",
            )
            capacities, rule, _ = generator.collect_classes([str(upper), str(lower)], [])
            self.assertEqual(capacities, {"@Gtf Ulysses": 2600, "GTF Ulysses#Test": 2600, "gtb Ursa": 60})
            self.assertEqual(rule, {"@Gtf Ulysses": "flags", "GTF Ulysses#Test": "base", "gtb Ursa": "name"})

    def test_qualified_warp_and_buffer_override(self):
        with tempfile.TemporaryDirectory() as work:
            existing = Path(work) / "existing-shp.tbm"
            existing.write_text(
                "#ship classes\n$name: gtf ulysses\n$alcubierre buffer: yes\n+capacity: 123\n"
                "$Elsewhere: 123\n+Duration: 999\n#End\n",
                encoding="ascii",
            )
            kept = generator.kept_buffer_lines(existing)
            table = generator.ship_table_text({"GTF Ulysses": 40}, True, kept)
            self.assertIn("$Warpout native type: Alcubierre", table)
            self.assertIn("+capacity: 123", table)
            self.assertNotIn("+Duration: 999", table)
            for flag in (True, False):
                planned = dict(generator.planned_files(work, "test", table.encode("ascii"), flag))
                mod_settings = Path(work) / "data" / "tables" / "!alcubierre-test-mod.tbm"
                contents = planned[str(mod_settings)]
                if flag:
                    self.assertIn(b"$Enable Alcubierre Interfaces: YES", contents)
                else:
                    self.assertNotIn(b"$Enable Alcubierre Interfaces:", contents)


class EvidenceValidityTest(unittest.TestCase):
    def test_summary_rejects_unmarked_and_error_tainted_results(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            missing = root / "t-a-full-opengl-r1"
            error = root / "t-a-full-opengl-r2"
            for run in (missing, error):
                run.mkdir()
                # A stale or interrupted run can have files without valid provenance.
                (run / "perf.csv").write_text("must not parse\n", encoding="ascii")
            (error / "valid.txt").write_text("valid\n", encoding="ascii")
            (root / f"{error.name}.error.txt").write_text("simulated failure\n", encoding="ascii")
            result = subprocess.run([sys.executable, str(Path(__file__).with_name("matrix_summary.py")), str(root)],
                                    capture_output=True)
            self.assertEqual(result.returncode, 1)
            report = (root / "summary.md").read_text(encoding="utf-8")
            self.assertIn("No valid timing runs.", report)
            self.assertIn(f"{missing.name} INVALID: no validity marker", report)
            self.assertIn(f"{error.name} INVALID: runner error", report)


if __name__ == "__main__":
    unittest.main()
