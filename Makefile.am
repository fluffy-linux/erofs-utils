# SPDX-License-Identifier: MIT

ACLOCAL_AMFLAGS = -I m4

SUBDIRS = man lib mkfs dump fsck
if ENABLE_FUSE
SUBDIRS += fuse
endif
SUBDIRS += mount contrib

TESTS = tests/umask.sh tests/memo.sh
EXTRA_DIST = $(TESTS)
