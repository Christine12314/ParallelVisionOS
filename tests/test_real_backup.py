"""Exercise B's unchanged backup container with C's real inode image."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile


def run(*args, success=True):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=30)
    if (result.returncode == 0) != success:
        raise AssertionError(result.stdout + result.stderr)
    return result.stdout


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    helper, fsctl, backup_tool = map(Path, sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="pv-bc-backup-") as folder:
        folder = Path(folder)
        image, archive = folder / "disk.img", folder / "disk.pvb"
        run(helper, "--prepare", image)
        before = digest(image)
        run(sys.executable, backup_tool, "backup", "--offline", image, archive)
        assert archive.stat().st_size == image.stat().st_size + 48
        # .pvb contains a 48-byte B header and is NOT mountable as disk.img.
        run(fsctl, archive, "inspect", success=False)
        changed = folder / "changed.bin"
        changed.write_bytes(b"deliberately changed result")
        run(fsctl, image, "put", changed, "/jobs/1/result.png")
        run(helper, "--verify", image, success=False)
        run(sys.executable, backup_tool, "restore", "--offline", archive, image)
        assert digest(image) == before
        run(fsctl, image, "check")
        run(helper, "--verify", image)
        corrupt = folder / "corrupt.pvb"
        data = bytearray(archive.read_bytes())
        data[-1] ^= 1
        corrupt.write_bytes(data)
        run(sys.executable, backup_tool, "restore", "--offline", corrupt, image, success=False)
        assert digest(image) == before, "corrupt restore modified target image"
        run(helper, "--verify", image)
        print("B disk_backup.py + C inode image: backup/restore, input/tiles/PNG, corruption rejection PASS")


if __name__ == "__main__":
    main()
