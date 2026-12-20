"""Reconstruct the attestation subjects from a pinned, public SPDX archive."""

import hashlib
import json
import re
import sys
import zipfile
from pathlib import Path, PurePosixPath

ARCHIVE = Path("AudioPlaybackConnector2_SBOM.zip")
PACKAGES = {".appinstaller", ".msixbundle", ".msix", ".appx", ".msixupload"}
PUBLIC = (PACKAGES - {".msixupload"}) | {".cer"}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def verify(expected, tag, release):
    if digest(ARCHIVE.read_bytes()) != expected:
        raise ValueError("Unexpected SBOM archive digest")
    if release["tagName"] != tag or release["isPrerelease"]:
        raise ValueError("Unexpected release")
    subjects = {ARCHIVE.name: expected}
    with zipfile.ZipFile(ARCHIVE) as archive:
        manifest = archive.read("spdx_2.2/manifest.spdx.json")
        for entry in archive.infolist():
            if entry.is_dir():
                continue
            name = entry.filename
            if name.startswith("spdx_2.2/"):
                name = "_manifest/" + name
            elif not name.startswith("SBOM/"):
                raise ValueError("Unexpected archive entry")
            if name in subjects:
                raise ValueError("Duplicate archive entry")
            subjects[name] = digest(archive.read(entry))
    seen = set()
    for entry in json.loads(manifest)["files"]:
        name = entry["fileName"].removeprefix("./")
        value, = (c["checksumValue"].lower() for c in entry["checksums"] if c["algorithm"] == "SHA256")
        if name in seen or subjects.get(name, value) != value:
            raise ValueError("Duplicate or inconsistent SPDX record")
        seen.add(name)
        subjects[name] = value
    assets = {ARCHIVE.name: "sha256:" + expected}
    sums, packages = [], []
    for name, value in sorted(subjects.items()):
        path = PurePosixPath(name)
        if not re.fullmatch(r"[a-zA-Z0-9_(). +@/-]+", name) or path.is_absolute() or ".." in path.parts:
            raise ValueError("Unsafe subject name")
        if not re.fullmatch("[0-9a-f]{64}", value):
            raise ValueError("Invalid SHA-256 digest")
        line = f"{value}  {name}\n"
        sums.append(line)
        if path.suffix in PACKAGES:
            packages.append(line)
        if path.suffix in PUBLIC:
            if path.name in assets:
                raise ValueError("Duplicate release asset")
            assets[path.name] = "sha256:" + value
    required = {"AudioPlaybackConnector2.cer", "AudioPlaybackConnector2.appinstaller",
                f"AudioPlaybackConnector2_{tag[1:]}.0_x64_ARM64.msixbundle"}
    actual = {item["name"]: item["digest"] for item in release["assets"]}
    if not required.issubset(assets) or assets != actual or len(actual) != len(release["assets"]):
        raise ValueError("Release assets differ from the pinned archive")
    Path("manifest.spdx.json").write_bytes(manifest)
    Path("packages.sha256").write_text("".join(packages), encoding="utf-8")
    Path("subjects.sha256").write_text("".join(sums), encoding="utf-8")


if __name__ == "__main__":
    verify(sys.argv[1], sys.argv[2], json.loads(Path("release.json").read_bytes()))
