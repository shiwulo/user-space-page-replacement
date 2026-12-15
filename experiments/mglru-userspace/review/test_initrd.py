"""Synthetic archives only, no diagnostic inputs or subprocesses."""
import gzip
from pathlib import Path
import stat
import tempfile
import unittest

from check_initrd import archive, read_newc, paired, digest, group, LOADER, BPF, MAX, verify, unique_roles


def member(name, payload=b"", mode=stat.S_IFREG | 0o755, links=1):
    nb = name.encode() + b"\0"
    values = [1, mode, 0, 0, links, 0, len(payload), 0, 0, 0, 0, len(nb), 0]
    data = b"070701" + "".join(f"{n:08x}" for n in values).encode() + nb
    data += b"\0" * (-len(data) % 4) + payload
    return data + b"\0" * (-len(data) % 4)


def elf(machine, kind):
    return b"\x7fELF\x02\x01" + b"\0" * 10 + kind.to_bytes(2, "little") + machine.to_bytes(2, "little") + b"\0" * 44


TRAILER = member("TRAILER!!!")


def fixture(arch=247, init=0o100755):
    files = {"init": f"/bin/{LOADER} /bin/{BPF}".encode(), LOADER: elf(62, 3), BPF: elf(arch, 1)}
    blob = member("init", files["init"], init)
    blob += b"".join(member("bin/" + f, files[f]) for f in (LOADER, BPF)) + TRAILER
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "test.gz"
        path.write_bytes(gzip.compress(blob))
        result = archive(path)
    return result, {f: (digest(b), None) for f, b in files.items()}


class Inputs(unittest.TestCase):
    def test_positive_and_duplicates(self):
        bundle, records = fixture()
        paired(bundle, records)
        self.assertEqual(bundle["init_token_hints"], [LOADER, BPF])
        self.assertEqual(len(group({"one":bundle, "two":bundle}, "image")), 1)

    def test_pinned_roles(self):
        loader, bpf = elf(62, 2), elf(247, 1)
        blob = member("init", b"x") + member("bin/" + LOADER, loader)
        data = gzip.compress(blob + member("bin/" + BPF, bpf) + TRAILER)
        roles = {"initrd.cpio.gz": digest(data), LOADER: digest(loader), BPF: digest(bpf)}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "guest.gz"
            path.write_bytes(data)
            self.assertEqual(verify(path, roles)["sha256"], digest(data))
            for bad in ({}, dict(roles, extra=digest(data)), dict(roles, init="bad"),
                        {**roles, "initrd.cpio.gz": digest(b"other")}):
                with self.assertRaises(ValueError):
                    verify(path, bad)
        with self.assertRaises(ValueError):
            unique_roles([("init", "a"), ("init", "b")])

    def test_malformed(self):
        for blob in (member("bin", b"x", 0o120777) + member("bin/x") + TRAILER,
                     member("init") * 2 + TRAILER, member("../init") + TRAILER,
                     member("/init") + TRAILER, member("a", b"x", links=2) + TRAILER,
                     TRAILER + b"extra", TRAILER[:-5], b"unexpected", b"x"*(MAX+1)):
            with self.assertRaises(ValueError):
                read_newc(blob)

    def test_foreign_machine(self):
        with self.assertRaises(ValueError):
            paired(*fixture(62))

    def test_nonexec_or_symlink_init(self):
        for mode in (0o100644, 0o120777):
            with self.assertRaises(ValueError):
                fixture(init=mode)

    def test_manifest_skew(self):
        for role in ("init", LOADER, BPF):
            bundle, records = fixture()
            records[role] = (digest(b"unrelated"), None)
            with self.assertRaises(ValueError):
                paired(bundle, records)

    def test_mislabeled_loader(self):
        bundle, records = fixture()
        bundle["members"]["bin/" + LOADER]["mode"] = "0o120777"
        with self.assertRaises(ValueError):
            paired(bundle, records)


if __name__ == "__main__":
    unittest.main()
