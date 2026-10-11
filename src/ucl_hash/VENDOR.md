# ucl_hash — vendored UserChoiceLatest hash implementation

- Upstream: https://github.com/cssxn/UserChoiceLatestHash (MIT License, (c) 2026 cssxn)
- Vendored files (unmodified): `HashCommon.h` `HashCodec.cpp` `HashTables.cpp` `UserChoiceLatestHashTables.inc`
- fcc-side wrapper: `ucl_hash_api.h` / `ucl_hash_api.cpp` (runtime context + canonical builder)
- Upstream `Cli.cpp`/`main.cpp` (standalone exe entry) NOT vendored; `LICENSE.upstream` retained.
- Verified on this machine 2026-10-11: all 9 uncontaminated system samples verify match;
  upstream README cross-machine sample also reproduces (`JOBZ2dl4dKM=`) → seeds/tables are
  global Windows constants, safe for fleet use.
