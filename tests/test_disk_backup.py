import pathlib
import subprocess
import sys
import tempfile
import unittest


SCRIPT = pathlib.Path(__file__).resolve().parents[1] / "scripts" / "disk_backup.py"


class DiskBackupTest(unittest.TestCase):
    def test_round_trip_and_corruption(self):
        with tempfile.TemporaryDirectory() as work:
            image = pathlib.Path(work) / "disk.img"
            archive = pathlib.Path(work) / "disk.pvb"
            original = bytes(range(256)) * 5001
            modified = bytes(len(original))
            image.write_bytes(original)

            def call(command, first, second, offline=True):
                flag = ["--offline"] if offline else []
                return subprocess.run([sys.executable, SCRIPT, command, *flag, first, second],
                                      capture_output=True, text=True, check=False)

            self.assertNotEqual(call("backup", image, archive, offline=False).returncode, 0)
            self.assertFalse(archive.exists())
            result = call("backup", image, archive)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotEqual(call("backup", image, archive).returncode, 0)
            image.write_bytes(modified)
            result = call("restore", archive, image)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(image.read_bytes(), original)
            image.write_bytes(modified)
            corrupted = archive.read_bytes()
            archive.write_bytes(corrupted[:-1] + bytes([corrupted[-1] ^ 1]))
            self.assertNotEqual(call("restore", archive, image).returncode, 0)
            self.assertEqual(image.read_bytes(), modified)


if __name__ == "__main__":
    unittest.main()
