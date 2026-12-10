#!/usr/bin/env python3
"""Export Save Data through the windows kit (waterbox_windows.h), checked.

kit_savedata.py <case> <run_guest> <work folder> <guest.wbx>...

run_guest --savedata has kit-savedata.c's core write its files into a zip
through the kit's window, as Chimera asks for it. This script reads the zip:

- with Python's zipfile: each file's name, size, stored as it is, its bytes
  (made here as the guest makes them) and its CRC, which zipfile checks;
- byte for byte against the zip this script expects (every header, the
  central directory, the end records), written here from the zip format's
  description, not from the kit's code;
- with unzip -t and 7z t, when they are installed (said when they are not).

The cases:
  classic      small files, through a window at a time and whole: the zip is
               the one the kit wrote before zip64 (its SHA-256 is the one the
               kit wrote on 2026-12-10, before the change), and a file of a
               negative size or no file at all is refused
  zip64-small  the kit built to use zip64 from 64 KiB (WBX_SD_ZIP64_FROM),
               so the zip64 records are made and read with small files; below
               that the zip is the classic guest's, byte for byte
  big          files of 1 KiB, 3 GiB and 5 GiB and one after them, and one
               just under 2 GiB, the largest the kit took before, which must
               give the zip it gave then. Writes a zip of 8.6 GB (9.7 GB of
               free disk are asked for) and takes a few minutes, so it runs
               only with MINIBOX_BIG_TESTS=1 (else it is skipped, exit 77)
"""
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import time
import zipfile

SKIP = 77
LIMIT = 0xFFFFFFFF


def fail(why):
    print("FAIL: " + why)
    sys.exit(1)


def name_of(i):
    return "disk/hd%d.img" % i if i % 2 else "file%d.sav" % i


# the guest's bytes: see kit-savedata.c
PATTERN = bytes((k * 31 + (k >> 8) * 7 + 1) & 0xFF for k in range(65536 + 256))


def check_bytes(stream, i, size):
    """reads file i from stream in 64 KiB blocks, each compared with what the
    guest made"""
    base = PATTERN[(i * 37) % 256:(i * 37) % 256 + 65536]
    at = 0
    while at < size:
        want = min(65536, size - at)
        got = stream.read(want)
        if len(got) != want:
            fail("%s: %d bytes where %d were expected at %d" % (name_of(i), len(got), want, at))
        stamp = ((at >> 16) << 8 | i).to_bytes(8, "little")
        head = min(8, want)
        if got[:head] != stamp[:head] or got[head:] != base[head:want]:
            fail("%s: the bytes at %d are not the guest's" % (name_of(i), at))
        at += want
    if stream.read(1):
        fail("%s: longer than %d bytes" % (name_of(i), size))


def expected_zip(sizes, crcs, limit):
    """the zip's every byte but the files' own, as (offset, bytes) pieces, and
    its length: each file stored under its name, dated 1980-01-01, made by
    and for MS-DOS (0), version 1.0 to extract and 2.0 made by; zip64 fields
    (version 4.5 then, both) only for a value of `limit` or more"""
    def fits(v):
        return v < limit

    pieces = []
    at = 0
    offsets = []
    zip64 = False
    for i, size in enumerate(sizes):
        name = name_of(i).encode()
        big, far = not fits(size), not fits(at)
        version = 45 if big or far else 10
        zip64 = zip64 or big or far
        extra = struct.pack("<HHQQ", 1, 16, size, size) if big else b""
        s32 = 0xFFFFFFFF if big else size
        head = struct.pack("<IHHHHHIIIHH", 0x04034B50, version, 0, 0, 0, 0x21, crcs[i], s32, s32,
                           len(name), len(extra)) + name + extra
        pieces.append((at, head))
        offsets.append(at)
        at += len(head) + size
    central = at
    for i, size in enumerate(sizes):
        name = name_of(i).encode()
        big, far = not fits(size), not fits(offsets[i])
        fields = (struct.pack("<QQ", size, size) if big else b"") + (struct.pack("<Q", offsets[i]) if far else b"")
        extra = struct.pack("<HH", 1, len(fields)) + fields if fields else b""
        s32 = 0xFFFFFFFF if big else size
        o32 = 0xFFFFFFFF if far else offsets[i]
        made, version = (45, 45) if big or far else (20, 10)
        entry = struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, made, version, 0, 0, 0, 0x21, crcs[i], s32, s32,
                            len(name), len(extra), 0, 0, 0, 0, o32) + name + extra
        pieces.append((at, entry))
        at += len(entry)
    size_cd = at - central
    n = len(sizes)
    tail = b""
    if not fits(central) or not fits(size_cd):
        zip64 = True
        tail += struct.pack("<IQHHIIQQQQ", 0x06064B50, 44, 45, 45, 0, 0, n, n, size_cd, central)
        tail += struct.pack("<IIQI", 0x07064B50, 0, at, 1)
    tail += struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, n, n, size_cd if fits(size_cd) else 0xFFFFFFFF,
                        central if fits(central) else 0xFFFFFFFF, 0)
    pieces.append((at, tail))
    return pieces, at + len(tail), zip64


def tools(path):
    for tool, args, said in (("unzip", ["-t"], "No errors detected"), ("7z", ["t"], "Everything is Ok")):
        exe = shutil.which(tool)
        if exe is None:
            print("  %s: not installed, not tried" % tool)
            continue
        t = time.time()
        r = subprocess.run([exe] + args + [path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        out = r.stdout.decode(errors="replace")
        if r.returncode != 0 or said not in out:
            print(out[-2000:])
            fail("%s does not take the zip (exit %d)" % (tool, r.returncode))
        print("  %s: passes (%.1f s)" % (tool, time.time() - t))


def export(run_guest, guest, path, sizes):
    """the guest's files of these sizes, written to path by the kit's window:
    the window's answer to the export"""
    if os.path.exists(path):
        os.remove(path)
    t = time.time()
    r = subprocess.run([run_guest, "--savedata", guest, path] + [str(s) for s in sizes],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    took = time.time() - t
    out = r.stdout.decode(errors="replace")
    if r.returncode != 0:
        print(out[-4000:])
        fail("run_guest --savedata exited %d" % r.returncode)
    answer = [l[6:] for l in out.splitlines() if l.startswith("file: ")]
    if len(answer) != 1:
        print(out[-4000:])
        fail("no answer to the export")
    listed = [l[5:] for l in out.splitlines() if l.startswith("get: ")]
    total = sum(s for s in sizes if isinstance(s, int) and s > 0)
    print("  %s: %s, %d files, %.3f GB in %.1f s%s" % (os.path.basename(guest), answer[0], len(sizes), total / 1e9, took,
          " (%.0f MB/s)" % (total / 1e6 / took) if total > 100e6 else ""))
    return answer[0], listed[0] if listed else ""


def check(path, sizes, limit, zip64, external=True):
    """the zip at path holds the guest's files of these sizes, and is the zip
    expected to its last byte, with zip64 records in it or not"""
    names = [name_of(i) for i in range(len(sizes))]
    with zipfile.ZipFile(path) as z:
        infos = z.infolist()
        if [x.filename for x in infos] != names:
            fail("the zip holds %s, not %s" % ([x.filename for x in infos], names))
        for i, x in enumerate(infos):
            if x.file_size != sizes[i] or x.compress_size != sizes[i] or x.compress_type != zipfile.ZIP_STORED:
                fail("%s: %d bytes, %d stored, method %d" % (x.filename, x.file_size, x.compress_size, x.compress_type))
            # zipfile checks the CRC as the last byte is read
            with z.open(x) as f:
                check_bytes(f, i, sizes[i])
        crcs = [x.CRC for x in infos]
    pieces, length, uses = expected_zip(sizes, crcs, limit)
    if uses != zip64:
        fail("the zip expected has %szip64 records; the case was written for %s" % ("" if uses else "no ", "them" if zip64 else "none"))
    if os.path.getsize(path) != length:
        fail("the zip is %d bytes, not %d" % (os.path.getsize(path), length))
    with open(path, "rb") as f:
        for at, want in pieces:
            f.seek(at)
            got = f.read(len(want))
            if got != want:
                fail("the zip's bytes at %d are\n  %s, not\n  %s" % (at, got.hex(), want.hex()))
    print("  read: names, sizes, CRCs, bytes and every header as expected, %s" % ("with zip64 records" if zip64 else "no zip64"))
    if external:
        tools(path)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def main():
    if len(sys.argv) < 5:
        print(__doc__)
        return 2
    case, run_guest, work, guests = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
    os.makedirs(work, exist_ok=True)
    out = os.path.join(work, "export.zip")

    if case == "classic":
        # the zip the kit wrote before zip64, for these files (2026-12-10)
        sizes = [0, 1, 1000, 65536 + 9, 3 * 65536 + 100]
        before = "f84a2fbead3d5da35dbcf1e9a3bd328715f24e43a30d7094d21a34837de1b56f"
        for guest in guests:
            answer, listed = export(run_guest, guest, out, sizes)
            if answer != "{}":
                fail("the export was refused: " + answer)
            check(out, sizes, LIMIT, False)
            got = sha256(out)
            if got != before:
                fail("the zip is not the one the kit wrote before (%s, not %s)" % (got, before))
            print("  the zip the kit wrote before zip64, byte for byte")
        # refused: a file of no size the kit can write, none at all, and a
        # file the core stops serving part way, as a disk that cannot be read
        # (the zip is cut short then: Chimera, which gave the file, keeps it
        # only when the answer has no error)
        for sizes, error in (([10, -1], "kit.savedata.not_written"), ([], "kit.savedata.none"),
                             ([1000, "200000/100000"], "kit.savedata.not_written")):
            answer, _ = export(run_guest, guests[0], out, sizes)
            if answer != '{"error":"%s"}' % error:
                fail("%s: answered %s, not %s" % (sizes, answer, error))
        print("PASS")
        return 0

    if case == "zip64-small":
        # guests[0] is built with WBX_SD_ZIP64_FROM=65536, guests[1] without
        small = [100, 200]
        export(run_guest, guests[1], out, small)
        classic = sha256(out)
        answer, _ = export(run_guest, guests[0], out, small)
        if answer != "{}" or sha256(out) != classic:
            fail("below its limit the zip64 guest's zip is not the classic one")
        check(out, small, 65536, False)
        # a file past the limit (its sizes in zip64 fields), two whose headers
        # are past it (their places), the central directory past it (the
        # zip64 end records)
        sizes = [1024, 70000, 1024, 0]
        answer, _ = export(run_guest, guests[0], out, sizes)
        if answer != "{}":
            fail("the export was refused: " + answer)
        check(out, sizes, 65536, True)
        print("PASS")
        return 0

    if case == "big":
        if os.environ.get("MINIBOX_BIG_TESTS") != "1":
            print("SKIP: files of 2, 3 and 5 GiB; set MINIBOX_BIG_TESTS=1 to run them")
            return SKIP
        free = shutil.disk_usage(work).free
        if free < 9 << 30:
            print("SKIP: %.1f GB free beside %s; this needs 9.7 GB" % (free / 1e9, work))
            return SKIP
        try:
            # just under 2 GiB, the largest file the kit took before: the zip it gave then
            sizes = [1024, 0x7FFFFFFF, 1024]
            answer, _ = export(run_guest, guests[0], out, sizes)
            if answer != "{}":
                fail("the export was refused: " + answer)
            check(out, sizes, LIMIT, False, external=False)
            before = "687772a1098190ec6d73b79eadc7a4b625167dc4e22422a624e4bd413283c937"
            got = sha256(out)
            if got != before:
                fail("the zip is not the one the kit wrote before (%s, not %s)" % (got, before))
            print("  the zip the kit wrote before zip64, byte for byte")
            os.remove(out)
            # 3 GiB fits a zip's 32 bits; 5 GiB does not; the last file's
            # header and the central directory are past 4 GiB
            sizes = [1024, (3 << 30) + 1234, (5 << 30) + 4321, 1024]
            answer, listed = export(run_guest, guests[0], out, sizes)
            if answer != "{}":
                fail("the export was refused: " + answer)
            if "(%d)" % sizes[2] not in listed:
                fail("the window does not list the 5 GiB file's size: " + listed[:300])
            t = time.time()
            check(out, sizes, LIMIT, True)
            print("  checked in %.1f s" % (time.time() - t))
        finally:
            if os.path.exists(out):
                os.remove(out)
        print("PASS")
        return 0

    print("no such case: " + case)
    return 2


if __name__ == "__main__":
    sys.exit(main())
