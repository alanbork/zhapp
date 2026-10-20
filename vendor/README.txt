Vendored miniz v1.14
====================

This directory contains the upstream single-file miniz v1.14 release, pinned
to commit 48605fb1bd5662effe13b789d866981225e71256.  The source is retained
unchanged in miniz.c so its upstream header, implementation, attribution, and
public-domain dedication remain together.  miniz.h is only the documented
header-only view of that same file.

The downloaded miniz.c matches the upstream Git blob
ac3d93569f4f2b5683c639aa6b55db9c64894425 (SHA-256
254342f2712562d9cd86a1c5a5d7a6875d1d9f87e56a7b39b86d847368f9bebe).

Upstream:
https://github.com/richgel999/miniz/tree/v114
https://raw.githubusercontent.com/richgel999/miniz/v114/miniz.c

The ZIP reader supports unencrypted stored (method 0) and Deflate (method 8)
entries.  It does not support encrypted entries, spanning archives, or ZIP64
archives beyond the release's own documented limitations.  zhapp uses the
generic reader API with a Windows ReadFile callback, so it does not need to
copy the whole archive into memory.

The v1.14 source was selected because it is a true single-file release and its
source history explicitly includes MSVC 2008 fixes, which keeps it compatible
with the WDK 7.1 / VC9 C/C++03 toolchain.  It is public-domain/unlicensed
upstream, rather than the MIT license used by newer miniz repository releases.
