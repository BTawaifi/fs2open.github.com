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


class ConverterCliTest(unittest.TestCase):
    def test_overlay_writes_only_the_output_and_copies_support_assets(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            custom = root / "CustomMod"
            tables = custom / "data" / "tables"
            tables.mkdir(parents=True)
            ships = tables / "custom-shp.tbm"
            source = b'#Ship Classes\n$Name: Custom Fighter\n$Flags: ( "fighter" )\n#End\n'
            ships.write_bytes(source)
            output = root / "CustomWarp"
            command = [sys.executable, generator.__file__, "--name", "custom",
                       "--out", str(output), str(custom)]
            subprocess.run(command + ["--dry-run"], check=True, capture_output=True)
            self.assertFalse(output.exists())
            subprocess.run(command, check=True, capture_output=True)
            generated = (output / "data/tables/!alcubierre-custom-shp.tbm").read_text()
            self.assertIn("$Name: Custom Fighter", generated)
            self.assertIn("$Warpin native type: Alcubierre", generated)
            self.assertIn("$Warpout native type: Alcubierre", generated)
            self.assertIn("+Capacity: 40", generated)
            for relative in generator.SUPPORT_FILES:
                asset = output / "data" / relative
                self.assertEqual(asset.read_bytes(), (Path(generator.SUPPORT_DIR) / relative).read_bytes())
            self.assertEqual(ships.read_bytes(), source)
            self.assertEqual(len(list(output.rglob("*.*"))), 7)


if __name__ == "__main__":
    unittest.main()
