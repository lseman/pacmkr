<p align="center">
  <img src="assets/pacmkr-logo.png" alt="pacmkr logo" width="180">
</p>

<h1 align="center">pacmkr</h1>

<p align="center">
  A fast, modern package manager and AUR helper for Arch Linux.
</p>

> [!WARNING]
> pacmkr is experimental. Review package transactions and PKGBUILDs before
> installing them, and do not use it as your only recovery path on a critical
> system.

## Why pacmkr?

pacmkr brings official repository and AUR workflows into one C++23 command-line
tool. Repository reads and system transactions use libalpm directly, and AUR
packages are resolved and built in dependency order.

- Pacman-style commands, including `-Syu`, `-Ss`, `-Q`, and `-Rns`
- Atomic native repository refresh and upgrade through libalpm
- Corpus-based BM25 search with exact-name priority and per-word typo tolerance
- Hybrid repo/AUR ranking: unified relevance-sorted results across both sources
- Persistent search indexes with corpus validation and reusable token postings
- Full Git diff review of every changed AUR file before it is executed
- Transitive AUR dependency resolution with topological build ordering
- Package-specific AUR Git updates, shared across split packages
- Process-isolated AUR build stages with one install transaction per stage
- Parallel package-base Git fetching, followed by serial review
- Opt-in validated archive reuse for eligible non-VCS builds
- PKGBUILD parsing, source verification, packaging, and installation
- Native PKGBUILD builds with pacmkr-controlled optimization flags
- Bash-accurate metadata evaluation, architecture arrays, split packages, and VCS `pkgver()`
- Reproducible `.BUILDINFO`/`.MTREE` archives with package-specific install and changelog files
- Disk space pre-check before builds (aborts early if insufficient)
- Network retry with bounded backoff for transient AUR requests
- Optional LTO, mold, GCC Graphite, and LLVM Polly build optimization
- Plain-text command output suitable for terminals, logs, and scripts

## Quick start

pacmkr currently targets Arch Linux and requires a C++23 compiler, CMake 3.20+,
OpenSSL, libalpm, and the standard Arch packaging tools.

```bash
git clone https://github.com/lseman/pacmkr.git
cd pacmkr

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPACMKR_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure

sudo cmake --install build
```

With [`just`](https://just.systems/), the common build workflow is:

```bash
just
just test
just install
```

Use `just install-user` to install under `~/.local` without root privileges.
Build options can be passed through to Make, for example
`just build BUILD_TYPE=Debug` or `just install PREFIX=/usr/local` for a
different prefix.

The equivalent conventional Make workflow is:

```bash
make
make test
sudo make install
```

The install includes the `pacmkr` and `pacmkr-repo` command-line tools, their
`man` pages (`man 1 pacmkr`, `man 1 pacmkr-repo`), bash/zsh/fish shell
completions and license.

### Shell completions

Completions for `pacmkr` and `pacmkr-repo` are installed automatically:

| Shell | Path |
| ----- | ---- |
| bash  | `<prefix>/share/bash-completion/completions/` |
| zsh   | `<prefix>/share/zsh/site-functions/` |
| fish  | `<prefix>/share/fish/vendor_completions.d/` |

The install directories can be overridden at configure time with
`-DPACMKR_BASHCOMPLETION_DIR=...`, `-DPACMKR_ZSHCOMPLETION_DIR=...`, and
`-DPACMKR_FISHCOMPLETION_DIR=...`. For a `--prefix ~/.local` install, make sure
that prefix is on `$fpath` (zsh) or that
`~/.local/share/bash-completion/completions` is sourced by your bash setup.

## Usage

```bash
# Refresh databases and upgrade repository + AUR packages
pacmkr          # same as pacmkr -Syu

# Search, then choose what to install from a numbered list
pacmkr terminal

# Search official repositories and the AUR without prompting
pacmkr -Ss terminal

# Pick the source explicitly
pacmkr -S extra/ripgrep
pacmkr -S aur/ripgrep-git

# Install a repository package, falling back to the AUR when needed
pacmkr -S package-name

# Fetch and build an AUR package with its dependencies
pacmkr --aur --aur-deps package-name

# Explicitly opt out only in a pre-reviewed, unattended workflow
pacmkr --aur --noreview package-name

# Build a local PKGBUILD with native CPU and linker optimizations
pacmkr --build --lto --mold

# Inspect foreign packages and remove a package cleanly
pacmkr -Qm
sudo pacmkr -Rns package-name

# Preview an upgrade without executing it
pacmkr --dry-run -Syu

# List orphan packages (foreign deps no longer required)
pacmkr --orphans
```

`pacmkr -Qm` (or `pacmkr --list-foreign`) lists every installed package
that is absent from the configured repositories. This includes AUR packages
and packages installed from custom/local PKGBUILDs. Use `-Qmq` for names only.

Run `pacmkr --help` for the complete option reference.

### Progress and build logs

Downloads show transferred bytes, speed, and estimated time remaining in a
terminal. Installation progress names the action and package; transaction hooks
and package script output are displayed as they run. Narrow terminals use a
compact progress display.

Build output streams live while a complete copy of stdout and stderr is saved
to the displayed `makepkg.log` path. Each build has its own directory under
`${XDG_CACHE_HOME:-~/.cache}/pacmkr/logs/`, including repeated builds of the same
package. Failures report the package, exit code, and full log path.

Concurrent builds display `[directory#worker-pid]` before every output line.
The parent serializes worker output, including stderr and final partial lines.
Each log directory also contains `events.jsonl`: ordered start, output and
completion records with a build ID, package base, worker PID, UID, timestamp,
and exit status. Output records contain the merged stdout/stderr chunks; the
unmodified bytes remain in `makepkg.log`. `manifest.json` records the workdir
and build identity with proper JSON escaping.

Run build and AUR commands as your normal user, including `pacmkr -Syu` and
`pacmkr --build --install`. Only repository and finished-archive transactions
request sudo. Root and setuid recipe evaluation, including metadata and
`makepkg --packagelist` queries, is refused before launching recipe code.
Native builds execute recipes on the host as your user. Optional clean-chroot
builds isolate compilation; recipe review remains necessary because devtools
also evaluates metadata and verifies sources as your host user.

Redirected output and `TERM=dumb` use plain progress messages without animated
bars. Set `NO_COLOR=1` to disable colors while keeping terminal progress.

### Reviewing AUR files

Before an AUR recipe is evaluated, pacmkr shows what changed since the commit you
last approved, or the complete files the first time. On a terminal the diff is
colored and opens in `$PACMKR_PAGER`, else `$PAGER`, else `less -R`; quit the
pager to reach the approval prompt. Set `PACMKR_PAGER=` to print it directly.

Repository content cannot style or hide itself in the review: control characters,
invalid UTF-8 and invisible or text-reordering characters are spelled out (for
example `^[` or `<U+202E>`), and Git attributes cannot suppress a file's diff.

### Search behavior

**Relevance and typo tolerance**: search uses field-weighted BM25 with corpus
term frequencies and field-length normalization. Full exact package names rank
first. Each query word must match a name or description, including across fields.
Prefixes and infixes are supported, and bounded Levenshtein matching handles
typos such as `"termnal emulatr"`. Words shorter than four characters require
literal matches to avoid noisy typo suggestions.

**Unified ranking**: `-Ss` no longer shows repository results first and AUR
results second. Instead, repo and AUR packages are scored together and sorted
by relevance, with repository packages breaking ties when scores are equal.
AUR description searches discover remote name/description candidates before
local ranking, including packages whose names do not match the query. A search
uses a specific query word so nonadjacent words can match. Successful searches
are cached for three hours; at most three words are tried when upstream rejects
a broad query. Network errors warn and retain cached results. Missing result
metadata is fetched in batches. Uncached description typos, one-character
queries and upstream result limits can still restrict remote discovery.
`PACMKR_AUR_ORIGIN` overrides the AUR RPC, index and recipe Git origin for a
compatible mirror (development-source checks still use the official AUR).

Search reads a lightweight repository corpus without calculating reverse
dependencies for every package. Persistent BM25 indexes use a portable binary
format with corpus fingerprints, bounds validation and corruption checksums;
older text indexes are rebuilt automatically.

**JSON output**: use `--json` for machine-readable search results:

```bash
pacmkr -Ss --json terminal | jq '.results[] | select(.source == "aur")'
```

Run the offline scorer benchmark on 30,003 synthetic packages with:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPACMKR_BUILD_TESTS=ON
cmake --build build --target benchmark_search
./build/benchmark_search
```

Measure full CLI startup and search against isolated synthetic repository/AUR
databases with the standard-library-only Python benchmark:

```bash
python3 tests/benchmark_cli.py build/pacmkr --packages 10000 --repeats 15
# Compare with a previously saved Release binary:
python3 tests/benchmark_cli.py build/pacmkr --baseline /path/to/old/pacmkr
```

The benchmark uses temporary databases and a loopback mock AUR server. It
reports the first search without an index, warm persisted-cache latency, and
discovery latency with a configurable simulated network delay. Every sample
starts a new process; the benchmark does not flush OS caches or modify the
host package database. Warm samples must make zero network requests.

For real Arch/AUR metadata replay against yay and paru, including per-command
peak RSS and AUR request counts, see the
[comparison and reproduction steps](doc/benchmarks/real-corpus-2026-11-25.md).
It records a 9.28× improvement in fresh upgrade-candidate preparation from
avoiding full package-info conversion. The
[search follow-up](doc/benchmarks/search-optimization-2026-11-25.md) separates
the compact AUR name catalog from hydrated metadata, reuses persisted indexes,
and overlaps repository/AUR work while keeping libalpm on its owning thread.
On frozen inputs, Firefox search improved 3.21× fresh and 2.46× cached, with
roughly half the previous peak memory. Fuzzy and offline name search remain
available; existing caches migrate once. The report includes comparisons with
yay/paru, cache freshness differences and remaining memory costs.

### Cache maintenance

**AUR source cleanup**: `pacmkr --cleanup` removes AUR source directories and
build logs older than N days (default 30). Use `--cleanup-age 7` to keep only
the last week.

```bash
pacmkr --cleanup
pacmkr --cleanup --cleanup-age 7  # Keep only 7 days
```

### Build resilience

**Archive reuse**: add `--reuse` to an AUR or local build to reuse existing
archives after validation:

```bash
pacmkr -S --reuse package-name
pacmkr --aur --aur-deps --reuse --build-jobs 2 --fetch-jobs 8 package-name
pacmkr --build --reuse
pacmkr --build --reuse --rebuild  # Bypass a cache hit
```

Reuse is opt-in. The cache fingerprints recipe files and local inputs, parsed
source checksums, installed package names/versions/architectures, build flags,
configuration, tools, CPU features and environment. It validates the exact
`makepkg --packagelist` outputs, archive hashes and adjacent signature hashes
before skipping a build. Manifests live under the XDG cache's
`pacmkr/artifacts/`; the archives remain in their original output directories.
An eligible cache miss rebuilds with `makepkg -C -f` so old objects and
archives cannot satisfy a changed fingerprint. `--force`, `--rebuild` and
`--cleanbuild` bypass hits. Failed rebuilds invalidate the old manifest.

VCS sources, `pkgver()` recipes, weak or skipped remote checksums, source-only
operations, signing requests, integrity bypasses, and unsupported input/tool
contexts do not reuse archives. Remote sources require SHA256, SHA512 or BLAKE2
checksums. Known external/symlinked recipe inputs and recipes outside the build
working directory decline reuse; large input trees also build normally.
Recipe fingerprints exclude generated `src/`, `pkg/`, archive and log files.
Recipes whose behavior depends on other external files or untracked services
must be built without `--reuse`; this is not a hermetic-build guarantee.

**Shared AUR scheduling**: `-S`, upgrades and `--aur --aur-deps` use the same
dependency-stage scheduler. Split packages share a build unit and all members'
external dependencies are respected. Explicit AUR builds install dependency
stages but leave the requested target uninstalled unless `--install` is set.
`--build-jobs N` and `--fetch-jobs N` set maximum build/fetch workers (default
4, range 1–64). Compiler jobs still share the CPU budget; Git fetches are
limited independently. Every package base is fetched once per command, and all
fetches and reviews finish before recipe evaluation or installation begins.

**Provider choices**: dependency plans check package versions and versioned
`provides` against all reachable requirements using libalpm version ordering.
An unversioned provision cannot satisfy a versioned dependency by borrowing the
provider package's own version. Late constraints are propagated before choosing
among alternatives, and abandoned provider dependency branches are discarded.
Already requested providers take precedence over adding another package.

When several valid providers remain, terminal sessions offer a selection.
Noninteractive runs, `--noconfirm` and dry runs require an explicit choice:

```bash
pacmkr -S --provider virtual=actual-member package-name
pacmkr --aur --aur-deps --provider virtual=actual-member virtual
```

`--provider DEPENDENCY=PACKAGE` is repeatable. A bare dependency name selects
one package for all its constraints. Expression-specific choices override that
default, for example `--provider 'virtual<3=legacy' --provider 'virtual>=3=current'`.
The resolver prefers a common provider, but permits differently named packages
providing different versions when they can coexist.
The package must satisfy the selected constraints; choosing by package base or
selecting an incompatible version fails before recipes execute. Plans use
actual split-package members, then group their bases before cycle detection
and scheduling. Conflicting selected AUR packages are rejected before builds.

Build workers and their subprocesses run in dedicated process groups. SIGINT
or SIGTERM stops queued work and terminates the active build trees; stubborn
processes are killed after at most one second. Single local builds support
interactive prompts and return the foreground terminal after cancellation.
Completed build logs remain available.

**Clean-chroot builds**: prepare an Arch devtools root, then select it for a
complete local or AUR build:

```bash
sudo mkarchroot /var/lib/pacmkr-chroot/root base-devel
pacmkr --build --dir ./recipe --chroot /var/lib/pacmkr-chroot
pacmkr --aur --aur-deps --chroot /var/lib/pacmkr-chroot package-name
```

Each worker uses a fresh devtools copy. Dependency resolution reads the prepared
root's installed and enabled repository databases, so host-only packages cannot
satisfy build dependencies. Earlier dependency stages are passed to later copies
as archives, without installing build-only dependencies on the host. Repeat
`--chroot-package FILE` to supply additional dependency archives. Local builds
install only with `--install`; AUR installation commands install the requested
finished packages after all stages succeed. Output format follows the root's
makepkg configuration; published archives retain source receipts. Explicit
`--sign` signs published archives as your host user. Chroot builds support
checkpoints, which also validate the prepared root and supplied archives.

**Resume a build plan**: start with `--checkpoint FILE`, then use `--resume FILE`
alone to continue with the saved graph, build options, build-only targets and
package database. For example:

```bash
pacmkr --aur --aur-deps --checkpoint ~/pacmkr-plan.json package-name
pacmkr --resume ~/pacmkr-plan.json
# Local recipes, including a custom -p script, support the same options:
pacmkr --build --dir ./recipe --checkpoint ~/local-plan.json
```

Each finished worker is checkpointed before its stage is installed. Resume
validates recipe and local inputs, known configuration files, environment,
tool executables, installed package versions/architectures, and archive,
signature and source-receipt hashes. Verified workers and installed stages are
skipped; unfinished workers restart with clean sources and fresh archives.
Completed VCS builds retain their verified output bytes and any source receipts
rather than checking out newer upstream revisions during resume. An interrupted archive
installation is replayed only when database changes can be explained by its
recorded package versions. Unrelated database changes, changed inputs or corrupt
archives abort recovery. An interrupted repository-dependency transaction that
changed the database requires inspection and a new plan.

Checkpoints use private files, exclusive locks, checksums and atomic durable
writes. Existing checkpoints are never overwritten by `--checkpoint`; use
`--resume` or choose a new path. These checks cover recorded local inputs and
known build context, rather than making arbitrary recipe reads outside those
inputs hermetic. Changing pacmkr itself also requires a new checkpoint.

**Development revisions**: `--devel` compares upstream with the commits captured
from makepkg's actual source worktrees. A private libmakepkg extension observes
the active architecture sources after preparation and before compilation, and
again at packaging. Matching observations are attached to each split-package
archive in a `.pacmkr-sources.json` sidecar bound to its SHA256 digest. Only a
successful installation advances the invoking user's tracking state; this also
works when a build-only archive is installed later with `pacmkr -U`.

An upstream commit arriving during the build remains an update rather than
being mistaken for the installed revision. Failed installs leave state intact.
An installed archive without a verifiable receipt clears prior tracking for
that package. Unknown revisions are due for rebuilding rather than silently
baselined to the current remote head. Legacy observation-only state is treated
as unknown until a successful build establishes verified provenance. Known
source URLs are persisted, so subsequent checks need not refetch `.SRCINFO`.

Upstream checks share metadata downloads across split packages and query each
Git URL/ref once, with at most eight active Git processes. Each check has a
20-second deadline, followed by at most one second before forced termination.
During Git checks, Ctrl-C or SIGTERM stops queued work and terminates active
process groups, including descendants, before returning the interruption status.
Failed, timed-out and interrupted checks never advance installed revision state.

**Disk space pre-check**: before building, pacmkr verifies that the
build directory and package destination have at least 2 GB free. Use a custom
threshold by setting `min_space` in your config file.

**Network retry with backoff**: transient AUR request failures are retried with
bounded exponential backoff. PKGBUILD functions are not retried because build
scripts are not guaranteed to be safe to execute more than once. Build logs are
saved under `~/.cache/pacmkr/logs/`.

A shared RPC client batches metadata requests by package count and encoded URL
bytes, using up to four independent HTTP connections. Permanent HTTP errors,
API errors and malformed responses are not retried. Dependency planning aborts
if any metadata batch fails. Search and update checks retain cached results
for failed batches without marking those packages freshly checked; successful
checks and negative answers are persisted together.
Without an explicit refresh, update checks request only stale, unknown or
incomplete entries. Recent complete answers and confirmed absences are reused
without renewing their timestamps. Explicit refresh still checks every foreign
package.
RPC retries cover connection/read/write/TLS-handshake failures and HTTP 408,
429, 500, 502, 503 and 504. Explicit certificate-verification and decoding errors
fail without repeating the request.

Catalog and `.SRCINFO` downloads use a 16 MiB response-body cap and a total
deadline in addition to idle socket limits: 70 seconds for the catalog and
20 seconds for recipe metadata. System DNS resolution can outlast the client's
socket limits. The decompressed name catalog is independently
limited to 16 MiB across all compressed members. Incomplete or empty catalogs
are rejected before replacing existing cached metadata. Catalog parsing limits
names to 4096 bytes and inventory entries to one million before indexing.

**Reproducible native archives**: pacmkr honors `SOURCE_DATE_EPOCH`, sorts
archive entries byte-for-byte, normalizes mtimes, records the build environment
in `.BUILDINFO`, and generates the standard compressed `.MTREE` index.

**Build time tracking**: each build reports total elapsed time at completion,
along with the number of retries if any. This helps identify slow builds and
tune optimization flags.

**Dry-run upgrade preview**: `--dry-run` shows exactly what a `-Syu` would change
— repository upgrades, AUR out-of-date packages, dependency resolution plan, and
any conflicts — without executing any transaction or build.

### Local repositories

```bash
pacmkr-repo create myrepo ~/.local/share/pacmkr/myrepo
pacmkr-repo add myrepo ./package-1.0-1-x86_64.pkg.tar.zst
pacmkr-repo remove myrepo package
pacmkr-repo list
pacmkr-repo delete myrepo
```

`create` registers the directory; the database is generated when the first
package is added. `add` copies package archives (and adjacent signatures) into
the repository before indexing them. `delete` unregisters the repository but
deliberately preserves its database and package files. Add the generated
database to `pacman.conf` separately when you want it available system-wide
system-wide.

### Build optimization

Optimization flags are applied to packages built by pacmkr, not to prebuilt
repository packages.

```bash
pacmkr --aur --aur-deps --lto --mold package-name
pacmkr --aur --aur-deps --cc=clang --polly --lto package-name
pacmkr --aur --aur-deps --cc=gcc --graphite --lto package-name
```

## Configuration

Search defaults to combined relevance ranking. Use `--sortby votes`,
`--sortby popular` or `--sortby updated` to order by an AUR metric, or
`--sortby relevance` to select the default explicitly. Exact package names
remain first. Explicit metric sorts inspect all available matches before applying
`--limit`, so they may fetch more metadata. Updated means recipe modification
time, rather than the out-of-date flag; repository packages have zero for these
AUR-only metrics.

Create `~/.config/pacmkr/config` to define persistent defaults. See
[`config.example`](config.example) for the available settings.

```ini
aur_dir = ~/.cache/pacmkr/aur
sync_deps = true
install = false
search_limit = 15

lto = true
mold = true
graphite = false
polly = false
```

## How it works

```text
CLI
    │
    ├── read operations ──► libalpm ──► repository + local databases
    ├── write operations ─► libalpm ──► privileged system transaction
    └── AUR operations ───► resolver ─► PKGBUILD ─► package ─► libalpm
```

`pacmkr -Syu` refreshes the repository databases, resolves and reviews the AUR
plan against them, then upgrades the repository packages while the parent
continues as the user. `-y` also asks the AUR again instead of trusting cached
answers. Packages change only after every AUR file has been reviewed.

A problem with the AUR never holds back the system. If a dependency cannot be
resolved, a fetch fails or a review is declined, all AUR updates are skipped,
the repository upgrade still runs after its usual confirmation, and pacmkr exits
with a nonzero status. If you interrupt the command or decline the repository
upgrade after a refresh, run `pacmkr -Syu` again before installing anything
else: installing against newer databases would be a partial upgrade.

AUR recipes are cloned into `${XDG_CACHE_HOME:-~/.cache}/pacmkr/aur` unless
`--aur-dir` or `aur_dir` names another directory.

## Project layout

```text
include/pacmkr/app/      CLI and terminal output interfaces
include/pacmkr/backend/  Package-manager and AUR interfaces
include/pacmkr/build/    PKGBUILD and package-construction interfaces
include/pacmkr/core/     Configuration and shared domain interfaces
src/app/         Entry point, argument parsing, and application orchestration
src/backend/     libalpm transactions, repositories, and AUR integration
src/build/       PKGBUILD parsing and package build pipeline
src/core/        Configuration, package models, shared infrastructure
tests/           C++ unit and regression tests
completions/     bash, zsh, and fish shell completions
doc/             man pages (pacmkr.1, pacmkr-repo.1)
```

## Development

```bash
cmake -S . -B build -DPACMKR_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Contributions and bug reports are welcome. When reporting package-management
failures, include the pacmkr command, relevant terminal output, and whether the
same operation succeeds with pacman.

## Security

AUR packages are user-produced build recipes. pacmkr avoids evaluating a
PKGBUILD merely to read its metadata, but building a package necessarily runs
its build functions. Inspect unfamiliar PKGBUILDs and their sources before
continuing.

## License

pacmkr is available under the [MIT License](LICENSE).
