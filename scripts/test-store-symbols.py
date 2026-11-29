"""Offline rejection tests for Store symbol matching."""
import importlib.util
import io
import struct
import tempfile
import unittest
import zipfile
from pathlib import Path

spec = importlib.util.spec_from_file_location("symbols", Path(__file__).parent / "release/verify-store-symbols.py")
symbols = importlib.util.module_from_spec(spec)
spec.loader.exec_module(symbols)


def archive(entries):
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w") as result:
        for name, data in entries.items():
            result.writestr(name, data)
    return stream.getvalue()


def pdb(guid, age=1):
    data = bytearray(4096 * 4)
    data[:32] = b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\x00\x00\x00"
    struct.pack_into("<6I", data, 32, 4096, 0, 4, 16, 0, 1)
    struct.pack_into("<I", data, 4096, 2)
    struct.pack_into("<4I", data, 8192, 2, 0, 28, 3)
    struct.pack_into("<3I", data, 12288, 20000404, 0, age)
    data[12300:12316] = guid
    return data


def pe(guid, machine, age=1):
    data = bytearray(1024)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x80)
    data[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<HH", data, 0x84, machine, 1)
    struct.pack_into("<H", data, 0x94, 240)
    struct.pack_into("<H", data, 0x98, 0x20B)
    struct.pack_into("<II", data, 0x98 + 112 + 48, 0x1000, 28)
    struct.pack_into("<4I", data, 0x98 + 240 + 8, 512, 0x1000, 512, 512)
    struct.pack_into("<4I", data, 512 + 12, 2, 24, 0x1020, 544)
    data[544:548] = b"RSDS"
    data[548:564] = guid
    struct.pack_into("<I", data, 564, age)
    return data


class StoreSymbolsTests(unittest.TestCase):
    def package(self, missing=False, mismatch=False, architectures=("x64", "arm64"), extra=None):
        packages, records, manifest = {}, {}, []
        for index, arch in enumerate(architectures):
            images = {}
            for offset, name in enumerate(("AudioPlaybackConnector2", "AudioPlaybackConnector2.Control")):
                guid = bytes([index * 2 + offset + 1]) * 16
                images[name + ".exe"] = pe(guid, {"x64": 0x8664, "arm64": 0xAA64}[arch])
                records[arch + "/" + name + ".pdb"] = pdb(guid, 2 if mismatch else 1)
            packages[arch + ".msix"] = archive(images)
            manifest.append(f'<Package Type="application" Architecture="{arch}" FileName="{arch}.msix"/>')
        packages["AppxMetadata/AppxBundleManifest.xml"] = "<Bundle><Packages>" + "".join(manifest) + "</Packages></Bundle>"
        if extra is not None:
            records["x64/unrelated.pdb"] = extra
        entries = {"app.msixbundle": archive(packages)}
        if not missing:
            entries["app.appxsym"] = archive(records)
        return archive(entries)

    def verify(self, **kwargs):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "app.msixupload"
            path.write_bytes(self.package(**kwargs))
            return symbols.verify(path)

    def test_both_architectures_and_both_executables(self):
        self.assertEqual(len(self.verify()["images"]), 4)

    def test_missing_symbol_package(self):
        with self.assertRaisesRegex(ValueError, "appxsym"):
            self.verify(missing=True)

    def test_wrong_pdb_age(self):
        with self.assertRaisesRegex(ValueError, "matching PDB"):
            self.verify(mismatch=True)

    def test_unreadable_extra_pdb_does_not_reject_matching_symbols(self):
        self.assertEqual(len(self.verify(extra=b"not a pdb")["images"]), 4)

    def test_unreadable_required_pdb_is_still_missing(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "app.msixupload"
            upload = self.package()
            with zipfile.ZipFile(io.BytesIO(upload)) as source:
                entries = {name: source.read(name) for name in source.namelist()}
            with zipfile.ZipFile(io.BytesIO(entries["app.appxsym"])) as source:
                records = {name: source.read(name) for name in source.namelist()}
            records["x64/AudioPlaybackConnector2.pdb"] = b"not a pdb"
            entries["app.appxsym"] = archive(records)
            path.write_bytes(archive(entries))
            with self.assertRaisesRegex(ValueError, "matching PDB"):
                symbols.verify(path)

    def test_missing_architecture(self):
        with self.assertRaisesRegex(ValueError, "Both x64"):
            self.verify(architectures=("x64",))

    def test_truncated_and_wrong_pdb(self):
        for data in (b"", b"not a pdb", pdb(bytes(16))[:500]):
            with self.assertRaises((ValueError, struct.error)):
                symbols.pdb_identity(data)

    def test_missing_pe_debug_identity(self):
        data = pe(bytes(16), 0x8664)
        data[544:548] = b"NONE"
        with self.assertRaisesRegex(ValueError, "RSDS"):
            symbols.pe_identity(data)


if __name__ == "__main__":
    unittest.main()
