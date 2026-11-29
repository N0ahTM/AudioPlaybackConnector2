"""Verify Store-upload PDB identities against the packaged x64/ARM64 executables.

Reads PE CodeView (RSDS) and MSF 7 PDB stream 1; no debugger or symbol server needed.
The verified upload itself archives the exact binaries and corresponding symbols.
"""
import argparse
import hashlib
import io
import json
import struct
import uuid
import zipfile
from pathlib import Path
from urllib.parse import unquote
from xml.etree import ElementTree as ET


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def identity(guid, age):
    return f"{uuid.UUID(bytes_le=guid)}:{age}"


def pdb_identity(data):
    if not data.startswith(b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\x00\x00\x00"):
        raise ValueError("Not an MSF 7 PDB")
    block, _, count, size, _, directory_map = struct.unpack_from("<6I", data, 32)
    if block not in (512, 1024, 2048, 4096) or count * block != len(data):
        raise ValueError("Invalid PDB block layout")

    def blocks(numbers, length):
        if any(n >= count for n in numbers):
            raise ValueError("PDB block outside file")
        return b"".join(data[n * block:(n + 1) * block] for n in numbers)[:length]

    number = (size + block - 1) // block
    if number * 4 > block or directory_map >= count:
        raise ValueError("Unsupported PDB directory map")
    directory = blocks(struct.unpack_from(f"<{number}I", data, directory_map * block), size)
    streams = u32(directory, 0)
    if streams < 2 or 4 + streams * 4 > len(directory):
        raise ValueError("Missing PDB identity stream")
    sizes = struct.unpack_from(f"<{streams}I", directory, 4)
    cursor = 4 + streams * 4
    for index, length in enumerate(sizes):
        n = 0 if length == 0xFFFFFFFF else (length + block - 1) // block
        numbers = struct.unpack_from(f"<{n}I", directory, cursor)
        cursor += n * 4
        if index == 1:
            info = blocks(numbers, length)
            if len(info) < 28:
                raise ValueError("Truncated PDB identity")
            return identity(info[12:28], u32(info, 8))
    raise ValueError("Missing PDB identity")


def pe_identity(data):
    if data[:2] != b"MZ":
        raise ValueError("Not a PE image")
    pe = u32(data, 0x3C)
    if data[pe:pe + 4] != b"PE\0\0":
        raise ValueError("Invalid PE header")
    machine, sections = struct.unpack_from("<HH", data, pe + 4)
    optional_size = struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    magic = struct.unpack_from("<H", data, optional)[0]
    if magic != 0x20B:
        raise ValueError("Expected a PE32+ executable")
    rva, length = struct.unpack_from("<II", data, optional + 112 + 6 * 8)
    if not rva or not length or length % 28:
        raise ValueError("Missing or malformed PE debug directory")
    offset = None
    for index in range(sections):
        section = optional + optional_size + index * 40
        _, address, raw_size, raw = struct.unpack_from("<4I", data, section + 8)
        if address <= rva and rva + length <= address + raw_size:
            offset = raw + rva - address
    if offset is None:
        raise ValueError("Debug directory is outside PE sections")
    found = []
    for entry in range(offset, offset + length, 28):
        kind, size, _, raw = struct.unpack_from("<4I", data, entry + 12)
        if kind == 2 and size >= 24 and raw + size <= len(data) and data[raw:raw + 4] == b"RSDS":
            found.append(identity(data[raw + 4:raw + 20], u32(data, raw + 20)))
    if len(found) != 1:
        raise ValueError("Expected exactly one RSDS identity")
    return machine, found[0]


def verify(path):
    records = []
    with zipfile.ZipFile(path) as upload:
        bundles = [n for n in upload.namelist() if n.lower().endswith(".msixbundle")]
        symbols = [n for n in upload.namelist() if n.lower().endswith(".appxsym")]
        if len(bundles) != 1 or not symbols:
            raise ValueError("Upload must contain one msixbundle and appxsym symbols")
        pdbs = {}
        for name in symbols:
            with zipfile.ZipFile(io.BytesIO(upload.read(name))) as archive:
                for member in archive.namelist():
                    if member.lower().endswith(".pdb"):
                        data = archive.read(member)
                        try:
                            key = pdb_identity(data)
                        except (ValueError, struct.error):
                            # Only the PDBs that match a packaged EXE are required; an unreadable
                            # extra file must not reject a package whose required symbols are present.
                            continue
                        pdbs.setdefault(key, []).append((name + "/" + member, hashlib.sha256(data).hexdigest()))
        architectures = set()
        with zipfile.ZipFile(io.BytesIO(upload.read(bundles[0]))) as bundle:
            manifest = ET.fromstring(bundle.read("AppxMetadata/AppxBundleManifest.xml"))
            for package in manifest.iter():
                if package.tag.split("}")[-1] != "Package" or package.get("Type") != "application":
                    continue
                architecture = package.get("Architecture")
                if architecture not in ("x64", "arm64") or architecture in architectures:
                    raise ValueError("Unexpected or duplicate application architecture")
                architectures.add(architecture)
                package_names = [n for n in bundle.namelist()
                                 if unquote(n) == unquote(package.attrib["FileName"])]
                if len(package_names) != 1:
                    raise ValueError("Missing or ambiguous bundle package entry")
                with zipfile.ZipFile(io.BytesIO(bundle.read(package_names[0]))) as app:
                    for executable in ("AudioPlaybackConnector2.exe", "AudioPlaybackConnector2.Control.exe"):
                        matches = [n for n in app.namelist() if n.rsplit("/", 1)[-1].lower() == executable.lower()]
                        if len(matches) != 1:
                            raise ValueError(f"Expected one {executable} in {architecture}")
                        data = app.read(matches[0])
                        machine, key = pe_identity(data)
                        if machine != {"x64": 0x8664, "arm64": 0xAA64}[architecture]:
                            raise ValueError(f"Wrong PE machine for {architecture}/{executable}")
                        if key not in pdbs:
                            raise ValueError(f"Missing matching PDB for {architecture}/{executable}: {key}")
                        records.append(dict(architecture=architecture, executable=executable, identity=key,
                                            sha256=hashlib.sha256(data).hexdigest(), symbols=pdbs[key]))
        if architectures != {"x64", "arm64"}:
            raise ValueError("Both x64 and arm64 application packages are required")
    return dict(upload=Path(path).name, sha256=hashlib.sha256(Path(path).read_bytes()).hexdigest(), images=records)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("upload", type=Path)
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    try:
        result = verify(args.upload)
        if args.report:
            args.report.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(f"Verified {len(result['images'])} packaged EXE/PDB identities (x64 + ARM64)")
    except (ValueError, OSError, KeyError, struct.error, zipfile.BadZipFile, ET.ParseError) as error:
        parser.exit(1, f"Store symbol validation failed: {error}\n")
