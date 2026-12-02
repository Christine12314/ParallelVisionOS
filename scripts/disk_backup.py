#!/usr/bin/env python3
"""Copy and verify a stopped, synced ParallelVisionOS disk image."""

import argparse
import hashlib
import os
from pathlib import Path
import stat
import struct
import sys
import tempfile

MAGIC = b"PVBACK1\0"
HEADER = struct.Struct(">8sQ32s")
CHUNK = 1024 * 1024


def transfer(source, destination, length):
    digest = hashlib.sha256()
    remaining = length
    while remaining:
        block = source.read(min(CHUNK, remaining))
        if not block:
            raise ValueError("truncated image")
        if destination is not None:
            destination.write(block)
        digest.update(block)
        remaining -= len(block)
    if source.read(1):
        raise ValueError("unexpected extra data")
    return digest.digest()


def open_image(path):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    file = os.fdopen(fd, "rb")
    info = os.fstat(file.fileno())
    if not stat.S_ISREG(info.st_mode) or not info.st_size:
        file.close()
        raise ValueError("expected a non-empty regular file")
    return file, info


def sync_directory(directory):
    fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def verify_header(source):
    header = source.read(HEADER.size)
    if len(header) != HEADER.size:
        raise ValueError("truncated backup header")
    magic, length, digest = HEADER.unpack(header)
    if magic != MAGIC or not length or os.fstat(source.fileno()).st_size != HEADER.size + length:
        raise ValueError("invalid backup format or length")
    return length, digest


def backup(image, archive):
    with tempfile.NamedTemporaryFile(dir=archive.parent, prefix=".pv-backup-") as staged:
        with open_image(image)[0] as source:
            info = os.fstat(source.fileno())
            staged.write(bytes(HEADER.size))
            digest = transfer(source, staged, info.st_size)
            after = os.fstat(source.fileno())
            if (after.st_size, after.st_mtime_ns, after.st_ctime_ns) != (
                info.st_size, info.st_mtime_ns, info.st_ctime_ns
            ):
                raise ValueError("image changed during backup")
            staged.seek(0)
            staged.write(HEADER.pack(MAGIC, info.st_size, digest))
        staged.flush()
        os.fsync(staged.fileno())
        staged.seek(HEADER.size)
        if transfer(staged, None, info.st_size) != digest:
            raise ValueError("staged backup failed verification")
        os.link(staged.name, archive)
        sync_directory(archive.parent)


def restore(archive, image):
    target_stat = image.lstat()
    if not stat.S_ISREG(target_stat.st_mode):
        raise ValueError("restore target must be an existing regular file")
    fd, temporary = tempfile.mkstemp(dir=image.parent, prefix=".pv-restore-")
    try:
        with os.fdopen(fd, "w+b") as staged:
            source, archive_stat = open_image(archive)
            with source:
                if os.path.samestat(target_stat, archive_stat):
                    raise ValueError("backup and restore target must be different files")
                length, digest = verify_header(source)
                if target_stat.st_size != length:
                    raise ValueError("backup capacity differs from target disk image")
                if transfer(source, staged, length) != digest:
                    raise ValueError("backup SHA-256 mismatch")
            staged.flush()
            staged.seek(0)
            if transfer(staged, None, length) != digest:
                raise ValueError("staged restore failed verification")
            os.fchmod(staged.fileno(), stat.S_IMODE(target_stat.st_mode) & 0o777)
            os.fsync(staged.fileno())
        current = image.lstat()
        if not os.path.samestat(current, target_stat) or current.st_ctime_ns != target_stat.st_ctime_ns:
            raise ValueError("restore target changed during validation")
        os.replace(temporary, image)
        sync_directory(image.parent)
    finally:
        Path(temporary).unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for command, first, second in (
        ("backup", "image", "archive"), ("restore", "archive", "image")
    ):
        sub = commands.add_parser(command)
        sub.add_argument("--offline", action="store_true", required=True,
                         help="confirm the server is stopped and the image is synced")
        sub.add_argument(first, type=Path)
        sub.add_argument(second, type=Path)
    args = parser.parse_args()
    try:
        if args.command == "backup":
            backup(args.image, args.archive)
        else:
            restore(args.archive, args.image)
    except (OSError, ValueError) as error:
        print(f"disk_backup: {error}", file=sys.stderr)
        return 1
    print(f"{args.command} verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
