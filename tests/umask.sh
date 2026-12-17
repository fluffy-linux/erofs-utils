#!/bin/sh
# SPDX-License-Identifier: MIT
#
# One tree built under the umasks 002, 022 and 077 must give one image:
# the special inodes (the packed inode of -Efragments, the metabox of
# -m) are written from temporary files whose mode comes from the umask.
set -e

mkfs=${MKFS:-mkfs/mkfs.erofs}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

mkdir -p "$tmp/src/d"
i=1
while [ $i -le 6 ]; do
	# Tails of different lengths, to fill the packed inode.
	seq 1 $((i * 997)) > "$tmp/src/d/f$i"
	echo "tail $i" > "$tmp/src/t$i"
	i=$((i + 1))
done

for opts in "-Eztailpacking,fragments" "-Eztailpacking,fragments -m4096"; do
	for u in 002 022 077; do
		(umask $u && "$mkfs" --quiet -T1 \
			-U 00000000-0000-0000-0000-000000000000 --all-root \
			-zzstd -C131072 $opts "$tmp/$u.img" "$tmp/src")
	done
	for u in 002 077; do
		if ! cmp -s "$tmp/022.img" "$tmp/$u.img"; then
			echo "umask $u gives another image than 022 ($opts)" >&2
			exit 1
		fi
	done
done
