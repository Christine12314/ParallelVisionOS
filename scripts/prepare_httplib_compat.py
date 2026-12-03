"""Optional test-only legacy HTTP dependency; does not change system packages."""
import hashlib
from pathlib import Path
import urllib.request

VERSION = "0.14.3"
SHA256 = "2b857880236a38a64383e72e19d5af5a1b9a8f856884435ad2f4940cbcc4229a"
URL = f"https://raw.githubusercontent.com/yhirose/cpp-httplib/v{VERSION}/httplib.h"


def main():
    root = Path(__file__).resolve().parent.parent / "build" / "deps" / f"httplib-{VERSION}"
    header = root / "httplib.h"
    if header.exists():
        data = header.read_bytes()
    else:
        with urllib.request.urlopen(URL, timeout=45) as source:
            data = source.read()
    if hashlib.sha256(data).hexdigest() != SHA256:
        raise RuntimeError("cpp-httplib header SHA-256 mismatch")
    root.mkdir(parents=True, exist_ok=True)
    header.write_bytes(data)
    pc = root / "lib" / "pkgconfig" / "cpp-httplib.pc"
    pc.parent.mkdir(parents=True, exist_ok=True)
    pc.write_text(
        "prefix=${pcfiledir}/../..\n"
        "includedir=${prefix}\n"
        "Name: cpp-httplib\n"
        "Description: Pinned header-only HTTP test dependency for A week1\n"
        f"Version: {VERSION}\n"
        "Cflags: -I${includedir}\n"
        "Libs: -pthread\n", encoding="utf-8"
    )
    print(root)


if __name__ == "__main__":
    main()
