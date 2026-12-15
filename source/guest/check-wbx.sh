#!/bin/sh
# Guest-image hygiene check: a .wbx must not touch %fs BY ACCIDENT.
#
# There are two kinds of guest, and the difference is whether the image
# declares thread-local storage of its own.
#
# A guest with NO PT_TLS segment (every C/C++ guest on the waterbox musl, which
# reaches its thread pointer through %gs) must never touch %fs at all. The
# sandbox leaves fs alone for such a guest, so on Linux an fs access silently
# reads the HOST thread's TLS block - it even appears to work, because glibc
# keeps its stack guard at fs:0x28 and the canary compares a host value with
# itself - and on Windows the fs base of a user thread is 0 and the same
# instruction kills the process. Both are host leaks.
#
# A guest WITH a PT_TLS segment (a Rust guest: std uses thread locals
# throughout) is a different animal. miniBox gives such a guest its own %fs
# around every entry and puts the host's back on the way out, so thread locals
# there are the guest's own memory and are expected. Rejecting them would mean
# rejecting Rust.
#
# How fs code sneaks in even with the right flags:
#   - thread_local variables (compile them out; the TLS symbol check below)
#   - __attribute__((target(...))) functions: gcc RESETS target flags there,
#     dropping -mstack-protector-guard=global and reverting the canary to
#     fs:0x28 (zstd's DYNAMIC_BMI2 bodies, libstdc++'s rdrand helpers).
#     -fno-stack-protector is the cure: -f flags survive target attributes.
#
# usage: check-wbx.sh <core.wbx> [<waterbox.config>]   (exits nonzero on any violation)
set -eu
wbx="$1"
[ -f "$wbx" ] || { echo "check-wbx: $wbx not found" >&2; exit 1; }
# The checks below send the tools' errors to /dev/null and end in grep or awk,
# so a missing tool or a file it cannot read would pass as "clean". Ask first.
for tool in readelf objdump od; do
	command -v "$tool" >/dev/null 2>&1 || { echo "check-wbx: $tool is needed and was not found" >&2; exit 1; }
done
readelf -hW "$wbx" >/dev/null 2>&1 || { echo "check-wbx: $wbx is not an ELF file readelf can read" >&2; exit 1; }

# Does the image declare non-empty TLS of its own? That is what miniBox itself
# keys the %fs swap on (mb_elf_has_tls), so the check asks the same question.
# On x86-64 an image with non-empty PT_TLS also needs .wbx_fs_sites with zero
# non-patchable %fs references (from wbx-tp-rewrite.py + -mno-tls-direct-seg-refs)
# unless macos-x86_64 is excluded in waterbox.config, as Intel Macs cannot set
# %fs and refuse any image without the rewrite table or with other %fs uses.
# An archive or a single object has no segments and no linked %fs story of its
# own; only the red-zone rule below applies to it.
has_tls_segment=""
if ! readelf -hW "$wbx" 2>/dev/null | grep -q 'Type:.*EXEC'; then
	has_tls_segment="skip"
fi
[ "$has_tls_segment" = "skip" ] || has_tls_segment="$(readelf -lW "$wbx" 2>/dev/null | awk '$1 == "TLS" && $6 != "" && $6 !~ /^0x0+$/ && $6 != "0" { print "yes"; exit }')"

x86_tls_note=""
if [ "$has_tls_segment" = "yes" ]; then
	echo "check-wbx: $wbx declares PT_TLS; %fs is the guest's own and is handled by the host"
	if readelf -hW "$wbx" 2>/dev/null | grep -qE 'Machine:.*(X86-64|x86-64)'; then
		wbx_cfg="${2:-}"
		if [ -n "$wbx_cfg" ]; then
			[ -f "$wbx_cfg" ] || { echo "check-wbx: $wbx_cfg not found" >&2; exit 1; }
		else
			d="$(dirname "$wbx")"
			lvl=0
			while [ "$lvl" -lt 4 ]; do
				for cand in "$d/waterbox.config" "$d/waterbox/waterbox.config" "$d/package/waterbox.config" "$d/package-box/waterbox.config"; do
					if [ -f "$cand" ]; then
						wbx_cfg="$cand"
						break
					fi
				done
				[ -n "$wbx_cfg" ] && break
				[ -e "$d/.git" ] && break
				parent="$(dirname "$d")"
				[ "$parent" = "$d" ] && break
				d="$parent"
				lvl=$((lvl + 1))
			done
		fi
		check_intel_mac="yes"
		if [ -n "$wbx_cfg" ]; then
			command -v python3 >/dev/null 2>&1 || { echo "check-wbx: python3 is needed to read $wbx_cfg" >&2; exit 1; }
			runs_mode="$(python3 -I - "$wbx_cfg" <<'PYEOF'
import json, sys
with open(sys.argv[1], "r", encoding="utf-8") as f:
    cfg = json.load(f)
if isinstance(cfg, dict):
    runs_on = cfg.get("runsOn")
    if isinstance(runs_on, list) and "macos-x86_64" not in runs_on:
        print("exclude")
PYEOF
)"
			if [ "$runs_mode" = "exclude" ]; then
				check_intel_mac=""
				x86_tls_note=", macos-x86_64 excluded"
			fi
		fi
		if [ "$check_intel_mac" = "yes" ]; then
			fs_sec="$(readelf -SW "$wbx" 2>/dev/null | awk '{ sub(/^.*\] */, ""); if ($1 == ".wbx_fs_sites") { print $4, $5; exit } }')"
			if [ -z "$fs_sec" ]; then
				echo "check-wbx: $wbx has PT_TLS on x86-64 without .wbx_fs_sites (Intel Mac refuses it; finish the link with wbx-tp-rewrite.py or exclude macos-x86_64 from runsOn)" >&2
				exit 1
			fi
			fs_off_hex="${fs_sec%% *}"
			fs_sz_hex="${fs_sec#* }"
			fs_off=$((0x$fs_off_hex))
			fs_sz=$((0x$fs_sz_hex))
			if [ "$fs_sz" -lt 16 ]; then
				echo "check-wbx: $wbx has truncated .wbx_fs_sites ($fs_sz bytes)" >&2
				exit 1
			fi
			fs_hdr="$(od -An -v -t u8 -j "$fs_off" -N 16 "$wbx" | awk '{ for (i = 1; i <= NF; i++) a[++n] = $i } END { print a[1], a[2] }')"
			fs_fmt="${fs_hdr%% *}"
			fs_other="${fs_hdr#* }"
			if [ "${fs_fmt:-0}" -ne 1 ]; then
				echo "check-wbx: $wbx has unsupported .wbx_fs_sites format $fs_fmt" >&2
				exit 1
			fi
			if [ "${fs_other:-0}" -ne 0 ]; then
				echo "check-wbx: $wbx has $fs_other non-patchable %fs reference(s) in .wbx_fs_sites (Intel Mac refuses it; compile with -mno-tls-direct-seg-refs or exclude macos-x86_64 from runsOn)" >&2
				exit 1
			fi
			x86_tls_note=", .wbx_fs_sites clean"
		fi
	fi
fi

tls=""
[ "$has_tls_segment" = "" ] && tls="$(readelf -sW "$wbx" 2>/dev/null | awk '$4 == "TLS"' | head -5)"
if [ -n "$tls" ]; then
	echo "check-wbx: $wbx has TLS symbols but no PT_TLS segment - thread_local in guest code with nowhere to live:" >&2
	echo "$tls" >&2
	exit 1
fi

fscount=0
[ "$has_tls_segment" = "" ] && fscount="$(objdump -d "$wbx" 2>/dev/null | grep -c '%fs:' || true)"
if [ "$fscount" -ne 0 ]; then
	echo "check-wbx: $wbx contains $fscount %fs-relative accesses (host leak; fatal on Windows):" >&2
	objdump -d "$wbx" | awk '/^[0-9a-f]+ </{fn=$2} /%fs:/{print "  " fn}' | sort -u >&2
	exit 1
fi

# ---- return-address signing (aarch64) --------------------------------------
# A return address signed with pointer authentication carries a signature made
# with a key the host picks for each process: left in guest memory, it is a
# different number in the next process, and the same movie saves different
# states (MACHINE-SPEC, "aarch64"; Chimera issue 721). Guest code is built
# without it, and wbx-tp-rewrite.py makes nops of what a library built
# elsewhere brings (the distribution's libgcc), so a linked image has none.
# This is the check that the image went through that step, and that a stray
# object was not built with -mbranch-protection. An object or archive is
# checked too, and is expected to fail when it was built with signing.
if readelf -hW "$wbx" 2>/dev/null | grep -q 'Machine:.*AArch64'; then
	dis=""
	entry="$(readelf -hW "$wbx" 2>/dev/null | awk '/Entry point address/ { print $4; exit }')"
	for tool in objdump aarch64-linux-gnu-objdump aarch64-elf-objdump; do
		# (an objdump for another CPU says it cannot disassemble, and fails)
		if command -v "$tool" >/dev/null 2>&1 &&
			"$tool" -d --start-address="$entry" --stop-address="$((entry + 4))" "$wbx" >/dev/null 2>&1; then
			dis="$tool"
			break
		fi
	done
	[ -n "$dis" ] || { echo "check-wbx: no objdump here reads aarch64 code ($wbx)" >&2; exit 1; }
	# paciasp and the others, by name or as the hint they are (hint #7, #8,
	# #10, #12, #14 and #24-#31), and the forms outside the hint space
	signed="$("$dis" -d --no-show-raw-insn "$wbx" 2>/dev/null | awk '
		/^[0-9a-f]+ <.*>:$/ { fn = $2; next }
		$2 ~ /^(pac|aut)(ia|ib|da|db|iz|dz)/ || $2 ~ /^(xpac|pacga$|reta|bra|blra|ldra|ereta)/ ||
		($2 == "hint" && $3 ~ /^#0x(7|8|a|c|e|18|19|1a|1b|1c|1d|1e|1f)$/) { n[fn]++ }
		END { for (f in n) printf "  %6d  %s\n", n[f], f }' | sort -rn)"
	if [ -n "$signed" ]; then
		total="$(echo "$signed" | awk '{ s += $1 } END { print s }')"
		echo "check-wbx: $wbx has $total pointer-authentication instructions (return-address signing) - link it through wbx-tp-rewrite.py, and build guest code with -mbranch-protection=none:" >&2
		echo "$signed" | head -40 >&2
		[ "$(echo "$signed" | wc -l)" -gt 40 ] && echo "  ... $(echo "$signed" | wc -l) symbols in all" >&2
		exit 1
	fi
	unsigned=", no return-address signing"
	# x18 is not the guest's either (MACHINE-SPEC, "aarch64"): Linux lends it to
	# code, Windows keeps the thread's TEB in it, and macOS zeroes it when it
	# likes. So guest code is built with -ffixed-x18 - the kit's flags, musl,
	# libstdc++ and, for the quad-precision routines musl's strtod, scanf and
	# printf reach, the sysroot's libgcc (build-libgcc-tf.sh). Anything that
	# still reads or writes x18 or w18 runs on Linux and computes something
	# else, or crashes, elsewhere: a library built without the flag,
	# hand-written assembly, another member of the compiler's libgcc. Only a
	# linked image is checked: an archive holds members no core may link, and
	# those are only refused once one is linked.
	if [ "$has_tls_segment" != "skip" ]; then
		# operands only: what <...> and // add (symbol names, comments) is not a register
		x18="$("$dis" -d --no-show-raw-insn "$wbx" 2>/dev/null | awk '
			/^[0-9a-f]+ <.*>:$/ { fn = $2; sub(/^</, "", fn); sub(/>:$/, "", fn); next }
			/\t/ { ins = $0; sub(/^[^\t]*\t/, "", ins); gsub(/<[^>]*>/, "", ins); sub(/\/\/.*/, "", ins)
			       if (ins ~ /(^|[^a-z0-9_])[xw]18([^0-9a-z_]|$)/) n[fn]++ }
			END { for (f in n) printf "  %6d  %s\n", n[f], f }' | sort -rn)"
		if [ -n "$x18" ]; then
			echo "check-wbx: $wbx uses x18, which is not the guest's (Windows keeps its TEB there, macOS zeroes it) - build with -ffixed-x18:" >&2
			echo "$x18" | head -40 >&2
			exit 1
		fi
		unsigned="$unsigned, no x18"
	fi
fi

# ---- the red zone ----------------------------------------------------------
# A guest may be interrupted by a dirty-tracking fault at any instruction, and
# on Windows the exception is delivered onto the guest's own stack, where the
# bytes below rsp do not survive it (miniBox docs/RED-ZONE.md: a leaf function
# that had spilled its limits there read them back as zeros, and the machine
# parted from Linux). So no guest code may keep anything below rsp: every
# object is built with -mno-red-zone (the musl-gcc specs carry it), and this
# is the check that a stray object, archive or hand-written routine did not
# slip past that. The rule is zero memory operands with a negative
# displacement from rsp, reported by symbol; the only exceptions are named in
# red-zone-allowlist.txt, each with the reason it is safe.
#
# This also runs on an archive (.a) or object (.o): the sysroot's own
# libraries are checked the same way.
allow="$(dirname "$0")/red-zone-allowlist.txt"
redzone="$(objdump -d --no-show-raw-insn "$wbx" 2>/dev/null \
	| awk -v allow="$allow" '
		BEGIN { while ((getline line < allow) > 0) { sub(/#.*/, "", line); gsub(/^[ \t]+|[ \t]+$/, "", line); if (line != "") ok[line] = 1 } }
		/^[0-9a-f]+ <.*>:$/ { fn = $2; sub(/^</, "", fn); sub(/>:$/, "", fn); next }
		# lea is address arithmetic, not a memory access: "lea -0x8(%rsp),%rsp"
		# IS the stack allocation, and "lea -0x1000(%rsp),%rax" is how a
		# variable-length array is set up. Neither keeps anything below rsp.
		/^ *[0-9a-f]+:\tlea |\tlea    / { next }
		# Only the unambiguous form, "-disp(%rsp)". An INDEXED operand such as
		# -0x8(%rsp,%rax,8) resolves above %rsp for any nonzero index and
		# cannot be judged without running the code, so counting it would
		# report compiler-generated frame indexing as a violation.
		/-0x[0-9a-f]+\(%rsp\)/ { if (!(fn in ok)) hits[fn]++ }
		END { for (f in hits) printf "  %6d  %s\n", hits[f], f }' \
	| sort -rn)"
if [ -n "$redzone" ]; then
	total="$(echo "$redzone" | awk '{ s += $1 } END { print s }')"
	echo "check-wbx: $wbx has $total memory operands below rsp (red zone) - guest code must be built with -mno-red-zone:" >&2
	echo "$redzone" | head -40 >&2
	[ "$(echo "$redzone" | wc -l)" -gt 40 ] && echo "  ... $(echo "$redzone" | wc -l) symbols in all" >&2
	exit 1
fi

# ---- the machine's specification -------------------------------------------
# The host reads __wbx_machine_spec by its name among the image's global
# symbols. A definition the compiler made local - a C++ const at namespace
# scope, which is internal even inside extern "C" braces, or a static - is not
# found, and the host runs the guest as version 2 without a word. Under
# version 2 a bare mmap hint is mapped where it points, over whatever lives
# there: chimera-core-uzdoom's LLVM put its code over musl's blocks that way
# (2026-12-07), and the machine broke far from the cause. A guest that defines
# the symbol only locally meant to declare a version: refuse it.
if [ "$has_tls_segment" != "skip" ]; then
	spec_local="$(readelf -sW "$wbx" 2>/dev/null | awk '$5 == "LOCAL" && ($8 == "__wbx_machine_spec" || $8 ~ /^_ZL[0-9]+__wbx_machine_spec$/) { print $8 }' | head -1)"
	spec_global="$(readelf -sW "$wbx" 2>/dev/null | awk '$5 == "GLOBAL" && $8 == "__wbx_machine_spec" { print $8 }' | head -1)"
	if [ -n "$spec_local" ] && [ -z "$spec_global" ]; then
		echo "check-wbx: $wbx defines $spec_local only as a local symbol: the host cannot see it and runs the guest as machine spec version 2 - give it external linkage (in C++: declare it extern first)" >&2
		exit 1
	fi
fi

# ---- where the guest's memory starts ---------------------------------------
# The block starts at the image's lowest loaded page (MACHINE-SPEC section 1):
# on a 4 GiB boundary, or below 4 GiB on a 64 KiB boundary from 64 KiB up, an
# x86-64 guest only - a guest linked low to hold a Linux program at its fixed
# address (2026-12-07). Said here, at build time, rather than as a refusal
# when the core is first opened.
if [ "$has_tls_segment" != "skip" ]; then
	lowest=""
	for v in $(readelf -lW "$wbx" 2>/dev/null | awk '$1 == "LOAD" { print $3 }'); do
		n=$((v))
		[ "$n" -ne 0 ] || continue
		if [ -z "$lowest" ] || [ "$n" -lt "$lowest" ]; then lowest="$n"; fi
	done
	[ -z "$lowest" ] || lowest=$((lowest - lowest % 4096))
	machine="$(readelf -hW "$wbx" 2>/dev/null | awk -F: '/Machine:/ { gsub(/^[ \t]+/, "", $2); print $2 }')"
	if [ -n "$lowest" ]; then
		hex="$(printf '0x%x' "$lowest")"
		if [ "$lowest" -ge 4294967296 ]; then
			[ $((lowest % 4294967296)) -eq 0 ] || { echo "check-wbx: $wbx starts at $hex: at or above 4 GiB a guest's memory must start on a 4 GiB boundary" >&2; exit 1; }
		else
			case "$machine" in
				*X86-64*|*x86-64*) ;;
				*) echo "check-wbx: $wbx starts at $hex, below 4 GiB, which only an x86-64 guest may" >&2; exit 1 ;;
			esac
			if [ "$lowest" -lt 65536 ] || [ $((lowest % 65536)) -ne 0 ]; then
				echo "check-wbx: $wbx starts at $hex: below 4 GiB a guest's memory must start on a 64 KiB boundary, at 64 KiB or above (link it a little lower)" >&2
				exit 1
			fi
		fi
	fi
fi

if [ "$has_tls_segment" = "yes" ]; then
	echo "check-wbx: $wbx clean (PT_TLS; %fs handled by host${x86_tls_note:-}, nothing below rsp${unsigned:-})"
else
	echo "check-wbx: $wbx clean (no TLS symbols, no %fs accesses, nothing below rsp${unsigned:-})"
fi
