#!/usr/bin/env python3
"""The GPU bridge's master list and generator (source/gl).

1. The list is append-only: its first FROZEN names are the ones every built
   core means by their opcodes. Appending is free; changing one of these,
   removing one or putting one between them fails here.
2. The generator makes wrappers for the compatibility profile's entry points
   from a header that declares them (tests/gl/glad/gl.h, glad's shape), each
   with the master list's opcode, and the name makers mark what they hand
   out: glGenLists the last name of its range, glGenProgramsARB each program,
   glFenceSync the generation of the fence's name (2026-12-12).
   The guest half is compiled and run against a stand-in for the host.

    test_gl_list.py <miniBox checkout> <work dir> [<c++ compiler>]
"""
import hashlib
import os
import subprocess
import sys

# The list as of 2026-12-08: 752 names of the core profile, then the
# compatibility profile's 523. Appending changes neither number.
FROZEN = 1275
FROZEN_SHA256 = "b6a31c077c86737f3cc1a65511de4a8e9192e0ef40aff7ad3f6fcac2f0f2ddd3"

root, work = sys.argv[1], sys.argv[2]
cxx = sys.argv[3] if len(sys.argv) > 3 else "c++"
os.makedirs(work, exist_ok=True)
master_path = os.path.join(root, "source/gl/gl-entry-points.txt")
names = [l.split("#", 1)[0].strip() for l in open(master_path)]
names = [n for n in names if n]
failed = 0

def check(ok, what):
    global failed
    print(("ok: " if ok else "FAIL: ") + what)
    failed += 0 if ok else 1

digest = hashlib.sha256("\n".join(names[:FROZEN]).encode()).hexdigest()
check(len(names) >= FROZEN and digest == FROZEN_SHA256,
      f"the first {FROZEN} names are as frozen (append only): {digest[:16]}")
check(len(set(names)) == len(names), "no name twice")
for n in ("glBegin", "glVertex3f", "glGenLists", "glProgramStringARB", "glLoadProgramNV"):
    check(n in names[752:FROZEN], f"{n} is among the compatibility profile's")

# The generator over the stand-in header, for a core that names five
subset = os.path.join(work, "subset.txt")
open(subset, "w").write("glGetString\nglGenTextures\nglBegin\nglVertex3f\nglEnd\nglGenLists\nglGenProgramsARB\nglFenceSync\n")
gen = subprocess.run([sys.executable, os.path.join(root, "source/gl/gen-gl-bridge.py"),
                      os.path.join(root, "tests/gl/glad/gl.h"), master_path, work, "--only", subset],
                     capture_output=True, text=True)
check(gen.returncode == 0 and "8 entry points generated" in gen.stdout, f"generated: {gen.stdout.strip()}{gen.stderr.strip()}")

# A guest calling them through a stand-in host that records the opcodes
main = os.path.join(work, "main.cpp")
open(main, "w").write(r"""
#include <glad/gl.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#include "gl-bridge.h"
#include "gl-bridge-ops.h"
PFNGLGETSTRINGPROC glad_glGetString; PFNGLGENTEXTURESPROC glad_glGenTextures;
PFNGLBEGINPROC glad_glBegin; PFNGLVERTEX3FPROC glad_glVertex3f; PFNGLENDPROC glad_glEnd;
PFNGLGENLISTSPROC glad_glGenLists; PFNGLCALLLISTPROC glad_glCallList; PFNGLGENPROGRAMSARBPROC glad_glGenProgramsARB;
PFNGLFENCESYNCPROC glad_glFenceSync;
static std::vector<uint64_t> ops;
static const ChimeraGlNameMarks *marks;
static uint64_t host(uint64_t op, uint64_t a, uint64_t b, uint64_t, uint64_t, uint64_t)
{
	if (op == GL_OP_LIST_LENGTH) return 100000;
	if (op == GL_OP_NAME_MARKS) { marks = (const ChimeraGlNameMarks *)(uintptr_t)a; return 0; }
	ops.push_back(op);
	if (op == CHIMERA_GL_OP_glGenLists) return 5;          /* names 5, 6, 7 */
	if (op == CHIMERA_GL_OP_glFenceSync) return 0x700000003ull;   /* generation 7, slot 2 */
	if (op == CHIMERA_GL_OP_glGenProgramsARB) {
		auto *p = (ChimeraGlArgs_glGenProgramsARB *)(uintptr_t)a;
		for (GLsizei i = 0; i < p->n; i++) p->programs[i] = 40 + i;
	}
	return 0;
}
int main()
{
	if (!chimera_gl_install(host)) return 2;
	glad_glBegin(4); glad_glVertex3f(1, 2, 3); glad_glEnd();
	const GLuint first = glad_glGenLists(3);
	GLuint progs[2] = {0, 0};
	glad_glGenProgramsARB(2, progs);
	const GLsync fence = glad_glFenceSync(0x9117, 0);
	std::printf("%llu %llu %llu %u %u %u %u %u %u %llx\n", (unsigned long long)ops[0], (unsigned long long)ops[1],
		(unsigned long long)ops[2], first, marks->kinds, marks->high[CHIMERA_GL_NAME_LIST],
		marks->high[CHIMERA_GL_NAME_ASM_PROGRAM], progs[1], marks->high[CHIMERA_GL_NAME_SYNC],
		(unsigned long long)(uintptr_t)fence);
	return 0;
}
""")
exe = os.path.join(work, "gl_list_guest")
build = subprocess.run([cxx, "-std=c++17", "-I" + os.path.join(root, "tests/gl"), "-I" + os.path.join(root, "source/gl"),
                        "-I" + work, os.path.join(work, "gl-bridge-guest.cpp"), main, "-o", exe],
                       capture_output=True, text=True)
check(build.returncode == 0, "the guest half compiles" + ("" if build.returncode == 0 else ": " + build.stderr[:600]))
if build.returncode == 0:
    out = subprocess.run([exe], capture_output=True, text=True).stdout.split()
    want = [str(100 + names.index(n)) for n in ("glBegin", "glVertex3f", "glEnd")]
    check(out[:3] == want, f"glBegin, glVertex3f and glEnd carry the master list's opcodes ({' '.join(out[:3])})")
    check(out[3] == "5", "glGenLists answers what the host handed out")
    check(out[4] == "13", f"the guest keeps 13 marks: 12 kinds of name and the fences' generation ({out[4]})")
    check(out[5] == "7", f"glGenLists(3) from 5 marks list 7, the last of its range ({out[5]})")
    check(out[6] == "41" and out[7] == "41", f"glGenProgramsARB marks its highest program ({out[6]})")
    check(out[8] == "7" and out[9] == "700000003",
          f"glFenceSync marks the generation of the name it hands back ({out[8]}, {out[9]})")

print(f"== {failed} failed")
sys.exit(1 if failed else 0)
