# LibAtrac9 (vendored)

ATRAC9 decoder in C by Alex Barney, MIT license (see `LICENSE`).

- Source: https://github.com/Thealexbarney/LibAtrac9, directory `C/src/`, commit efca2e3af35562a09a9bb6deed90e45b4b824dc4.
- No local changes.
- Used by `recomp/runtime/hle_ngs.c` to decode the NGS ATRAC9 voices (CRI ADX2 streams its BGM and some
  sound effects as ATRAC9). Built into `build/full/nova` by `recomp/full.mk`.
