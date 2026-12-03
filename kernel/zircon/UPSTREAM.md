# Zircon fork - upstream provenance

| Field | Value |
|---|---|
| Origin | https://fuchsia.googlesource.com/zircon |
| Branch / commit | `milestone-1011` @ `86b09d1d34dbd44390cee58e95f795f89169ea79` (2018-10-07) |
| Imported | 2026-12-03 |
| Licence | BSD/MIT-style; see `LICENSE`, `AUTHORS`, `PATENTS` (keep them) |
| Status | **Diverged fork.** irisOS does not track upstream Zircon. |

## How to see our changes
The git history keeps an unmodified import commit:
`git log --oneline -- kernel | tail -3`, then `git diff <import-commit>..HEAD -- kernel`.

## Local changes so far
Standalone LLVM/clang build compatibility (bootloader, arm64/x86 arch, make/*.mk, host tools),
irisOS bootloader/framebuffer tweaks, debuglog/gfxconsole and platform fixes.
