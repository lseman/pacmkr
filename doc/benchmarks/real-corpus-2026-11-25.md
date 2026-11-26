# Real metadata replay: pacmkr, yay and paru

The [search optimization follow-up](search-optimization-2026-11-25.md) supersedes
the search performance conclusions below. This report retains the original
measurements and upgrade-query optimization evidence.

These measurements use real package names, descriptions and metadata, replayed
through an isolated local AUR service. They measure command startup and package
metadata work, not installation, compilation or public-network latency.

## Workloads and controls

- Arch `core`, `extra` and `multilib` databases: 15,776 distinct package names.
- [Official AUR extended metadata dump](https://aur.archlinux.org/packages-meta-ext-v1.json.gz):
  126,659 packages, downloaded 2026-11-25. The raw reports hash every input.
- Isolated local database: 300 repository packages and 500 actual AUR packages.
  Thirty repository packages and ten dependency-free AUR packages are recorded
  at older versions. Every upgrade sample must return exactly those 40 names.
  The other installed records use current versions. This constructed installed
  state uses real available metadata; it is not a copy of the user's installation.
- Search queries: `firefox`, `ripgrep`, `hyprland`, with generous result limits.
  All three tools must return exactly the same 755 Firefox package names.
  Pacmkr's fuzzy results add names for the other queries; those rows compare
  the user operation, not identical result sets. The raw reports enumerate the
  differences. Result order and formatting need not match.
- Upgrade preparation: `pacmkr -Syu --dry-run` versus `yay -Qu` / `paru -Qu`.
  The compared outcome is available upgrade candidates, without refresh,
  downloads, recipe execution or installation. Pacmkr also prepares its build
  plan; the ten selected AUR updates have no dependency edges. These numbers do
  not establish performance for arbitrary dependency/provider graphs.
- Five measured fresh-process samples for each tool/query/cache condition.
  Persisted-metadata samples have one additional unmeasured warm-up. Fresh
  metadata removes each tool's cache and state before each sample, without
  dropping OS file caches. Runs are sequential; no project builds/tests overlap
  the final measurements. This is not a cold-disk benchmark.
- The replay service implements actual GET and POST RPC calls and `/packages.gz`
  from the same AUR snapshot, with 20 ms added per response. Counts and response
  bytes come from the service, including the full name-list download. They are
  AUR application requests, not DNS/TCP packet counts. Public AUR requests are
  unnecessary during measurements.
- Elapsed time and peak RSS come from a small C launcher using `CLOCK_MONOTONIC`
  and `wait4`. The target forks from the freshly exec'd launcher, avoiding the
  Python replay server's inherited RSS high-water mark. RSS is the maximum
  process RSS reported through child rusage, not a sum of simultaneous process
  memory. The replay server itself is excluded. Timing includes fork/exec and
  waiting for the command, excluding launcher compilation and server startup.
- Persisted cache freshness differs by design: pacmkr can trust recent AUR
  answers for three hours, while yay/paru query again in these operations.
  Their warm rows therefore have different freshness/network contracts; use
  fresh-metadata rows when comparing current remote checks.

Pacmkr is a GCC 16 Release build (`-O3 -DNDEBUG`). Yay 13.1.0 and paru 2.1.0
are existing packaged binaries; their compiler flags were not normalized.
Paru was extracted from a cached package without installing it. Binary hashes,
versions, CPU model/affinity, platform, Python version, individual timings,
peak RSS, requests and response bytes are in the raw JSON reports.

## Reproduction

Use a Python virtual environment; the harness needs only the standard library
and a C compiler. Supply compatible yay/paru binaries and existing Arch sync
metadata. Downloading the AUR dump is a separate, unmeasured step:

```sh
curl -fL https://aur.archlinux.org/packages-meta-ext-v1.json.gz -o /tmp/aur-meta.json.gz
python3 -m venv /tmp/pacmkr-bench-venv
/tmp/pacmkr-bench-venv/bin/python tests/benchmark_real_corpus.py \
  --pacmkr build/pacmkr --yay /usr/bin/yay --paru /path/to/paru \
  --aur-dump /tmp/aur-meta.json.gz --repeats 5 \
  --output /tmp/real-corpus.json
```

Later downloads may contain different packages; check the recorded SHA256
values before attempting an exact replay. The baseline binary predates the
`get_upgrades()` change that avoids full package-info conversion; the final
binary includes it. Both sets use the same corpus and constructed installation.

Raw reports: [baseline](real-corpus-baseline-2026-11-25.json),
[final](real-corpus-2026-11-25.json).

## Results

Latency is median [minimum–maximum] in milliseconds. RSS is the median of
per-command peak measurements, in MiB. Each cell uses five measured processes.

| Workload | Tool | Fresh latency (ms) | Persisted latency (ms) | Peak RSS fresh / persisted (MiB) | AUR requests fresh / persisted |
|---|---|---:|---:|---:|---:|
| firefox | pacmkr | 1294.2 [1249.6–1358.5] | 786.7 [750.2–799.7] | 286.7 / 206.8 | 2 / 0 |
| firefox | yay | 477.8 [469.7–505.6] | 488.7 [472.0–506.2] | 79.8 / 80.2 | 1 / 1 |
| firefox | paru | 420.5 [394.2–449.6] | 421.0 [400.7–445.0] | 74.6 / 73.9 | 1 / 1 |
| ripgrep † | pacmkr | 1543.4 [1502.5–1587.7] | 763.6 [504.3–789.4] | 284.8 / 204.2 | 3 / 0 |
| ripgrep † | yay | 504.1 [485.0–513.9] | 489.1 [464.1–513.1] | 80.4 / 81.3 | 2 / 2 |
| ripgrep † | paru | 408.5 [387.7–463.9] | 415.8 [408.1–425.8] | 72.7 / 72.7 | 1 / 1 |
| hyprland † | pacmkr | 1631.5 [1551.1–1690.2] | 825.4 [743.2–846.0] | 289.2 / 206.7 | 3 / 0 |
| hyprland † | yay | 491.7 [463.2–498.0] | 477.3 [458.6–519.5] | 81.4 / 81.7 | 1 / 1 |
| hyprland † | paru | 430.5 [419.7–469.8] | 413.1 [402.7–457.9] | 73.9 / 74.0 | 1 / 1 |
| 40 upgrade candidates | pacmkr | 348.1 [332.3–369.9] | 308.9 [293.3–326.0] | 69.9 / 66.0 | 5 / 1 |
| 40 upgrade candidates | yay | 1014.1 [958.2–1105.6] | 1018.0 [1012.8–1026.0] | 81.2 / 80.9 | 4 / 4 |
| 40 upgrade candidates | paru | 692.6 [684.0–716.3] | 702.6 [680.0–732.6] | 73.2 / 73.3 | 5 / 5 |

† Fuzzy result sets differ; see the controls above and raw package-name lists.

## Measured optimization

Upgrade detection previously converted every installed package and matching
repository package into full information records, including reverse dependency
lists. It now reads names and versions directly from libalpm, retaining
canonical version comparison and first-repository priority. Regression tests
cover epochs, current/newer installed versions, foreign packages and multiple
repositories. Both complete 24-test suites passed after this change: GCC
Release (33.11 seconds) and Clang Debug ASAN/UBSAN (50.01 seconds).

| Pacmkr upgrade preparation | Before (ms) | After (ms) | Speedup |
|---|---:|---:|---:|
| fresh_metadata | 3232.3 | 348.1 | 9.28× |
| persisted_metadata | 3206.1 | 308.9 | 10.38× |

The final fresh upgrade-candidate workload is faster than the measured yay
and paru invocations on this fixture. This does not establish a general
package-manager speed ranking. Firefox search remains slower and consumes
more peak memory: pacmkr loads and persists the full AUR name corpus and
ranks fuzzy candidates, while yay/paru use literal retrieval. Reducing that
startup/cache cost is a remaining optimization opportunity. No search speedup
is attributed to the upgrade-query change.
