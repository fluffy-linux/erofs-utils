#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Copies of one file compressed with zstd: the fixed-output search's
# answers for the second and later copies come from its memo.  The image
# must hold every copy as it was, and must be the image one copy at a
# time gives (each file built into an image of its own, the memo cold,
# compresses alike).
set -e

mkfs=${MKFS:-mkfs/mkfs.erofs}
fsck=${FSCK:-fsck/fsck.erofs}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

mkdir -p "$tmp/src" "$tmp/one"
# Text of some entropy, the same every time (a linear congruential
# generator's words): about 1 MiB, several pclusters' worth.
awk 'BEGIN { x = 1; for (i = 0; i < 120000; i++) {
	x = (x * 1103515245 + 12345) % 2147483648
	printf "%d %x\n", i, x } }' > "$tmp/one/f"
for i in 1 2 3 4; do
	cp "$tmp/one/f" "$tmp/src/f$i"
done
# And one that starts as they do (the memo's key, its first 64 KiB) and
# goes on otherwise: its answers must be its own.
{ head -c 65536 "$tmp/one/f"; tail -n 60000 "$tmp/one/f" | sort; } > "$tmp/g"
cp "$tmp/g" "$tmp/src/g"
# And a short one the search reads whole, then a longer one starting as
# it does: the short one's answer is no answer for the longer.
head -c 300000 "$tmp/one/f" > "$tmp/src/h"
{ head -c 300000 "$tmp/one/f"; head -c 1000 "$tmp/g"; } > "$tmp/src/i"

# (One worker: the files in order, each copy after the first's answers.)
"$mkfs" --quiet -T1 -U 00000000-0000-0000-0000-000000000000 --all-root \
	-zzstd -C131072 --workers=1 "$tmp/four.img" "$tmp/src"
"$fsck" -d0 --extract="$tmp/out" "$tmp/four.img"
for i in 1 2 3 4; do
	if ! cmp -s "$tmp/one/f" "$tmp/out/f$i"; then
		echo "copy $i extracted differs" >&2
		exit 1
	fi
done
if ! cmp -s "$tmp/src/h" "$tmp/out/h" || ! cmp -s "$tmp/src/i" "$tmp/out/i"; then
	echo "the short file, or the longer one, extracted differs" >&2
	exit 1
fi
if ! cmp -s "$tmp/g" "$tmp/out/g"; then
	echo "the file sharing the copies' start extracted differs" >&2
	exit 1
fi

# The copies take no more than four times one copy's image (each
# compressed as the first was).
"$mkfs" --quiet -T1 -U 00000000-0000-0000-0000-000000000000 --all-root \
	-zzstd -C131072 "$tmp/one.img" "$tmp/one"
one=$(wc -c < "$tmp/one.img")
four=$(wc -c < "$tmp/four.img")
g=$(cat "$tmp/g" "$tmp/src/h" "$tmp/src/i" | wc -c)
if [ $((four - 4096)) -gt $((4 * one + g)) ]; then
	echo "four copies and the rest take $four bytes, one copy $one" >&2
	exit 1
fi
