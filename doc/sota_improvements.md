# pacmkr improvement status

Updated 2026-11-25. This replaces the earlier feature-gap draft; that draft
incorrectly described the current build path as a native makepkg replacement.
The production build path delegates to makepkg.

## Implemented

| Area | Behavior |
| --- | --- |
| Targeted AUR fetching | Clone only the requested package base's default branch. Refresh an existing checkout once per command and share it between split-package requests. Preserve local files when fast-forwarding fails. No global AUR mirror fetch. |
| AUR RPC transport | Shared info client for dependency resolution, update checks, stale refresh and search hydration. Deduplicate names, bound encoded paths to 7,000 bytes and batches to 150 names, run at most four independent connections, and merge results deterministically after workers join. Retry only transient transport/HTTP failures, with bounded backoff. |
| Complete dependency plans | Any failed metadata batch aborts dependency resolution, including partial multi-batch failures. Only successful absent-name answers trigger provider discovery. Failed refresh batches retain their old timestamps and metadata; successful negative answers remove stale positive entries. Persist successful metadata/check times in one save. |
| Search startup | Enumerate only name, version, description and repository for ranking. Keep the complete AUR name catalog outside hydrated JSON metadata, validate its content-addressed generation and reuse persisted indexes without reconstructing the full corpus. Overlap one owned AUR task with caller-thread libalpm work. Index construction merges borrowed token views instead of allocating per-document hash tables. Legacy caches migrate, and offline names/negative answers remain correct. |
| Build isolation | Independent jobs run in separate processes with their own working directory and environment. MAKEFLAGS jobs share the host CPU budget across active package builds, honoring a lower explicit job limit. Individual build scripts may override that budget. |
| Installation scheduling | Review all AUR checkouts before mutation. Sync repository dependencies in the parent, build a dependency-independent stage, then install its exact outputs in one transaction before the next stage. Failed stages install none of their outputs. |
| Artifact discovery | Use makepkg --packagelist, including split packages, custom destinations, spaces in paths, and alternative archive compression. No directory-wide archive guessing. |
| Archive reuse | Opt-in `--reuse` hashes recipe/local inputs, parsed checksums, installed-package versions, settings, tools, configuration, environment and CPU features. Validate exact archive lists, archive hashes and adjacent signatures. Eligible misses use clean forced builds; failed rebuilds invalidate manifests. Decline VCS/dynamic-version recipes, unpinned remote sources and unsupported contexts. |
| Parallel Git preparation | Fetch unique package bases in isolated workers, including on single-core hosts; deduplicate split packages. Wait for all fetches before serial review and recipe evaluation. Preserve local changes on fast-forward errors. `--fetch-jobs` controls the limit. |
| Unified AUR scheduler | Installs, upgrades and explicit `--aur --aur-deps` use the same grouped stage runner. Explicit build-only targets are not installed; dependency stages are. `--build-jobs` controls package concurrency within the CPU budget. |
| Verified development revisions | Capture actual makepkg worktree commits at build/packaging boundaries through a private libmakepkg extension. Bind sidecars to exact archive hashes and commit tracking only after successful installation, including later local `-U` installs. Reject changed source observations; unverified replacements invalidate prior tracking. First observations and legacy state do not count as installed builds. |
| Search index | Reusable inverted postings with field-weighted BM25, exact-name priority, multi-word matching, and bounded typo matching. Versioned disk indexes are validated against a fingerprint of the source corpus and replaced atomically. |
| Search discovery | Query a specific token against the remote name/description API before ranking. Merge metadata into the local corpus, cache successful searches for three hours, and retain offline results on errors. Try at most three tokens on rejected/failed requests, with five-second request limits. |
| Build privileges | Keep AUR orchestration unprivileged. Elevate only native repository and archive transactions. Refuse root/setuid PKGBUILD evaluation, pkgver execution, builds, and package-list queries. |
| Output | Stream build stdout/stderr to the terminal and a unique per-build log. Display transaction actions, hooks, and download progress. Keep redirected progress output plain. |
| Concurrent logs | Parent-owned output multiplexing tags bounded lines with directory and worker PID. Per-build JSONL events record identity, ordered output chunks and completion status; raw logs preserve merged stdout/stderr bytes. |
| Language | Require ISO C++23 with extensions disabled. Use immutable index ownership, spans, ranges, move-only descriptor ownership, and expected process results. |

All AUR dependency workflows use stage batching. Ordinary local builds use the
same archive validation and exact-artifact installation path. Reuse remains
opt-in because recipe code may consume external inputs that are not captured
by a filesystem/environment fingerprint.

## Full CLI measurements (2026-11-25)

The new end-to-end benchmark exposed full package-info conversion in search:
`pkg_from_alpm()` computes reverse dependencies by scanning a repository, and
search called it for every package in that repository. The lightweight search
view eliminates these repeated scans. Full info queries retain their metadata.

Fixture: 10,000 repository packages and 10,000 cached AUR packages with varied
synthetic descriptions. GCC 16.2.1, C++23, Release (`-O3 -DNDEBUG`), one query
process at a time, seven measured repetitions after an untimed warm-up. Every
sample starts a new process and includes libalpm initialization, cache parsing,
repository enumeration, index loading, ranking and JSON output. Warm samples
make zero network requests. No CPU affinity or OS cache flushing was used.
The final run took place after compilation and sanitizer jobs completed.

Baseline is the saved `/tmp/pacmkr-before-index` binary from this session,
before the lightweight repository view and binary-index changes. Both binaries
include the AUR transport changes, so this comparison measures search changes,
not the network-concurrency improvement. Raw results, ranges, binary hashes and
platform details: [benchmark JSON](benchmarks/cli-2026-11-25.json).

| Query | Baseline warm median ms | Updated warm median ms | Updated range ms |
| --- | ---: | ---: | ---: |
| terminal | 1287.90 | 91.45 | 86.09–96.90 |
| termnal | 1521.28 | 89.22 | 81.68–97.44 |
| terminal emulator | 1247.55 | 91.85 | 85.11–95.42 |
| image viewer | 1360.05 | 88.65 | 83.00–98.99 |

Updated first searches without persisted indexes took 112.55–117.44 ms; these
are not cold OS-cache measurements. Discovery samples took 137.23–150.22 ms
with one mock HTTP request, 25 ms of simulated network delay and 33–163 JSON
response bytes. Those are single discovery/first-index samples per query.
This is a synthetic workload comparison against pacmkr's own baseline, not a
performance claim against yay or paru.

On the separate 30,003-document scorer fixture, one binary-index load took
27.29 ms versus the pre-change text loader's 61.02 ms measured this session.
Binary serialization trades space for parse speed: 5,438,447 bytes versus
4,375,056 bytes for text on that fixture. These individual load measurements
are illustrative; the repeated full CLI measurements above are the primary
performance evidence. Version-1 text indexes are rebuilt automatically.

Reproduce (save the old binary before rebuilding):

```sh
python3 tests/benchmark_cli.py build/pacmkr \
  --baseline /path/to/old/pacmkr --packages 10000 --repeats 7
```

## Historical scorer measurements (2026-11-24)

Fixture: 30,003 synthetic packages; 30,000 share a description, plus three
relevant packages. GCC 16.2.1, C++23, CMake Release (-O3 -DNDEBUG), single
query thread. The original scorer rebuilt its corpus on every query.

| Query | Original mean CPU ms (3 repetitions) | Indexed warm median wall ms (15 repetitions) | Indexed range ms |
| --- | ---: | ---: | ---: |
| terminal | 67.10 | 0.249 | 0.243–0.257 |
| termnal | 53.37 | 0.258 | 0.250–0.263 |
| terminal emulator | 42.91 | 0.450 | 0.431–0.471 |
| image viewer | 38.71 | 1.650 | 1.606–1.753 |

Index construction: 42.82 ms. Disk load: 43.41 ms. Serialized size: 4,375,056
bytes. Warm queries follow three warm-up queries. These measurements isolate
ranking: they exclude CLI startup, JSON cache parsing, package enumeration,
network requests, and AUR metadata hydration. The repeated descriptions favor
inverted-index reuse; a diverse real corpus may have different results. The
original and indexed warm numbers cover different work and are not an
end-to-end speedup claim. No speed comparison against paru or yay has been run.

Reproduce current measurements with:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPACMKR_BUILD_TESTS=ON
cmake --build build --target benchmark_search
build/benchmark_search
```

A seeded comparison against the previous scorer matched result order and
scores (within 1e-12) for 660 exact, typo, and multi-word queries over 20
randomized corpora. Permanent regression tests cover corpus weighting, ties,
duplicate names, cache round trips, stale fingerprints, malformed cache files,
and cache invalidation after package metadata changes.

## Validation

Verified on 2026-11-25:

- GCC Release with strict warnings: all 21 tests passed after development-source capture.
- Clang Debug with strict warnings, ASan, UBSan and leak detection: all 20
  tests passed after archive reuse, Git prefetching and scheduler unification.
- Development-source follow-up: changed paths (`devel`, `devel_build`,
  `build_pipeline`, `cli_integration`) passed under ASan/UBSan with leak detection.
- Root refusal passed via `unshare --user --map-root-user -- build/test_build_pipeline`.
- Bash and zsh completion syntax checks passed.
- Full CLI benchmark verifies repository and AUR retrieval, cache/discovery
  ranking consistency and no network access during warm samples.
- `git diff --check` passed.

New transport tests exercise overlapping requests, request deduplication,
encoded-byte splitting, transient and permanent failures, rate limits,
malformed metadata and deterministic merging. Resolver regressions execute
the production resolver/transport/cache with only the package database
stubbed: root and transitive failures, partial multi-batch failure, successful
negative answers, stale-refresh timestamps and mixed update-check fallback.
Binary-index tests cover round trips, old formats, stale fingerprints,
truncation, corruption, trailing bytes and invalid counts with valid checksums.
CLI integration covers flags between `-Ss` and its query and multiple words.

Follow-up pipeline regressions count actual fake-tool build invocations:
unchanged eligible archives skip makepkg builds; recipe files, dependency
versions, CFLAGS, configuration and tool-content changes rebuild. Missing or
corrupted outputs, signature changes, malformed manifests, explicit rebuilds
and failed rebuilds also force new work. VCS and unpinned remote source
eligibility is rejected. Downloaded source archives do not perturb the key
when their recipe checksums remain pinned. Real libalpm integration verifies
that installation changes the dependency snapshot.

A two-clone barrier test requires both Git commands to be in flight before
either can finish, avoiding timing-based concurrency assertions. Additional
checks cover split-base deduplication, once-per-command refresh, failed-fetch
cleanup and local-change preservation. Shared build-plan tests verify every
split member's dependency edges, dependency installation before consumers,
build-only roots, and opt-in installation of those roots. Compiler budgets and
the policy that a failed stage installs none of its outputs remain covered.

Verified on 2026-11-24, including search discovery, build privilege policy and
concurrent output attribution:

- GCC Release with strict warnings: all 18 tests passed.
- Clang Debug with strict warnings, AddressSanitizer, UndefinedBehaviorSanitizer,
  and leak detection: all 18 tests passed.
- `git diff --check` passed.

Search tests use a loopback HTTP server, covering names-only caches,
nonadjacent description words, persisted query reuse, malformed responses and
offline fallback. Scheduler tests cover concurrent stdout/stderr, split lines,
20,000-byte lines and final partial lines. Pipeline tests reconstruct raw
output from JSONL records and parse manifests with quoted directory names.
The root-refusal branch also passed in a user namespace via
`unshare --user --map-root-user -- build/test_build_pipeline`; CI runs that
branch as container root before running the full suite as an ordinary user.

The transaction callback copies concrete event payloads instead of dereferencing
a potentially under-aligned libalpm event union. Architecture discovery frees
both the returned strings and their list nodes. Integration fixtures configure
their own hook directories so transactions do not execute host hooks.
Split-package scheduling collapses shared build directories before computing
stages, preserving every member's external dependencies.

Reproduce the sanitizer check with:

```sh
cmake -S . -B build-validation -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER=clang++ -DPACMKR_BUILD_TESTS=ON \
  -DPACMKR_STRICT_WARNINGS=ON -DPACMKR_ENABLE_SANITIZERS=ON
cmake --build build-validation --parallel 6
ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 \
  UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  ctest --test-dir build-validation --output-on-failure
```

## Goal implementation and validation

All five implementation areas now have evidence in the working tree:

| Requirement | Implementation and evidence |
|---|---|
| Built development revisions | `provenance.cpp` captures active Git worktrees before build and at packaging; digest-bound receipts advance installed state only after successful installation. `devel_build` tests upstream A → B during compilation, failed/deferred installs, split packages and changed worktrees. |
| Versioned providers and explicit choices | `resolver.cpp` validates each expression, separates split members and package bases, and handles ambiguous choices through `--provider` or an interactive selection. `resolver` compares 164 cases with native libalpm; `provider_cli` exercises real builds. |
| Cancellation and validated resume | `scheduler.cpp` manages process groups, signal escalation and terminal ownership. `checkpoint.cpp` validates saved inputs, tools, database and artifact bytes before reuse. `scheduler`, `checkpoint`, `aur_git` and `cli_integration` cover cancellation, descendants, partial stages and recovery failures. |
| Clean chroots | `chroot.cpp` invokes Arch devtools with clean copies and earlier-stage archives; an independent root ALPM view prevents host-only satisfiers. `chroot` covers staging, signing and resume. The corrected HTTP-source real-devtools fixture passes `provider_cli` in chroot mode, verified through inner exit status and its success marker, with documented namespace adaptations. |
| Real metadata and equivalent workloads | `benchmark_real_corpus.py` and its C measurement launcher record latency, peak RSS and AUR requests against 15,776 repository and 126,659 AUR packages. Baseline/final reports contain 240 verified samples, identical Firefox result sets and identical 40-package upgrade candidate sets. |

The [real-corpus comparison](benchmarks/real-corpus-2026-11-25.md) records the
remaining search latency/memory cost as well as a 9.28× fresh upgrade-preparation
speedup from avoiding full package-info conversion. The
[search follow-up](benchmarks/search-optimization-2026-11-25.md) fixes the main
startup cost: identical-result Firefox search improves 3.21× fresh and 2.46×
cached on frozen inputs, with roughly half the previous peak RSS. All returned
package sets are preserved. Clean-chroot support is
implemented through Arch devtools; see the
[validation evidence and namespace limits](benchmarks/chroot-validation-2026-11-25.md).
Development
revision tracking is implemented; the real-makepkg regression advances a Git
daemon's upstream from A to B during compilation, proves installed receipts
still record A, verifies failed and deferred installations, handles custom build
directories and split packages, and preserves provenance through source cleanup.
Changing a worktree between build and packaging invalidates prior verification.

Provider plans now validate every dependency expression against the actual
package version or an explicitly versioned provision. Provider search returns
actual package names, then fetches full metadata before selection. Reachable
constraints propagate before prompting; abandoned dependency branches disappear.
The resolver prefers a common provider but permits differently named compatible
providers for disjoint version requirements. Bare-name and expression-specific
choices are available through repeatable `--provider DEPENDENCY=PACKAGE` options.
An explicit choice also enables dependency resolution for `--aur` builds.
Split members are matched individually and grouped by package base only for
scheduling. Noninteractive ambiguous choices and conflicting selections fail
before recipe execution.

The provider regression suite compares 164 expressions against native libalpm
package matching, including epoch/pkgrel ordering and unversioned provisions.
The loopback CLI fixture uses real Git repositories and makepkg, installs into
an isolated package database, verifies split-package dependency cycles, explicit
virtual roots and overrides of an installed literal name, and confirms that
unselected bases are never fetched.

Cancellation now reaches process groups in the shared build/fetch scheduler.
SIGINT/SIGTERM stop queued jobs, forward the signal, and escalate after at most
one second; remaining descendants are killed when the worker exits. All worker
leaders are reaped, including exception paths. Single local builds now use the
same worker boundary, with dependency synchronization and installation retained
in the parent. A single interactive worker receives the foreground terminal;
the caller regains it afterward. Stopped background jobs fail instead of hanging.
Scheduler tests cover signal-resistant grandchildren and queued-job suppression,
while pseudo-terminal tests exercise prompt input, Ctrl-C and terminal recovery.
CLI integration tests interrupt a build tool with a long-running child, check
exit codes 130/143, and prove both descendants are gone. Single-package Git
fetches use the same scheduler and put partial clones in parent-owned staging
directories so cancellation cannot leave them behind.

Recoverable plans are opt-in with `--checkpoint FILE`; `--resume FILE` alone
restores the original graph, effective options, build-only targets and package
database before any remote lookup. Private, exclusively locked, checksummed
JSON files are replaced atomically with file and directory fsyncs. Each worker
completion is recorded before stage installation, preserving successful siblings
of a failed or cancelled worker. The recorded archive list is used directly on
resume and must still match its archive/signature/source-receipt hashes.
Recipe/local-input fingerprints, known configuration and tool executables,
environment, machine and installed name/version/architecture snapshots must
match. Unfinished units rebuild with clean sources and forced fresh archives;
resumed workers retain their original stage's compiler job allocation. Standard
makepkg log rotations and pkgver()/pkgrel updates are treated as generated
state. A checkpointed custom build script must be inside its working directory.
Unknown inputs or resource limits fail closed (4096 inputs/128 MiB total,
64 MiB per dynamically normalized recipe and 16 MiB checkpoint).

Successful native transactions advance the expected installed snapshot. An
interrupted archive transaction can be replayed when installed changes match
its recorded archives; unrelated changes or an unverified dependency-sync
transaction require inspection and a new plan. Recorded inputs are not a
certificate for arbitrary external reads by a recipe. Replacing pacmkr or
changing the recorded build context also requires a new plan.

The checkpoint suite verifies partial parallel-stage cancellation, installed
stage skipping, exact output validation, configuration/environment/tool changes,
missing and tampered artifacts, signatures and receipts, private files, exclusive
locking, corrupt state, interrupted-install replay and dynamic VCS versions.
The real-makepkg CLI fixture fails after its dependency stage is installed,
then resumes without any AUR RPC queries. Local CLI tests resume a cancelled
build-only plan using a custom script and its original isolated package database.

Validation on 2026-11-25: all 24 tests passed with GCC Release and Clang Debug
ASAN/UBSAN builds. The commands above build both configurations; the relevant
tests are `resolver`, `provider_cli`, `checkpoint`, `scheduler`, `cli_integration`,
`build_pipeline`, `devel`, and `devel_build`.

## Further opportunities

1. Complete metadata snapshots: bounded remote discovery improves cold-cache
   description searches, but uncached typo-only descriptions, one-character
   queries and upstream result limits still restrict discovery. A maintained
   full corpus would enable complete offline description ranking.
2. Validate the clean-chroot path on an ordinary privileged Arch host in addition
   to the real-devtools namespace fixture. Metadata evaluation and initial source
   verification still run as the host user and require recipe review.
3. Extend conservative artifact reuse to explicitly pinned VCS revisions and
   hermetic build environments. Current reuse deliberately declines VCS
   recipes and cannot certify arbitrary external recipe inputs.
4. Add a full transaction event timeline beyond the checkpoint's durable phase,
   stage and worker progress, combining it with per-build JSONL output events.
5. Reduce the remaining fuzzy index memory cost after the compact-cache and
   bounded-overlap changes. Expand measurements to additional machines, latency
   distributions and AUR dependency graphs. Keep freshness differences and fuzzy
   result-set differences explicit when comparing helpers.

## Upstream references

Inspected upstream development branches rather than treating every option as
available in a particular stable release:

- [Paru configuration manual](https://github.com/Morganamilo/paru/blob/master/man/paru.conf.5): dependency-aware batch installation, cached-build policy, combined review, clean chroots.
- [Paru download implementation](https://github.com/Morganamilo/paru/blob/master/src/download.rs): package-base grouping and fetching selected package bases.
- [Yay settings](https://github.com/Jguer/yay/blob/next/pkg/settings/config.go): configurable download concurrency and AUR request batching.
- [Yay manual](https://github.com/Jguer/yay/blob/next/doc/yay.8): request splitting and build-cache controls.
