"""Kill a test-build writer at transaction boundaries and remount the image."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


mkfs, fsctl = sys.argv[1:]


def run(*args, expected=0, checkpoint=None):
    env = dict(os.environ)
    env.pop("PV_TEST_CRASH_AT", None)
    if checkpoint:
        env["PV_TEST_CRASH_AT"] = checkpoint
    result = subprocess.run(list(map(str, args)), env=env, capture_output=True, timeout=15)
    if result.returncode != expected:
        raise AssertionError((args, result.returncode, result.stderr))


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    image = root / "disk.img"
    payload = root / "tile.bin"
    exported = root / "exported.bin"
    payload.write_bytes(b"complete tile" * 500)
    run(mkfs, image, 1, 64)
    for checkpoint in ("journal", "bitmap", "image_synced", "committed"):
        run(fsctl, image, "put", payload, "/tile", expected=86, checkpoint=checkpoint)
        if checkpoint == "committed":
            run(fsctl, image, "get", "/tile", exported)
            assert exported.read_bytes() == payload.read_bytes()
        else:
            # Read-only inspection must never expose an image awaiting recovery.
            run(fsctl, image, "check", expected=1)
            run(fsctl, image, "sync")
            run(fsctl, image, "get", "/tile", exported, expected=1)
        run(fsctl, image, "check")

    run(fsctl, image, "put", payload, "/sibling")
    run(fsctl, image, "rm", "/tile", expected=86, checkpoint="image_synced")
    undo = Path(str(image) + ".undo")
    assert undo.exists()
    run(fsctl, image, "sync", expected=86, checkpoint="recover_write")
    assert undo.exists()
    run(fsctl, image, "sync")
    run(fsctl, image, "check")
    run(fsctl, image, "get", "/tile", exported)
    assert exported.read_bytes() == payload.read_bytes()
    assert not undo.exists()
    print("interrupted publication and directory deletion recovered")
