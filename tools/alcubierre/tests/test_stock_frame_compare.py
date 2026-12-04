from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from PIL import Image


class StockFrameCompareTest(unittest.TestCase):
    def test_gate(self):
        script = Path(__file__).with_name('stock_frame_compare.py')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            def image(name, value, size=(100, 100)):
                Image.new('RGB', size, (value, value, value)).save(root / name)

            def check(expected):
                result = subprocess.run([sys.executable, str(script), tmp],
                                        capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)

            for api in ('opengl', 'vulkan'):
                for kind in ('base', 'new'):
                    for repeat in (1, 2):
                        image(f'{kind}-{api}-r{repeat}.png', 35)
            check(0)
            image('new-vulkan-r2.png', 255)
            check(1)
            image('new-vulkan-r2.png', 35, (101, 100))
            check(1)
            image('new-vulkan-r2.png', 35)
            image('base-opengl-r2.png', 100)
            check(1)


if __name__ == '__main__':
    unittest.main()
