"""Isolated table-generator regression tests (no FreeSpace executable)."""

import struct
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


class TablePriorityTest(unittest.TestCase):
    @staticmethod
    def make_vp(path, name, data):
        def entry(name, offset=0, size=0, timestamp=0):
            return struct.pack("<ii32si", offset, size, name.encode("ascii"), timestamp)

        entries = (entry("data"), entry("tables"), entry(name, 16, len(data), 1), entry(".."), entry(".."))
        path.write_bytes(struct.pack("<4siii", b"VPVP", 2, 16 + len(data), len(entries)) + data + b"".join(entries))

    def test_case_insensitive_shadowing_across_loose_and_vp_sources(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            high = root / "High"
            low = root / "Low"
            for source in (high, low):
                (source / "data/tables").mkdir(parents=True)

            visible = high / "data/tables/Custom-shp.tbm"
            visible.write_bytes(b"#Ship Classes\n$Name: Custom\n#End\n")
            shadowed = b'#Ship Classes\n$Name: Custom\n$Flags: ( "capital" )\n$Name: Hidden\n#End\n'
            self.make_vp(high / "a.vp", "CUSTOM-shp.tbm", shadowed)
            (low / "data/tables/custom-shp.tbm").write_bytes(shadowed)
            self.make_vp(high / "b.vp", "ships.tbl", b"#Ship Classes\n$Name: Archive A\n#End\n")
            self.make_vp(high / "Z.vp", "SHIPS.tbl", b"#Ship Classes\n$Name: Archive Z\n#End\n")
            (low / "data/tables/other-shp.tbm").write_bytes(b"#Ship Classes\n$Name: Unrelated\n#End\n")

            capacities, rules, _ = generator.collect_classes([str(high), str(low)], [])
            self.assertEqual(capacities, {"Custom": 400, "Archive A": 400, "Unrelated": 400})
            self.assertEqual(rules["Custom"], "name")


class ConverterCliTest(unittest.TestCase):
    def test_malformed_vp_fails_before_writing(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            archive = root / "broken.vp"
            output = root / "Overlay"
            command = [sys.executable, generator.__file__, "--out", str(output), str(archive)]
            truncated = struct.pack("<4siii", b"VPVP", 2, 16, 1)
            for data, message in (
                (b"VPVP", b"truncated header"),
                (truncated, b"truncated directory"),
                (truncated + struct.pack("<ii32si", -1, 0, b"empty-shp.tbm", 1), b"invalid data range"),
                (truncated + struct.pack("<ii32si", 16, 1, b"ships.tbl", 1), b"invalid data range"),
            ):
                with self.subTest(message=message):
                    archive.write_bytes(data)
                    result = subprocess.run(command, capture_output=True)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(b"malformed VP", result.stderr)
                    self.assertIn(message, result.stderr)
                    self.assertNotIn(b"Traceback", result.stderr)
                    self.assertFalse(output.exists())
                    self.assertEqual(archive.read_bytes(), data)

    def test_separate_output_allows_child_of_root_but_never_overwrites_input(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            tables = root / "data/tables"
            tables.mkdir(parents=True)
            source = tables / "ships.tbl"
            contents = b"#Ship Classes\n$Name: Player\n#End\n"
            source.write_bytes(contents)
            command = [sys.executable, generator.__file__, "--force", "--out"]
            result = subprocess.run(command + [".", str(root)], cwd=root, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"--out must be separate", result.stderr)
            self.assertEqual(list(tables.iterdir()), [source])

            subprocess.run(command + ["WarpOverlay", "."], cwd=root, capture_output=True, check=True)
            generated = root / "WarpOverlay/data/tables/!alcubierre-mod-shp.tbm"
            before = generated.read_bytes()
            result = subprocess.run(command + ["WarpOverlay", str(generated)], cwd=root, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"output file would overwrite an input", result.stderr)
            self.assertEqual(generated.read_bytes(), before)
            self.assertEqual(source.read_bytes(), contents)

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
            self.assertIn("+Energy Drain: 0", generated)
            for relative in generator.SUPPORT_FILES:
                asset = output / "data" / relative
                self.assertEqual(asset.read_bytes(), (Path(generator.SUPPORT_DIR) / relative).read_bytes())
            self.assertEqual(ships.read_bytes(), source)
            self.assertFalse((output / "data/tables/alcubierre-fbl.tbm").exists())
            self.assertEqual(len(list(output.rglob("*.*"))), 6)

            # Regenerating must not leave the old animation requirement in
            # place silently or destroy an existing user's table.
            stale = output / "data/tables/alcubierre-fbl.tbm"
            stale.write_bytes(b"legacy table")
            result = subprocess.run(command + ["--force"], capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"legacy bubble table exists", result.stderr)
            self.assertEqual(stale.read_bytes(), b"legacy table")


if __name__ == "__main__":
    unittest.main()
