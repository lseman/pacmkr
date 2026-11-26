# Clean-chroot validation — 2026-11-25

This is correctness evidence, not a performance comparison.

## Automated coverage

The GCC Release suite passed all 24 tests in 30.82 seconds after the chroot
implementation and custom-recipe staging correction. The Clang Debug suite
also passed all 24 tests in 50.07 seconds with ASAN leak detection and
abort-on-error enabled, plus UBSAN halt-on-error and stack traces.
`chroot` exercises command arguments,
split-package stages, dependency archive forwarding, build-only host isolation,
checkpoint resume and invalidation, external signing failures, and retention of
local `.log` and `.pkg.tar.*` inputs for custom recipes. Its devtools executable
is a fixture. `alpm_integration` exercises an independent prepared-root database,
root-relative configuration includes, and supplied-archive metadata overlays.
`optimize` checks root-relative compiler symlinks rather than host tool presence.

## Real Arch devtools integration

The existing `provider_cli` test has an optional real clean-chroot mode:

```sh
# Prepare a disposable root using the installed Arch devtools.
sudo mkarchroot /path/to/chroots/root base-devel git
# Run as an ordinary user. Devtools may request sudo for root copies.
PACMKR_TEST_CHROOT=/path/to/chroots \
PACMKR_TEST_PROGRAM="$PWD/build/pacmkr" build/test_provider_cli
```

The corrected mode passed using real makechrootpkg, arch-nspawn, makepkg and
libalpm. Validation checked the inner command's separately recorded exit status
(`0`) and its final success marker (`CLI provider selection, actual split members
and build-only roots verified`), with assertions enabled using `-UNDEBUG`.
It covers:

- Actual split-package provider members and version constraints.
- A host-installed virtual provider that must not satisfy clean-root dependencies.
- Multiple earlier dependency archives installed only into later disposable roots.
- A deliberately failed consumer followed by checkpoint resume with no AUR RPC.
- A Git source built at A, advanced upstream to B before resume, with the completed
  artifact's source receipt still recording A.
- Deferred installation with `-U` and detection of the newer upstream revision.
- Final explicit-provider installation through the isolated package database.

The prepared root used `.pkg.tar.xz`, while the outer makepkg configuration used
`.pkg.tar.zst`, exercising archive discovery independently of host package format.
An additional compiler smoke build asserted a nonzero build UID (1000), could
not see an outer-only marker, produced a real executable archive, and removed
its disposable devtools copy.

### Environment and limits

The test ran inside an outer user/mount/PID namespace assembled from 221 cached
Arch/CachyOS packages. No host packages were installed. The outer scope used
`systemd-run --user --scope -p Delegate=yes` and subordinate UID/GID mappings.
The host does not provide passwordless sudo. To run nspawn under that namespace,
a **test-only adapter** set `SYSTEMD_NSPAWN_SHARE_NS_PID=1`, removed `--as-pid2`
and `--slice=...`, and invoked the real binary with `--private-network --keep-unit`.
Production pacmkr neither ships nor uses this adapter. These results prove the
real devtools build path in that fixture; they do not verify unmodified nspawn
on a privileged host. Metadata evaluation and initial source verification still
run as the host user, as in normal makechrootpkg, so this is not a claim of a
sandbox for hostile recipes.

The first fixture used a `file://` Git source, which is deliberately excluded
from upstream tracking. It failed its receipt assertion even though the outer
namespace wrapper returned zero. The corrected fixture uses a real dumb-HTTP
Git repository on loopback and verifies inner status plus the success marker;
outer status alone is insufficient evidence. The corrected `provider_cli` also
passed standalone in Release (30.94 seconds) and ASAN/UBSAN (40.42 seconds).

Installed versions: devtools `1:1.5.3-1`, pacman `7.1.0.r9.g54d9411-6`,
systemd `262.2-1`, GCC `16.2.1+r501+g4c5507b1d4e9-1`, Clang `23.1.5-2`.

SHA256 of the validated binaries:

```text
65bfca60474cd08e9630505f0cf717482f41d825b59976083d70b62a9ac4656c  build/pacmkr
b148d1e3a8df69a4b441d448fd73009da6ff79c7c9b40e817df380cb1ba734e7  build/test_provider_cli
```
