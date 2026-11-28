#!/bin/sh
# The guest's libgcc on aarch64: the compiler's own libgcc.a, with its
# quad-precision routines (long double: __addtf3, __multf3, __divtf3, the
# comparisons and the conversions) rebuilt with the guest's flags.
#
# Why: x18 is not the guest's (MACHINE-SPEC, "aarch64"). Windows keeps the
# thread's TEB in it and macOS zeroes it when it likes, so guest code is built
# with -ffixed-x18 - musl and libstdc++ included. libgcc is not built here: it
# comes with the compiler, which was built for Linux, where x18 is free, and
# GCC 16's __multf3 and __divtf3 use it as scratch. musl reaches them on its
# most ordinary paths (strtod and scanf through decfloat and __floatscan,
# printf through fmt_fp, fmodl, scalbnl, frexpl), so every aarch64 core linked
# them, and its arithmetic could change under it on Windows or macOS.
#
# How: the GCC source of the compiler's own version is fetched (as the
# libstdc++ build fetches it, and from the same mirrors), the members are
# compiled from libgcc/soft-fp exactly as libgcc compiles them, plus the
# guest's flags, and replace the archive's members of the same names. The
# result is installed in the guest sysroot's lib, which the musl-gcc specs
# (*link_libgcc) search before the compiler's own directory, so -lgcc finds it
# for every core with nothing to change in any core. The same source as the
# compiler's own members, so the same arithmetic, bit for bit: only the
# registers it may use differ. libgcc's other members are left as they are;
# check-wbx.sh fails a linked image that still touches x18.
#
# usage: build-libgcc-tf.sh <guest gcc> <musl-gcc> <tarball dir> <out libgcc.a> <stamp> [cflags...]
set -eu
cc="$1" musl_gcc="$2" tarballs="$3" out="$4" stamp="$5"
shift 5
# a path without a slash would be looked up in PATH, not where it is
case "$musl_gcc" in */*) ;; *) musl_gcc="./$musl_gcc" ;; esac

ar="ar"
case "$cc" in *-gcc) ar="${cc%gcc}ar" ;; esac
for tool in "$cc" "$ar" curl tar objdump; do
	command -v "$tool" >/dev/null 2>&1 || { echo "build-libgcc-tf: $tool is needed and was not found" >&2; exit 1; }
done

lib="$("$cc" -print-libgcc-file-name)"
[ -f "$lib" ] || { echo "build-libgcc-tf: $cc has no libgcc.a ($lib)" >&2; exit 1; }
V="$("$cc" -dumpfullversion)"

# The GCC source of this version. A distribution GCC may report a version no
# release carries (Fedora's 16.2.1 is a snapshot of the 16.2 branch, after
# 16.2.0): its release, x.y.0, is then the source. ftp.gnu.org is regularly
# unreachable from CI runners, so it is last.
mkdir -p "$tarballs"
for S in "$V" "$(echo "$V" | sed 's/[.][0-9]*$/.0/')"; do
	if [ ! -f "$tarballs/gcc-$S.tar.xz" ]; then
		for U in "https://mirrors.kernel.org/gnu/gcc/gcc-$S/gcc-$S.tar.xz" \
		         "https://ftpmirror.gnu.org/gcc/gcc-$S/gcc-$S.tar.xz" \
		         "https://gcc.gnu.org/pub/gcc/releases/gcc-$S/gcc-$S.tar.xz" \
		         "https://ftp.gnu.org/gnu/gcc/gcc-$S/gcc-$S.tar.xz"; do
			echo "build-libgcc-tf: fetching $U"
			if curl -fsSL --retry 3 --retry-delay 2 --connect-timeout 25 -o "$tarballs/gcc-$S.tar.xz.part" "$U"; then
				mv "$tarballs/gcc-$S.tar.xz.part" "$tarballs/gcc-$S.tar.xz"
				break
			fi
		done
	fi
	[ -f "$tarballs/gcc-$S.tar.xz" ] && break
done
[ -f "$tarballs/gcc-$S.tar.xz" ] || { echo "build-libgcc-tf: could not download the GCC $V source (or its release) from any mirror" >&2; exit 1; }

work="$(dirname "$out")/libgcc-tf-work"
rm -rf "$work"
mkdir -p "$work/obj"
# only what the members are compiled from: soft-fp, the aarch64 machine
# description, and longlong.h
tar -xJf "$tarballs/gcc-$S.tar.xz" -C "$work" \
	"gcc-$S/libgcc/soft-fp" "gcc-$S/libgcc/config/aarch64/sfp-machine.h" "gcc-$S/include/longlong.h"
src="$work/gcc-$S"

# The quad-precision members of libgcc/config/aarch64/t-softfp's list
# (softfp_float_modes tf with its int modes si di ti, the tf extensions and
# truncations). The _BitInt ones are left out: they follow a newer ABI than
# some compilers this runs with, and no core uses _BitInt.
members="addtf3 subtf3 multf3 divtf3 negtf2 eqtf2 getf2 letf2 unordtf2
fixtfsi fixtfdi fixtfti fixunstfsi fixunstfdi fixunstfti
floatsitf floatditf floattitf floatunsitf floatunditf floatuntitf
extendsftf2 extenddftf2 extendhftf2 trunctfsf2 trunctfdf2 trunctfhf2 trunctfbf2"

in_lib="$("$ar" t "$lib")"
replaced=""
for m in $members; do
	# a member this compiler's libgcc does not have is not added
	echo "$in_lib" | grep -qx "$m.o" || continue
	# libgcc's own flags for these (LIBGCC2_CFLAGS, and -fvisibility=hidden
	# with HIDE_EXPORTS as a static libgcc has them), then the guest's
	"$musl_gcc" -c -O2 -DIN_LIBGCC2 -fbuilding-libgcc -fno-stack-protector \
		-fvisibility=hidden -DHIDE_EXPORTS "$@" \
		-I"$src/libgcc/config/aarch64" -I"$src/libgcc/soft-fp" -I"$src/include" \
		-o "$work/obj/$m.o" "$src/libgcc/soft-fp/$m.c"
	replaced="$replaced $m.o"
done
[ -n "$replaced" ] || { echo "build-libgcc-tf: $lib has none of the quad-precision members" >&2; exit 1; }

# What was built must leave x18 alone, or this was all for nothing.
x18_re='(^|[^a-z0-9_])[xw]18([^0-9a-z_]|$)'
for o in $replaced; do
	if objdump -d --no-show-raw-insn "$work/obj/$o" | sed 's/<[^>]*>//g; s@//.*@@' | grep -qE "$x18_re"; then
		echo "build-libgcc-tf: $o still uses x18 - are the guest's flags (-ffixed-x18) passed?" >&2
		exit 1
	fi
done

cp "$lib" "$out.tmp"
chmod u+w "$out.tmp"
# `ar r` replaces the members of the same names in place
(cd "$work/obj" && "$ar" r "$out.tmp" $replaced)
"$ar" s "$out.tmp"
mv "$out.tmp" "$out"
rm -rf "$work"

# What of libgcc still uses x18 is listed, not refused: a core links only the
# members it references, and check-wbx.sh fails an image that pulled one in.
# Each member is headed "addtf3.o:  file format ..." by GNU objdump and
# "libgcc.a(addtf3.o):  file format ..." by LLVM's (macOS).
left="$(objdump -d --no-show-raw-insn "$out" 2>/dev/null | awk -v re="$x18_re" '
	/file format/ { obj = $1; sub(/:$/, "", obj); sub(/^.*\(/, "", obj); sub(/\)$/, "", obj); next }
	/\t/ { ins = $0; sub(/^[^\t]*\t/, "", ins); gsub(/<[^>]*>/, "", ins); sub(/\/\/.*/, "", ins); if (ins ~ re) n[obj] = 1 }
	END { for (o in n) printf " %s", o }')"
echo "build-libgcc-tf: $out: libgcc $V, quad-precision members rebuilt with the guest's flags:$replaced"
[ -z "$left" ] || echo "build-libgcc-tf: members still using x18 (refused by check-wbx.sh if a core links one):$left"
touch "$stamp"
