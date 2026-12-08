# Box3D third-party source

- Source: https://github.com/erincatto/box3d
- Revision: `29bf523ce7bc4590aba9f17c9db791cdc5c4397e` (Fixes 02, 2026-07-02)
- License: MIT; the upstream `LICENSE` is reproduced here and under
  `notices/box3d.txt` in the released client archives.

`include/`, `src/` and `LICENSE` are the exact upstream subset needed to compile
and redistribute the library. No upstream source is patched. FTE's integration
and platform-independent build rules live outside this directory. The client
build uses single precision and no sample, test, telemetry or build downloads.
