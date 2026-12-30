"""Package an ELF binary with its launcher and icon, including on a Windows build host."""
import argparse
import gzip
import io
import os
import re
import tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE.parent.parent / "bin"
VERSION = "0.2.0"


def archive(items):
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w", format=tarfile.GNU_FORMAT) as bundle:
        for name, data, mode in items:
            entry = tarfile.TarInfo("./" + name)
            entry.uname = entry.gname = "root"
            entry.size = len(data)
            entry.mode = mode
            bundle.addfile(entry, io.BytesIO(data))
    return gzip.compress(buffer.getvalue(), mtime=0)


def member(name, payload):
    # A deb is a standard ar archive. Its header has fixed-width ASCII fields.
    header = f"{name + '/':<16}{0:<12}{0:<6}{0:<6}{'100644':<8}{len(payload):<10}" + chr(96) + "\n"
    return header.encode("ascii") + payload + (b"\n" if len(payload) % 2 else b"")


def package(arch):
    maintainer = os.environ.get("OLY_DEB_MAINTAINER", "OLY Persona <maintainers@oly.invalid>")
    if not re.fullmatch(r"[^<>\r\n]{1,90} <[^<>\s@]+@[^<>\s@]+>", maintainer):
        raise ValueError("Expected OLY_DEB_MAINTAINER in Name <email> format")
    binary = (OUT / "oly-persona").read_bytes()
    if binary[:6] != b"\x7fELF\x02\x01" or int.from_bytes(binary[18:20], "little") != {
        "amd64": 62, "arm64": 183
    }[arch]:
        raise ValueError("The Linux binary does not match the package architecture")
    files = [
        ("usr/bin/oly-persona", binary, 0o755),
        ("usr/bin/oly-persona-software", (HERE / "oly-persona-software.sh").read_bytes().replace(b"\r\n", b"\n"), 0o755),
        ("usr/share/applications/oly-persona.desktop", (HERE / "oly-persona.desktop").read_bytes(), 0o644),
        ("usr/share/icons/hicolor/scalable/apps/oly-persona.svg", (HERE / "oly-persona.svg").read_bytes(), 0o644),
    ]
    control = f"""Package: oly-persona
Version: {VERSION}
Architecture: {arch}
Maintainer: {maintainer}
Section: net
Priority: optional
Installed-Size: {sum((len(data) + 1023) // 1024 for _, data, _ in files)}
Depends: libwebkit2gtk-4.1-0 (>= 2.40), libgtk-3-0 | libgtk-3-0t64
Homepage: https://github.com/Genhutao/Fish-OLY
Description: OLY Persona desktop client
 A GTK desktop client for a remote OLY Persona service.
"""
    destination = OUT / f"oly-persona_{VERSION}_{arch}.deb"
    with destination.open("wb") as package_file:
        package_file.write(b"!<arch>\n")
        package_file.write(member("debian-binary", b"2.0\n"))
        package_file.write(member("control.tar.gz", archive([("control", control.encode(), 0o644)])))
        package_file.write(member("data.tar.gz", archive(files)))
    print(destination)


if __name__ == "__main__":
    arguments = argparse.ArgumentParser()
    arguments.add_argument("arch", choices=["amd64", "arm64"])
    package(arguments.parse_args().arch)
