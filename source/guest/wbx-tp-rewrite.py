#!/usr/bin/env python3
"""Point an aarch64 guest's thread-pointer reads at the machine's slot, and
take return-address signing out of it; list an x86-64 guest's thread-pointer
reads, for a host that patches them.

An aarch64 machine keeps the guest's thread pointer in the word at
0x36ef0000000, not in TPIDR_EL0 (MACHINE-SPEC, "aarch64"): macOS writes the CPU
number into TPIDR_EL0 at every context switch, so nothing the guest leaves
there survives. musl reads the slot itself, but the compiler knows only the
register: every thread local it touches starts with `mrs xN, tpidr_el0`.

So once the image is linked, each of those becomes a branch to a trampoline
of its own,

    adrp xN, 0x36ef0000000
    ldr  xN, [xN]
    b    <the instruction after the mrs>

which leaves xN holding exactly what the mrs would have - and changes nothing
else: no other register, no flags, no stack. Nothing already linked moves.
The trampolines go in the room emulibc keeps for them inside the code (a
16-byte header, "WBX_TP_ROOM" and the room's size, then zero words), where
every branch reaches them: a branch reaches 128 MiB, and an image's zeroed
data after its code can be larger than that. An image without the room, or
that needs more trampolines than it holds, has them in a segment of their own
after everything it loads, as before. Either way section .wbx_tp says where
they are. An `mrs xzr, tpidr_el0` reads nothing and becomes a nop.

`msr tpidr_el0, xN` is refused: the guest sets its thread pointer through the
host (set_thread_area), and one written to the register would be lost.

Return-address signing (pointer authentication). Ubuntu builds the
libraries that come with its gcc for aarch64 so that each function that
saves its return address signs it (`paciasp` on the way in, `autiasp` on the
way out) - libgcc among them, which every aarch64 guest links: musl's long
double arithmetic is libgcc's (__addtf3, __multf3 and the others, which
printf calls for a floating-point number), and so is the C++ unwinder. The
signature is made with a key the host's kernel picks for each process, so a
signed return address left in the guest's memory is a different number in
another process, and two runs of the same movie save different states
(Chimera issue 721: one byte on a thread's stack). Everything miniBox
compiles is built with -mbranch-protection=none, but no flag reaches a
library that comes already built. So each pointer-authentication instruction
in the hint space still in the image - paciasp, autiasp, pacibsp, autibsp,
paciaz, autiaz, pacibz, autibz, pacia1716, pacib1716, autia1716, autib1716,
xpaclri - becomes a nop. A CPU without pointer authentication runs exactly
those as nops (that is why they are in the hint space), and code built this
way must work on such a CPU, so the image runs as it would on one, on every
aarch64 host. The other pointer-authentication instructions (retaa, braa,
ldraa, pacia xN and the rest) stop such a CPU, and an image with one is
refused: it was built for a newer CPU than the machine's
(-march=armv8.3-a or later).

Code is told from data by the image's mapping symbols ($x, $d) where it has
them, else every word of an executable section counts as code. An image
already rewritten (it has .wbx_tp) keeps its trampolines, so a build may run
this twice.

x86-64: a guest with thread locals reaches them through %fs, which an Intel
Mac gives a program no way to set. The image is not changed; it gains a
section the guest never loads, .wbx_fs_sites, listing where its code loads
the thread pointer (`mov %fs:0x0, reg`, 9 bytes), which miniBox on an Intel
Mac patches as it loads the image (`mov %gs:0x48, reg`: MB_TIB_GUEST_TP). The
section holds 64-bit words: the format (1), the number of the image's other
%fs references (an access at an offset from %fs, which nothing can patch in
place: the code must be built with -mno-tls-direct-seg-refs, as the guest
toolchain's flags have it), then the address of each load. The code is read
with the toolchain's objdump, so that each %fs reference is found where an
instruction starts. An image with no thread locals, or with the section
already, is left alone.

usage: wbx-tp-rewrite.py <core.wbx> [<out.wbx>]   (in place without <out>)
       wbx-tp-rewrite.py -- <link command...>      (link, then rewrite its -o)
"""
import bisect
import os
import struct
import subprocess
import sys

TP_SLOT = 0x36EF0000000
EM_X86_64 = 62
EM_AARCH64 = 183
PT_LOAD = 1
PT_GNU_PROPERTY = 0x6474E553
PF_X, PF_R = 1, 4
SHT_PROGBITS, SHT_SYMTAB = 1, 2
SHF_ALLOC, SHF_EXECINSTR = 0x2, 0x4
SEGMENT_ALIGN = 0x10000          # the largest host page miniBox runs on
SECTION = ".wbx_tp"
ROOM_MAGIC = b"WBX_TP_ROOM\0"   # emulibc.c: then the room's size (u32), then the room
SECTION_X86 = ".wbx_fs_sites"
PT_TLS = 7

MRS_TPIDR = 0xD53BD040           # mrs xN, tpidr_el0 (| N)
MSR_TPIDR = 0xD51BD040           # msr tpidr_el0, xN (| N)
NOP = 0xD503201F
# pointer authentication in the hint space (hint #n is NOP | n << 5): xpaclri 7,
# pacia1716 8, pacib1716 10, autia1716 12, autib1716 14, paciaz 24, paciasp 25,
# pacibz 26, pacibsp 27, autiaz 28, autiasp 29, autibz 30, autibsp 31
PAC_HINTS = frozenset(NOP | n << 5 for n in (7, 8, 10, 12, 14, 24, 25, 26, 27, 28, 29, 30, 31))


def pac_other(word):
    """The pointer-authentication instruction outside the hint space that
    word is, or None. A CPU without pointer authentication cannot run these."""
    if word & 0xFFFF0000 == 0xDAC10000:
        return "pacia/autia/xpaci"   # and every key, modifier and data form
    if word & 0xFE1FF800 == 0xD61F0800:
        return "braa/blraa/retaa"    # and the b-key and zero-modifier forms
    if word & 0xFF200400 == 0xF8200400:
        return "ldraa/ldrab"
    if word & 0xFFE0FC00 == 0x9AC03000:
        return "pacga"
    return None

EHDR = struct.Struct("<16sHHIQQQIHHHHHH")
PHDR = struct.Struct("<IIQQQQQQ")   # type, flags, offset, vaddr, paddr, filesz, memsz, align
SHDR = struct.Struct("<IIQQQQIIQQ")
SYM = struct.Struct("<IBBHQQ")


def fail(msg):
    sys.exit("wbx-tp-rewrite: " + msg)


def adrp(rd, pc, target):
    imm = (target >> 12) - (pc >> 12)
    if not -(1 << 20) <= imm < (1 << 20):
        return None
    imm &= (1 << 21) - 1
    return 0x90000000 | ((imm & 3) << 29) | ((imm >> 2) << 5) | rd


def ldr_x(rt, rn):                          # ldr xT, [xN]
    return 0xF9400000 | (rn << 5) | rt


def branch(pc, target):                     # b target
    off = target - pc
    if off % 4 or not -(1 << 27) <= off < (1 << 27):
        return None
    return 0x14000000 | ((off >> 2) & 0x3FFFFFF)


def objdump():
    """The toolchain's objdump (any that reads an x86-64 ELF image)."""
    import shutil
    for tool in (os.environ.get("WBX_OBJDUMP"), "x86_64-elf-objdump", "x86_64-linux-gnu-objdump",
                 "objdump", "llvm-objdump"):
        if tool and shutil.which(tool):
            return tool
    fail("no objdump to read an x86-64 guest's code with (set WBX_OBJDUMP)")


def is_tp_load(b):
    """mov %fs:0x0, r64: 64, REX.W (R for r8-r15), 8b, ModRM (mod 0, a SIB),
    SIB 25 (no base, no index: disp32), disp32 0 - the bytes miniBox's elf.c
    checks before it patches them."""
    return (len(b) == 9 and b[0] == 0x64 and (b[1] & 0xFB) == 0x48 and b[2] == 0x8B
            and (b[3] & 0xC7) == 0x04 and b[4] == 0x25 and b[5:9] == b"\0\0\0\0")


def list_x86_tp_loads(name, path, image, shdrs, phdrs, shstrtab, sec_name, ehdr, write_out):
    """The x86-64 case (see the top): the .wbx_fs_sites section."""
    import re
    if not any(p[0] == PT_TLS and p[6] for p in phdrs):
        write_out(image, None)
        return
    if any(sec_name(sh) == SECTION_X86 for sh in shdrs):
        write_out(image, None)
        return
    code = [sh for sh in shdrs if sh[1] == SHT_PROGBITS and sh[2] & SHF_ALLOC and sh[2] & SHF_EXECINSTR]

    def file_bytes(addr, n):
        for sh in code:
            if sh[3] <= addr and addr + n <= sh[3] + sh[5]:
                return bytes(image[sh[4] + addr - sh[3]:sh[4] + addr - sh[3] + n])
        return b""

    listing = subprocess.run([objdump(), "-d", "--no-show-raw-insn", path],
                             capture_output=True, text=True, errors="replace")
    if listing.returncode != 0:
        fail(f"{name}: objdump could not read it: {listing.stderr.strip()[:200]}")
    sites, other = [], []
    line_re = re.compile(r"^\s*([0-9a-f]+):\s+(.*)$")
    for line in listing.stdout.splitlines():
        m = line_re.match(line)
        if not m or "%fs:" not in m.group(2):
            continue
        addr = int(m.group(1), 16)
        (sites if is_tp_load(file_bytes(addr, 9)) else other).append(addr)

    (ident, e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
     e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = ehdr
    shstr = shdrs[e_shstrndx]
    # the section, then a section-name table that names it and the section
    # headers, appended - nothing already in the file moves, and nothing the
    # guest loads changes
    while len(image) % 8:
        image.append(0)
    data_off = len(image)
    image += struct.pack("<QQ", 1, len(other)) + b"".join(struct.pack("<Q", a) for a in sites)
    new_shstr_off = len(image)
    name_off = len(shstrtab)
    image += shstrtab + SECTION_X86.encode() + b"\0"
    shstr[4], shstr[5] = new_shstr_off, len(shstrtab) + len(SECTION_X86) + 1
    while len(image) % 8:
        image.append(0)
    new_shoff = len(image)
    shdrs.append([name_off, SHT_PROGBITS, 0, 0, data_off, 16 + 8 * len(sites), 0, 0, 8, 8])
    for sh in shdrs:
        image += SHDR.pack(*sh)
    EHDR.pack_into(image, 0, ident, e_type, e_machine, e_version, e_entry, e_phoff, new_shoff, e_flags,
                   e_ehsize, e_phentsize, e_phnum, e_shentsize, len(shdrs), e_shstrndx)
    said = f"{len(sites)} thread-pointer load(s) listed for an Intel Mac to patch"
    if other:
        said += (f"; {len(other)} other %fs reference(s) (first at {other[0]:#x}), which an Intel Mac "
                 "cannot run: build with -mno-tls-direct-seg-refs")
    write_out(image, said)


def link_then_rewrite(command):
    """The second form: a guest link, and this right after it, as one step a
    build can name (meson's custom_target runs one command)."""
    if "-o" not in command or command.index("-o") + 1 >= len(command):
        fail("a link command with no -o: " + " ".join(command))
    out = command[command.index("-o") + 1]
    # a build-tree tool comes as a bare relative path (meson's "musl-gcc"),
    # which exec would look for on PATH
    if os.sep not in command[0] and os.path.isfile(command[0]):
        command = [os.path.abspath(command[0])] + command[1:]
    done = subprocess.run(command)
    if done.returncode != 0:
        sys.exit(done.returncode)
    main([sys.argv[0], out])


def main(argv):
    if len(argv) >= 2 and argv[1] == "--":
        link_then_rewrite(argv[2:])
        return
    if len(argv) not in (2, 3):
        sys.exit("\n".join(__doc__.strip().splitlines()[-2:]))
    src = argv[1]
    dst = argv[2] if len(argv) == 3 else src
    with open(src, "rb") as f:
        image = bytearray(f.read())
    name = src

    if len(image) < EHDR.size or image[:4] != b"\x7fELF" or image[4] != 2 or image[5] != 1:
        fail(f"{name}: not a little-endian ELF64 image")
    (ident, e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
     e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = EHDR.unpack_from(image, 0)

    def write_out(data, what):
        if dst != src or what:
            with open(dst, "wb") as f:
                f.write(data)
        if what:
            print(f"wbx-tp-rewrite: {name}: {what}")

    if e_machine not in (EM_X86_64, EM_AARCH64):
        fail(f"{name}: machine {e_machine} is neither x86-64 nor aarch64")
    if e_shentsize != SHDR.size or e_phentsize != PHDR.size:
        fail(f"{name}: unexpected header sizes")

    shdrs = [list(SHDR.unpack_from(image, e_shoff + i * SHDR.size)) for i in range(e_shnum)]
    phdrs = [list(PHDR.unpack_from(image, e_phoff + i * PHDR.size)) for i in range(e_phnum)]
    shstr = shdrs[e_shstrndx]
    shstrtab = bytes(image[shstr[4]:shstr[4] + shstr[5]])

    def sec_name(sh):
        end = shstrtab.index(b"\0", sh[0])
        return shstrtab[sh[0]:end].decode()

    if e_machine == EM_X86_64:
        list_x86_tp_loads(name, src, image, shdrs, phdrs, shstrtab, sec_name,
                          EHDR.unpack_from(image, 0), write_out)
        return

    code = [i for i, sh in enumerate(shdrs)
            if sh[1] == SHT_PROGBITS and sh[2] & SHF_ALLOC and sh[2] & SHF_EXECINSTR]

    # Data inside code: the AArch64 ELF ABI's mapping symbols mark where each
    # run of code ($x) and data ($d) starts, per section.
    marks = {i: [] for i in code}
    for sh in shdrs:
        if sh[1] != SHT_SYMTAB:
            continue
        strtab = shdrs[sh[6]]
        names = image[strtab[4]:strtab[4] + strtab[5]]
        for k in range(sh[5] // SYM.size):
            st_name, st_info, st_other, st_shndx, st_value, st_size = SYM.unpack_from(image, sh[4] + k * SYM.size)
            if st_shndx not in marks:
                continue
            end = names.index(b"\0", st_name)
            label = bytes(names[st_name:end])
            if label in (b"$x", b"$d") or label.startswith((b"$x.", b"$d.")):
                marks[st_shndx].append((st_value, label[1:2] == b"x"))

    for runs in marks.values():
        runs.sort()
    starts = {i: [start for start, _ in runs] for i, runs in marks.items()}

    def is_code(i, addr):
        k = bisect.bisect_right(starts[i], addr)   # the last mark at or below addr
        return k == 0 or marks[i][k - 1][1]

    already = any(sec_name(sh) == SECTION for sh in shdrs)

    sites, writes, signing, refused = [], [], [], []
    for i in code:
        sh = shdrs[i]
        addr, off, size = sh[3], sh[4], sh[5]
        for k, (word,) in enumerate(struct.iter_unpack("<I", image[off:off + size - size % 4])):
            if word >> 24 not in (0xD5, 0xDA, 0xD6, 0xD7, 0xF8, 0x9A):   # none of the below
                continue
            top = word & ~0x1F
            if top == MRS_TPIDR or top == MSR_TPIDR:
                if not is_code(i, addr + 4 * k):
                    continue
                if top == MSR_TPIDR:
                    writes.append(addr + 4 * k)
                else:
                    sites.append((addr + 4 * k, off + 4 * k, word & 0x1F))
            elif word in PAC_HINTS:
                if is_code(i, addr + 4 * k):
                    signing.append(off + 4 * k)
            elif pac_other(word) and is_code(i, addr + 4 * k):
                refused.append(f"{addr + 4 * k:#x} ({pac_other(word)})")

    if writes:
        fail(f"{name}: writes TPIDR_EL0 at " + ", ".join(hex(a) for a in writes[:8])
             + " - an aarch64 guest sets its thread pointer through the host (set_thread_area)")
    if refused:
        fail(f"{name}: {len(refused)} pointer-authentication instruction(s) a CPU without it cannot run, at "
             + ", ".join(refused[:8]) + " - built for a newer CPU than the machine's (-march=armv8.3-a or later)")
    # (the hint-space ones: see the top)
    for foff in signing:
        struct.pack_into("<I", image, foff, NOP)
    unsigned = f"{len(signing)} return-address signing instruction(s) made nops" if signing else None

    def finish(what):
        write_out(image, "; ".join(w for w in (unsigned, what) if w) or None)

    if already:
        if sites:
            fail(f"{name}: has {SECTION} but still reads TPIDR_EL0 at " + ", ".join(hex(a) for a in sites[:8]))
        finish(None)
        return
    if not sites:
        finish("reads no thread pointer" if signing else "reads no thread pointer; unchanged")
        return

    loads = [p for p in phdrs if p[0] == PT_LOAD]
    need = 12 * sum(1 for _, _, reg in sites if reg != 31)

    # The room emulibc keeps in the code: its header on a 16-byte boundary of
    # an executable segment, the room after it still all zero (unused).
    room = None
    for p in loads:
        if room or not p[1] & PF_X:
            continue
        at = image.find(ROOM_MAGIC, p[2], p[2] + p[5])
        while at >= 0 and not room:
            size = struct.unpack_from("<I", image, at + len(ROOM_MAGIC))[0]
            if (p[3] + at - p[2]) % 16 == 0 and at + 16 + size <= p[2] + p[5] \
                    and not any(image[at + 16:at + 16 + size]):
                room = (p[3] + at - p[2] + 16, at + 16, size)   # address, file offset, size
            at = image.find(ROOM_MAGIC, at + 1, p[2] + p[5])
    in_room = room is not None and need <= room[2]
    if in_room:
        seg_addr = room[0]
    else:
        # A segment of their own: after everything the image loads, on its own
        # 64 KiB page, file offset congruent to the address as a loader wants.
        top_addr = max(p[3] + p[6] for p in loads)   # vaddr + memsz: past the .bss
        seg_addr = (top_addr + SEGMENT_ALIGN - 1) & ~(SEGMENT_ALIGN - 1)
        for p in loads:   # (a segment laid over the .bss would be zeroed by it, or zero it)
            if p[3] < seg_addr + need and seg_addr < p[3] + p[6]:
                fail(f"{name}: the trampolines at {seg_addr:#x} would overlap the segment at {p[3]:#x}")
    where = ("" if in_room else "; the image has no room for them in its code (emulibc)" if room is None
             else f"; the room in its code holds {room[2] // 12}, and it needs {need // 12}")

    tramp = bytearray()
    for pc, foff, reg in sites:
        if reg == 31:                    # mrs xzr: reads nothing
            struct.pack_into("<I", image, foff, NOP)
            continue
        t = seg_addr + len(tramp)
        a = adrp(reg, t, TP_SLOT)
        back = branch(t + 8, pc + 4)
        there = branch(pc, t)
        if a is None or back is None or there is None:
            fail(f"{name}: the read at {pc:#x} is too far from the trampolines at {t:#x} "
                 f"(a branch reaches 128 MiB) or they from the slot (adrp reaches 4 GiB){where}")
        tramp += struct.pack("<III", a, ldr_x(reg, reg), back)
        struct.pack_into("<I", image, foff, there)
    if not tramp:
        finish(f"{len(sites)} empty thread-pointer read(s) made nops")
        return

    if in_room:
        image[room[1]:room[1] + len(tramp)] = tramp

    # A new segment's program header: the headers stay where they are and gain
    # one entry. (In the room, the trampolines are in a segment already.) The guest
    # reads them from memory (musl finds its PT_TLS at __ehdr_start + e_phoff,
    # cxxglue its PT_LOADs and PT_GNU_EH_FRAME), so they must stay inside the
    # first segment. Where the linker left the rest of that page empty the
    # entry goes after them. Where it did not - binutils on a distribution
    # whose gcc marks objects for BTI puts .note.gnu.property there - the
    # PT_GNU_PROPERTY entry gives up its slot: it repeats the PT_NOTE entry
    # beside it for a kernel's sake, and nothing loads a guest but miniBox,
    # which reads neither.
    if not in_room:
        ph_end = e_phoff + (e_phnum + 1) * PHDR.size
        first = min(p for p in loads if p[2] == 0) if any(p[2] == 0 for p in loads) else None
        if first is None or ph_end > first[2] + first[5]:   # offset + filesz
            fail(f"{name}: its program headers are not inside its first segment")
        ph_room = not any(image[e_phoff + e_phnum * PHDR.size:ph_end])
        for i, sh in enumerate(shdrs):
            if i and sh[1] != 8 and sh[5] and sh[4] < ph_end and e_phoff + e_phnum * PHDR.size < sh[4] + sh[5]:
                ph_room = False
        if not ph_room:
            spare = [i for i, p in enumerate(phdrs) if p[0] == PT_GNU_PROPERTY]
            if not spare:
                fail(f"{name}: no room after its program headers for one more, and no PT_GNU_PROPERTY to give way")
            del phdrs[spare[0]]

    # Append the trampolines, then a section-name table that names them and
    # the section headers - those two moved to the end whole, so nothing
    # already in the file changes place (nothing reads them from memory).
    def pad_to(align, congruent=0):
        while len(image) % align != congruent % align:
            image.append(0)

    if in_room:
        seg_off = room[1]
    else:
        pad_to(SEGMENT_ALIGN, seg_addr)
        seg_off = len(image)
        image += tramp

    pad_to(1)
    new_shstr_off = len(image)
    name_off = len(shstrtab)
    image += shstrtab + SECTION.encode() + b"\0"
    shstr[4], shstr[5] = new_shstr_off, len(shstrtab) + len(SECTION) + 1

    pad_to(8)
    new_shoff = len(image)
    shdrs.append([name_off, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, seg_addr, seg_off, len(tramp), 0, 0, 4, 0])
    for sh in shdrs:
        image += SHDR.pack(*sh)

    if not in_room:
        phdrs.append([PT_LOAD, PF_R | PF_X, seg_off, seg_addr, seg_addr, len(tramp), len(tramp), SEGMENT_ALIGN])
    for i, ph in enumerate(phdrs):
        PHDR.pack_into(image, e_phoff + i * PHDR.size, *ph)

    EHDR.pack_into(image, 0, ident, e_type, e_machine, e_version, e_entry, e_phoff, new_shoff, e_flags,
                   e_ehsize, e_phentsize, len(phdrs), e_shentsize, len(shdrs), e_shstrndx)
    finish(f"{len(sites)} thread-pointer read(s) now read {TP_SLOT:#x} "
           f"({len(tramp)} bytes of trampolines at {seg_addr:#x}, "
           f"{'in the room in the code' if in_room else 'in a segment of their own'})")


if __name__ == "__main__":
    main(sys.argv)
