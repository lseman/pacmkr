# pacmkr improvement status

## Improvement loop (2026-12-02)

Implemented after the source comparison below:

- Development checks use up to eight rolling workers, with one Git lookup per
  unique URL/ref and deterministic fan-out to installed package members.
- Git checks use `posix_spawnp` with parent-built environment and file actions;
  close-on-exec pipes prevent concurrent checks from inheriting each other's
  output descriptors. Child restrictions do not modify the caller environment.
- Git checks own process groups with native 20-second deadlines and one-second
  termination escalation. SIGINT/SIGTERM stops queued Git work, reaps active
  leaders and throws the normal interrupted-operation error. The build
  scheduler and development checks share scoped signal handling.
- Known-source lookup uses the ordered state map's package prefix range rather
  than scanning every tracked revision for each candidate.
- Unknown packages use batched RPC metadata and one `.SRCINFO` download per
  package base. Failed RPC batches or recipe downloads preserve healthy updates
  from other batches/bases; successful absence is not treated as source data.
- `is_orphan` now matches the list API's optional-dependency protection.

Regression tests verify shared sources with differing installed revisions,
unchanged tracking after failed lookups, child-only environment restrictions,
a slow first lookup that cannot complete until the ninth starts, and observed
process concurrency between two and eight. Metadata regressions verify one RPC
and one recipe request for unknown split members, mixed tracked/untracked
members, empty candidates, absent packages, failed recipe downloads, partial
failure across 151 names/two RPC batches, and distinct refs at a shared URL.
No remote observation writes installed tracking. Real libalpm fixtures verify orphan
status before/after an optional dependent and after changing installation reason.
The most recent full-suite validation passed all 29 tests in GCC Release with
strict warnings. A full-suite snapshot
also passed all 29 tests with Clang Debug strict warnings, ASan/UBSan and leak
detection, with no skipped tests. These are behavioral/resource bounds,
not a new end-to-end speedup measurement.

Cancellation regressions use stubborn Git leaders and descendants that ignore
SIGINT/SIGTERM. They verify both interruption statuses, suppression of a queued
ninth check, complete process cleanup, a real 20-second timeout with stdout
closed, successful output with a descendant holding the pipe open, unchanged
tracking bytes and restoration of prior ignored signal dispositions. Oversized
output is rejected rather than accepting a valid commit prefix. Group leaders
remain unreaped until group cleanup, avoiding PGID reuse during termination.
HTTP-only metadata phases retain normal caller signal behavior and existing
network bounds; the scoped handler is active only during the Git phase.
The affected `devel`, `devel_cancel` and `scheduler` tests also pass with Clang
Debug strict warnings, ASan/UBSan and leak detection (25.47 seconds total).
Further search profiling, news and chroot readiness scheduling remain
subsequent iterations.

### Search loader experiment (2026-12-02)

The loader now makes a bounded structural sizing pass before decoding its
existing version-3 binary cache. Exact reservations remove spare capacity in
labels, term text and postings, without changing serialization or ranking.
Counts and skips are bounded by the remaining file bytes; checksum and semantic
validation remain required. A 130,000-document synthetic fixture held 14,040,000
posting bytes in a 25,165,824-byte vector before this change, plus 2,379,215 term
bytes in a 3,932,160-byte string.

Eleven alternating fresh-process runs after one warm-up per binary:

| Loader-only metric | Before median [min–max] | After median [min–max] |
| --- | --- | --- |
| Index load time, ms | 13.279 [12.466–13.864] | 11.973 [11.551–12.101] |
| Peak RSS, KiB | 64,772 [63,468–66,184] | 48,872 [48,336–49,104] |

That is 24.5% lower median loader peak RSS and 9.8% lower median loader time on
this fixture. These are not whole-CLI or real-AUR memory claims. Four queries
(exact, typo, multi-word and prefix) compare up to 1,000 results each, including
ordered labels, original positions and full-precision scores. Their output
matches between binaries. Raw samples, compiler, platform, CPU, affinity,
fixture/source/binary hashes and verification digest:
[loader experiment](benchmarks/index-load-2026-12-02.json).

Fixture: 130,000 distinct numbered names, shared description words, 137 category
tokens and a unique description token per document; 21,769,287 serialized bytes.
GCC 16.2.1, C++23, `-O3 -DNDEBUG`, no explicit architecture flags, no OS cache
flush or affinity pinning. Load/decode is single-threaded. A small freshly
exec'd C launcher forks each target so RSS does not inherit the orchestrator's
heap high-water mark. Initial direct-launch RSS observations were discarded
because they inherited that high-water mark. Fixture preparation, compilation
and other tests did not overlap the measured runs.

An additional full-CLI run used 50,000 synthetic packages per source and seven
warm samples for exact, typo, multi-word and image queries. Ordered names match
the baseline, and all warm runs use zero AUR requests. Medians range from
75.46–77.60 ms after versus 75.98–79.28 ms before. This small latency difference
is not a substantial end-to-end speedup claim. First-index and discovery samples
are single observations. Raw results:
[CLI experiment](benchmarks/search-loop-cli-2026-12-02.json).

Reproduce the loader comparison using the existing pre-change source:

```sh
git show 84ee0ca:src/core/bm25_search.cpp > /tmp/bm25-before.cpp
c++ -std=c++23 -O3 -DNDEBUG -I include tests/benchmark_index_load.cpp \
  /tmp/bm25-before.cpp -o /tmp/index-before
c++ -std=c++23 -O3 -DNDEBUG -I include tests/benchmark_index_load.cpp \
  src/core/bm25_search.cpp -o /tmp/index-after
cc -D_DEFAULT_SOURCE -O2 tests/benchmark_measure.c -o /tmp/index-measure
/tmp/index-before prepare /tmp/search.index
/tmp/index-measure /tmp/measure.txt /tmp/index-before load /tmp/search.index
/tmp/index-measure /tmp/measure.txt /tmp/index-after load /tmp/search.index
# Add a fourth argument to either loader to print verification results.
# Alternate before/after order, with one warm-up and 11 measured runs each.
```

Each loader prints index-load milliseconds and its own RSS; the measurement file
contains full-process milliseconds and launcher-observed peak RSS. Preparation
is not timed. The optional CMake target `benchmark_index_load` builds the same
helper. Malformed-cache tests now use the actual version-3 checksum (with a
pristine-byte round-trip assertion), so structural rejection is exercised rather
than being masked by the obsolete checksum. They cover oversized label/term/
posting declarations, invalid posting fields, truncated and trailing payloads.
All 25 GCC Release strict-warning tests passed after the loader change; the
final expanded malformed-posting checks also passed in Release. `bm25`,
`aur_search` and `hybrid_search` passed under Clang Debug with strict warnings,
ASan/UBSan and leak detection. The benchmark helper builds through its CMake
target, and `git diff --check` passed.

### Query scratch experiment (2026-12-02)

The banded edit-distance matcher now reuses two work rows across dictionary
terms within each search call. Previously each candidate term allocated both
rows. Rows are fully reset for each comparison, retain only query-local capacity,
and do not mutate the shared immutable index. Match quality, field weights,
IDF, ordering and serialization are unchanged.

Using the same 130,000-document fixture as the loader experiment, five
alternating process rounds measured each query 15 times after three warm-ups
per process (75 samples per query/binary). Queries return up to 1,000 results.

| Query | Before median [min–max], ms | After median [min–max], ms |
| --- | --- | --- |
| package-129999 | 4.400 [4.277–4.681] | 3.504 [3.403–3.591] |
| documnts | 2.743 [2.696–2.827] | 2.614 [2.562–2.748] |
| images services | 6.296 [6.186–6.546] | 5.350 [5.275–5.456] |
| distinct125 | 7.703 [7.651–8.378] | 7.025 [6.968–7.121] |

These are 4.7–20.4% lower median warm scorer times on a synthetic corpus, not
whole-command or yay/paru speedups. The typo-query ranges overlap. Four-query
verification compares ordered result positions, names and full-precision scores
between binaries. All sampled results match. A seeded 400-document, 100-query
regression also checks match sets against ordinary edit distance across varying
term widths and multiple description words, detecting stale reused row cells.

Raw samples, source/binary/fixture hashes, verification digest, compiler and
platform: [query experiment](benchmarks/query-scratch-2026-12-02.json).
The before source includes the preceding loader optimization; only query scratch
reuse differs. GCC 16.2.1, C++23, `-O3 -DNDEBUG`, single query thread, no explicit
architecture flags or affinity pinning. Compilation/tests did not overlap the
measured runs. Index loading and fixture preparation are outside query timers.
To repeat a round with a saved baseline binary and current helper:

```sh
cmake --build build-loop --target benchmark_index_load
build-loop/benchmark_index_load query /tmp/search.index
# Use the same prepared index and baseline helper, alternate process order,
# and repeat five times. Each helper supplies warm-ups and 15 query samples.
# Use "load /tmp/search.index verify" to compare result rows independently.
```

Validation after scratch reuse: all 26 GCC Release strict-warning tests passed;
`bm25`, `aur_search` and `hybrid_search` passed under Clang Debug strict warnings,
ASan/UBSan and leak detection. The CMake benchmark helper built successfully.

### Explicit search ordering repair (2026-12-02)

`--sortby` previously changed only a parsed field: neither normal search nor
the search menu passed it to hybrid search. The unused AUR updated comparator
also used the out-of-date flag instead of recipe modification time. Explicit
votes, popular and updated sorts now flow through one shared order type from
CLI to retrieval and final ranking. Relevance remains the default, with its
existing bounded candidate path and blended scoring unchanged.

Metric sorts retrieve all matches from the available indexed/discovered corpus
before limiting output, so a high-vote result cannot disappear merely because
its text score was below the old two-times-limit window. This mode can perform
more metadata work. Exact package names remain first in every mode. Updated
uses `LastModified`; absent, invalid or negative modification times become zero.
Repository packages carry zero for these AUR-only metrics. JSON results include
the AUR `last_modified` value, and unknown sort keys fail explicitly.

Parser, backend and hybrid regressions cover defaults, case-insensitive explicit
keys, the date alias, invalid keys, metric ordering, exact-name priority,
negative modification dates and out-of-date flags. A real CLI fixture seeds
sixteen packages and verifies each metric winner with `--limit 1`, placing the
winners outside the old relevance cutoff. Shell completions include relevance.
All 26 GCC Release strict-warning tests passed. `cli`, `cli_integration`,
`aur_search` and `hybrid_search` also passed with Clang Debug strict warnings,
ASan/UBSan and leak detection. Bash/zsh completion syntax and `git diff --check`
passed; fish is unavailable in this environment.

### RPC metadata validation (2026-12-02)

Shared RPC response validation now checks consumed optional fields before any
caller receives package records. This closes a search-cache poisoning path:
search previously checked only names/descriptions, then merged invalid vote,
timestamp or dependency values into richer cached info. Later typed reads could
fail, and a malformed search could be persisted as freshly checked.

Identity/text types, dependency string arrays, bounded nonnegative vote counts,
finite nonnegative popularity and nullable nonnegative integer timestamps are
validated for both info and search. Nullable descriptions/maintainers and
out-of-date flags remain supported. Duplicate result names are rejected. A bad
record rejects its entire response before any records reach cache merging;
successful independent info batches retain their existing partial-success
behavior. Semantic errors are not retried.

The loopback regression sends one valid new search record followed by malformed
votes on a cached package. It verifies that neither record is merged, existing
description/votes/dependencies survive, the failed search is not marked fresh,
and restarting retries the search. Transport tests cover invalid numeric/text
types, negative/overflowing values, nullable fields and request counts.
All 26 GCC Release strict-warning tests passed. The affected `aur_rpc`,
`aur_search`, `resolver` and `devel` tests passed with Clang Debug strict
warnings, ASan/UBSan and leak detection. `git diff --check` passed.

### Cache recovery and startup cost (2026-12-02)

Cache loading now stages metadata, freshness maps and catalog headers before
publishing them. Shared schema validation quarantines corrupt package records
while retaining healthy siblings. Mismatched object keys and duplicate legacy
identities are rejected. Invalid records lose their freshness markers; an
unidentifiable legacy entry clears checked-name freshness conservatively.
Genuine checked negative answers survive otherwise. Failed package collections
or malformed JSON cannot leave partially loaded timestamps behind.

Freshness timestamps must be nonnegative integers fitting signed 64-bit time.
Empty, oversized and RPC-unqueryable checked keys are ignored before refresh.
Legacy empty-version names remain catalog records; migration removes their
info freshness so they cannot become false negative answers. Cached search
freshness is cleared after quarantining metadata, allowing remote recovery.
Quarantine itself does not rewrite the cache; later normal saves persist usable
state. Legacy catalog migration retains its existing persistence step.

The new `aur_cache` test covers mixed healthy/corrupt objects, mismatched names,
duplicate and malformed legacy arrays, known negative answers, malformed root
containers, invalid header types, extreme/fractional timestamps, empty/oversized
keys, catalog migration and truncated JSON. Network fixtures remain loopback-only.

An initial validation implementation added 11–16% warm search latency on a
50,000-package-per-source synthetic fixture. A single pass over present fields
and borrowed identity comparison reduced that cost: final warm medians were
76.85–78.45 ms versus 75.57–77.54 ms for the same application with its old cache
loader, a per-query change of -0.1% to +1.9%. Result names/order match, and warm
samples make zero requests. Seven samples per query, baseline then candidate,
no concurrent compilation/tests; ranges are in the raw report. This is a
correctness improvement with small measured overhead, not a latency speedup.
Single first-index/discovery samples are not repeated estimates.

Raw initial/final CLI reports, binary hashes, build/platform details and baseline
construction: [cache recovery experiment](benchmarks/cache-recovery-cli-2026-12-02.json).
The final freshness-key filter was added after these measurements; those keys
are absent from the benchmark fixture. Use `tests/benchmark_cli.py` with saved
before/after binaries, `--packages 50000 --repeats 7` to repeat the workload.
All 27 GCC Release strict-warning tests passed. `aur_cache`, `aur_rpc`,
`aur_search` and `resolver` also passed with Clang Debug strict warnings,
ASan/UBSan and leak detection. `git diff --check` passed.

### Version-comparison consistency (2026-12-02)

The main dependency/update path already delegates to libalpm, but the public
`aur_cache::check_ootd` helper still used a custom numeric/lexical comparator,
stripped the package-release suffix and read nullable `OutOfDate` as an integer.
No current production caller of that helper was found; this repairs a latent
API inconsistency before further reuse, rather than claiming the main upgrade
path had these comparison defects.

The helper now compares complete versions through libalpm, handles nullable
timestamps consistently with search and treats missing/empty versions as
unknown. The custom comparator is removed. Tests exercise 529 available/local
version pairs against native libalpm, including epochs, pkgrel-only changes,
numeric components, prerelease suffixes and digit strings exceeding uint64.
Dependency version tests now call `deps::compare_versions` itself rather than
an anonymous stand-in that called libalpm directly.
All 27 GCC Release strict-warning tests passed. `aur_cache`, `aur_search` and
`deps` also passed with Clang Debug strict warnings, ASan/UBSan and leak
detection. `git diff --check` passed.

### Bounded non-RPC downloads (2026-12-02)

The plain HTTP helper used by `packages.gz` and development-package `.SRCINFO`
now explicitly limits response bodies to 16 MiB (previously the vendored
client's 100 MiB default) and supplies a total deadline equal to connection plus
read timeout. Individual connection/read limits remain, with a bounded write
timeout too. For current callers that is 70 seconds for the catalog and 20
seconds for recipe metadata. A trickling response can no longer extend the
request indefinitely by staying inside the idle-read limit. The existing
16 MiB decompressed catalog bound remains independent.

The helper accepts an explicit body limit and rejects zero limits, nonpositive
timeouts and durations whose millisecond conversion would overflow. Incomplete,
oversized or timed-out responses return no partial body; complete HTTP error
responses retain their status and bounded body for existing caller handling.

Loopback tests cover fixed-length and chunked bodies exactly at and above the
cap, preserved 404 responses, and a 300-ms-per-byte trickle that stays within the
one-second idle timeout but exceeds the two-second total deadline. Invalid
duration/size configurations are rejected before network activity.
All 27 GCC Release strict-warning tests passed. `aur_rpc`, `aur_cache`,
`aur_search` and `devel` also passed with Clang Debug strict warnings,
ASan/UBSan and leak detection. `git diff --check` passed.

### Complete catalog decoding (2026-12-02)

The catalog decoder previously stopped at the first gzip member, silently
ignoring remaining bytes. A forced refresh could therefore publish only the
first part of a concatenated catalog; a valid but empty gzip stream could also
replace existing cache state. Decoding now consumes all complete members,
rejects corrupt/incomplete trailing members or garbage, and refuses a catalog
with no package names before any replacement is published.

The 16 MiB decompressed-output budget spans all members and is checked before
appending output. Scoped inflater ownership releases zlib resources on every
exception path. The original zlib/gzip header compatibility is retained.

The new loopback `aur_catalog` regression exercises concatenated members,
package names split across member boundaries, an empty member followed by a
nonempty one, trailer corruption, truncated later members, trailing garbage,
empty/comment-only catalogs and two individually bounded members exceeding
the combined output limit. Rejected refreshes must preserve the exact existing
cache-file bytes, package metadata and successful check timestamp.
All 28 GCC Release strict-warning tests passed. `aur_catalog`, `aur_cache` and
`aur_search` also passed with Clang Debug strict warnings, ASan/UBSan and leak
detection. `git diff --check` passed.

### Legacy catalog metadata validation (2026-12-02)

The supported legacy tab-separated catalog path bypassed RPC validation and
accepted partial numeric conversions, unsigned narrowing and non-finite
popularity. It now requires complete numeric fields through `from_chars`,
then validates the resulting metadata with the shared schema. Blank optional
statistics retain their existing zero defaults; name-only modern catalogs
remain supported. Malformed legacy rows reject the refresh before publishing
any names or metadata, including valid rows preceding the bad one.

The one-million-entry and 4096-byte-name bounds are enforced during parsing,
before growing the name vector, rather than solely during later persistence.
The catalog regression now covers valid legacy rows, blank statistics,
negative/overflowing integers, numeric suffix junk, NaN/infinite/negative
popularity, empty versions, incomplete rows, invalid/overlong names and an
entry-count overflow. Every rejected response must preserve exact cache bytes
and previously checked metadata.
All 28 GCC Release strict-warning tests passed. `aur_catalog`, `aur_cache` and
`aur_search` also passed with Clang Debug strict warnings, ASan/UBSan and leak
detection. `git diff --check` passed.

### Download failure diagnostics (2026-12-02)

Incomplete non-RPC downloads now retain the HTTP client's transport diagnostic
alongside zero status and an empty body. Complete HTTP error responses still
retain their actual status. Catalog warnings display either HTTP status or
transport detail instead of the misleading `HTTP 0`; RPC failures retain client
transport details too. Error text does not add request URLs or response bodies.
Transport read errors do not always identify a narrower cause, so diagnostics
preserve available detail. The later body-overflow correction below now
distinguishes known payload-limit failures explicitly.

Development checks report failed metadata batches and recipe-metadata HTTP/
transport errors. Parallel recipe warnings use synchronized output so complete
lines stay together. These diagnostics do not change retry, cache or update-set
semantics. Regression coverage checks success/error-field consistency, refused
connections, RPC diagnostic propagation, catalog HTTP 503 versus transport
failures with retained cache state, and development metadata HTTP 400/404.
All 28 GCC Release strict-warning tests passed. `aur_rpc`, `aur_catalog` and
`devel` also passed with Clang Debug strict warnings, ASan/UBSan and leak
detection. `git diff --check` passed.

### Retry classification (2026-12-02)

RPC retries previously treated every transport error and every 5xx status as
transient. Retries now cover known connection/read/write/TLS-handshake failures
and HTTP 408, 429, 500, 502, 503 and 504. Explicit certificate/hostname validation,
decoding, request/protocol and resource errors fail promptly instead of repeating
unchanged requests. Ambiguous read errors still retry; no narrower cause is
inferred when the HTTP client does not report one. Existing bounded backoff and
429 handling remain unchanged.

Loopback tests verify one request each for HTTP 501, HTTP 505 and an unsupported/
invalid encoded response, plus recovery after a deliberately truncated body.
They complement existing successful transient-503 and 429 retry coverage.

Timeout documentation is also qualified: the client/socket deadlines do not
forcibly interrupt all system DNS resolution. The vendored resolver explicitly
waits for an outstanding resolver operation when cancellation cannot finish
immediately; OS resolver limits can therefore outlast a configured socket limit.
README/API wording now reflects this limitation without changing timeout code.
All 28 GCC Release strict-warning tests passed. `aur_rpc`, `aur_cache` and
`resolver` also passed with Clang Debug strict warnings, ASan/UBSan and leak
detection. `git diff --check` passed.

### Incomplete metadata and cached update fallback (2026-12-02)

Upgrade detection's failed-request fallback used a throwing string read for
`Description`, despite null descriptions being valid AUR metadata. It now uses
the same null-safe reader as fresh/fast-path results, preserving cached version
and maintainer data when an affected request fails.

A recent timestamp no longer suffices to trust a positive cache entry without a
complete version. Cache loading removes freshness from name-only/empty-version
records even outside complete-catalog migration; the update detector also checks
versions independently, covering partial in-memory discoveries after a recent
negative answer. Missing, empty or null versions trigger a fresh request instead
of silently suppressing updates. Genuine recent negative answers remain usable.

Search hydration likewise requires a complete version as well as a description
field. Null descriptions remain valid: once the version is hydrated, repeated
searches do not fetch it again. Regressions exercise production update detection
with a nullable-description cached fallback, preserved maintainers, partial
positive entries with recent timestamps, all three missing-version forms,
cache reload freshness, and search repair without repeated network requests.
All 28 GCC Release strict-warning tests passed. `resolver`, `aur_cache`,
`aur_search` and `deps` also passed with Clang Debug strict warnings, ASan/UBSan
and leak detection. `git diff --check` passed.

### Selective non-refresh upgrade checks (2026-12-02)

When any foreign package needed checking, upgrade detection previously queried
every foreign name, even if the other positive/negative answers were fresh.
Normal checks now request only stale, unknown or incomplete entries and reuse
recent complete positives and confirmed absences. Reuse does not advance their
timestamps. Explicit refresh still queries all names. Failed requested batches
retain stale fallback data without gaining freshness; successful negative
answers still remove old positive metadata.

The production regression uses 151 AUR candidates plus one confirmed non-AUR
foreign package, with one uncertain entry. Failed and successful repairs each
send one RPC request containing only that entry, while retaining the same
ordered update names, installed/available versions, descriptions, maintainers
and maintainer-change flags. Reused positive and negative timestamps remain
exactly unchanged. An explicit refresh sends all 152 names in two batches and
produces the same update output on the frozen fixture. Partial-version repairs
also query only the affected name; all-fresh checks remain network-free.

This measures deterministic request/name counts and output equivalence, not a
wall-clock speedup or a comparison against yay/paru. The existing three-hour
cache freshness policy is unchanged. Progress output identifies cached answers
when only part of the foreign set is queried. The all-cached fast path avoids
building the requested-name lookup set.
All 28 GCC Release strict-warning tests passed. `resolver`, `aur_cache` and
`deps` also passed with Clang Debug strict warnings, ASan/UBSan and leak
detection. `git diff --check` passed.

### Avoid repeated upgrade comparisons (2026-12-02)

Forced refresh now defers cached fallback work until a request fails. Mixed
checks reuse their completed cached update candidates instead of copying cached
JSON and comparing the same versions again. Maintainer metadata travels with
the reused decisions; final results retain foreign-package order.

The resolver regression counts calls through the real libalpm version comparator:
151 positive records require 151 comparisons in cached, selective, forced-success
and forced-failure checks. It also verifies identical ordered update output and
maintainer-change annotations after a forced batch failure. These are work-count
checks, not a measured wall-clock speedup.

All 28 GCC Release strict-warning tests passed. The affected `resolver`,
`aur_cache` and `deps` tests also passed under Clang Debug with ASan/UBSan and
leak detection. `git diff --check` passed.

### Recover checks after clock rollback (2026-12-02)

Startup's incremental refresh used a different freshness condition from package
and search lookups: future timestamps were never selected for repair, and the
exact three-hour expiry boundary was excluded. All three paths now share the
same predicate: a timestamp must be nonnegative, no later than now, and younger
than its TTL. Startup therefore repairs future-dated checks after clock rollback.

The loopback regression loads a maximum signed-64-bit future timestamp and an
expired negative answer. A failed repair retains metadata and leaves both
checks stale; a subsequent successful negative response removes obsolete
metadata and marks both names fresh. Reload then makes no further RPC request.

All 28 GCC Release strict-warning tests passed. `aur_cache`, `resolver` and
`deps` also passed with Clang Debug, ASan/UBSan and leak detection.
`git diff --check` passed.

### Retain warm ranking for search-status updates (2026-12-02)

Saving cache JSON previously discarded the in-memory ranking index even when
only search timestamps changed. Empty and overly broad description responses
now retain the warm index. Invalidation belongs to the metadata/name mutation
paths, including info updates, merged metadata and newly checked negatives.
Nonempty description responses still invalidate the index.

The search regression warms the index, replaces its disk copy with invalid
sentinel bytes, and performs an empty search and an overly broad search. The
disk copy remains untouched, proving that neither status-only save reloads or
rebuilds the warm index. Existing regressions verify that negative info answers
remove catalog matches and later positive metadata restores them. This checks
avoided work; no wall-clock improvement is claimed.

All 28 GCC Release strict-warning tests passed. The affected `aur_search`,
`aur_cache` and `resolver` tests also passed under Clang Debug with ASan/UBSan
and leak detection. `git diff --check` passed.

### Let system upgrades select startup requests (2026-12-02)

System-upgrade startup now initializes the AUR cache in `LoadOnly` mode. The
upgrade detector then selects uncertain installed foreign packages, or all
installed foreign packages for explicit refresh. Startup no longer refreshes
every stale cache entry before that selection, avoiding duplicate queries on
forced refresh and queries for unrelated cached packages. Other initialization
callers retain the existing incremental-refresh default; explicit catalog
refresh remains available.

The resolver regression loads stale disk metadata without sending an RPC,
then runs forced upgrade detection for 152 installed foreign names in two
batches. An unrelated stale cache entry remains present and unchecked, while
ordered update output equals the existing frozen fixture. A separate failed
startup fixture verifies that load-only initialization retains stale metadata
without issuing a request. These are request-count checks, not latency claims.

All 28 GCC Release strict-warning tests passed. `resolver`, `aur_cache` and
`aur_search` also passed under Clang Debug with ASan/UBSan and leak detection.
`git diff --check` passed.

### Keep successful info answers when persistence fails (2026-12-02)

A successful RPC info response no longer aborts update detection when writing
the cache fails. Positive and negative answers remain usable in memory, while
a diagnostic reports the failed save. The prior atomic disk cache remains
available, and a later process retries checks that could not be persisted.
Explicit cache-writing helpers retain their existing error behavior.

The production resolver regression blocks the atomic temporary path with a
nonempty directory, which works even when tests run as root. Forced refresh
still returns the same ordered updates and removes obsolete positive metadata
in memory; disk JSON stays exactly unchanged. After unblocking and reloading,
checks are stale again, a subsequent refresh succeeds, and another reload
confirms persistence of the repaired timestamps.

All 28 GCC Release strict-warning tests passed. The affected `resolver`,
`aur_cache` and `aur_search` tests also passed under Clang Debug with ASan/UBSan
and leak detection. `git diff --check` passed.

### Validate development tracking sources on reload (2026-12-02)

Development-state loading previously accepted any row ending in a valid object
ID. Malformed keys could therefore establish apparent tracking and suppress
metadata discovery. Loading now requires exactly the package, URL, ref and
object-ID fields and applies the same revision validation used when recording
installed builds. Invalid rows are ignored while healthy siblings survive.

Branch/tag sources now require concrete Git refs: empty components, wildcards,
control characters, forbidden punctuation, dot-prefixed components, `.lock`
suffixes and invalid suffix/sequences are rejected. This prevents a wildcard
source from becoming an ambiguous `ls-remote` query. The rule is shared by
SRCINFO parsing, revision recording and persisted-state loading.

The regression checks valid/invalid refs, mixed healthy/malformed state,
fallback metadata discovery and exact preservation of state-file bytes during
checks. Git's own `check-ref-format` agrees with the 23 concrete-ref cases
checked in this iteration; `HEAD` remains the explicit special case.

All 28 GCC Release strict-warning tests passed. `devel`, `devel_build` and
`devel_cancel` also passed under Clang Debug with ASan/UBSan and leak detection.
`git diff --check` passed.

### Compare peeled commits for annotated tags (2026-12-02)

An exact annotated-tag query advertises the tag object's ID, whereas installed
worktree receipts contain its commit ID. Comparing those IDs caused unchanged
tag sources to appear updated repeatedly. Tag checks now request both the tag
and its peeled ref, prefer the peeled commit, and fall back to the exact tag
for lightweight tags. HEAD and branch checks also select their exact returned
ref rather than accepting the first object ID from unrelated output.

Parser regressions cover peeled/ref ordering, lightweight tags, unrelated refs
and missing ref labels. The real Git-daemon fixture verifies that an unchanged
annotated tag and a changed annotation on the same commit produce no update;
moving the annotated tag to another commit produces an update until recording
that installed revision. Moving a lightweight tag also produces an update.
Checking does not advance stored revision bytes.

All 28 GCC Release strict-warning tests passed. `devel`, `devel_build` and
`devel_cancel` also passed under Clang Debug with ASan/UBSan and leak detection.
`git diff --check` passed.

### Verify info identity validation and batch isolation (2026-12-02)

An audit of development discovery confirmed that the info client already
requires `Name`, `PackageBase` and `Version` before publishing results, even
though generic search metadata allows omitted optional fields. A proposed
downstream guard was removed after a regression demonstrated this boundary.

New loopback regressions exercise missing, null and empty values for each of
the three required info fields. The invalid record follows a healthy row in
its batch; neither row nor a freshness marker escapes the rejected batch.
A successful independent batch still returns its package and checked name.
Every case makes exactly two requests, confirming semantic failures are not
retried. This iteration adds contract coverage without changing RPC behavior.

All 28 GCC Release strict-warning tests passed. `aur_rpc`, `devel`,
`devel_build` and `devel_cancel` also passed under Clang Debug with ASan/UBSan
and leak detection. `git diff --check` passed.

### Preserve worker ownership through process-group cleanup (2026-12-02)

Build-worker exit observation now uses `waitid` with `WNOWAIT`: descendants are
terminated while the leader's PID is still reserved, then the leader is reaped.
Previously the leader could be reaped before signalling its group, allowing a
PID/group reuse race. Reaped workers are marked so exception cleanup during
output draining cannot signal them again. Completion callbacks receive results
after the finished worker is removed from the outstanding-worker collection.

Worker pipe descriptors are also moved above standard input/output/error before
redirection. If the invoking process had closed standard streams, cleanup could
previously close a newly redirected worker output descriptor.

Process regressions exercise all seven nonempty combinations of closed standard
streams, a throwing completion callback with another worker and grandchild
still running, a successful leader leaving a pipe-owning descendant, and a
stopped worker that must prevent queued work. Existing cancellation and terminal
tests continue to cover signals, escalation and foreground ownership. These
changes do not alter dependency-stage scheduling.

All 28 GCC Release strict-warning tests passed. The expanded `scheduler` test
also passed under Clang Debug with ASan/UBSan and leak detection.
`git diff --check` passed.

### Avoid repeatedly sorting the dependency frontier (2026-12-02)

Dependency-plan construction now uses a min-heap for ready package names.
Previously each emitted package sorted the entire ready vector and erased its
first element. Heap insertion/extraction preserves the same globally smallest
ready-name rule while avoiding repeated full-frontier sorts and shifts. Build
stages, grouped split-package behavior and cycle errors are unchanged; this
does not implement dynamic readiness across runtime stage barriers.

A fixed regression requires newly unblocked names to precede larger names
already ready. Another 100 seeded DAGs, including duplicate and external edges,
compare exact order and stage contents against an independent oracle that scans
for the first eligible name instead of maintaining a ready frontier.

The optional `benchmark_dep_graph` target measures production `schedule()` with
graph creation and result fingerprinting outside the measured interval. GCC
Release `-O3 -DNDEBUG` measurements use one discarded pair and five alternating
retained pairs for each of 12 graph shapes/sizes. All before/after order/stage
fingerprints agree. At 5,000 nodes, medians changed as follows:

| Shape | Previous | Min-heap |
| --- | ---: | ---: |
| Independent | 404.620 ms | 2.071 ms |
| Fanout | 405.771 ms | 3.129 ms |
| Two layers | 313.704 ms | 3.725 ms |
| Chain | 3.795 ms | 3.805 ms |

At 100 nodes the chain median increased from 0.066 to 0.083 ms; the other three
shapes improved. These are bounded synthetic plan-construction measurements,
not an end-to-end build-time claim. Raw samples, compiler/flags, source hashes
and the previous implementation are in
[`dependency-frontier-2026-12-02.json`](benchmarks/dependency-frontier-2026-12-02.json).

All 28 GCC Release strict-warning tests passed, and the optional benchmark
target built with strict warnings. The expanded `deps` test also passed under
Clang Debug with ASan/UBSan and leak detection. `git diff --check` passed.

### Keep HTTP durations representable by poll (2026-12-02)

The vendored HTTP client converts socket waits to signed-int milliseconds
before calling `poll`. Larger positive durations could wrap to a negative
timeout and request an unbounded wait. RPC timeouts now reject values above
`INT_MAX` milliseconds; non-RPC downloads require their combined connect/read
duration to fit the same limit. Existing short defaults are unchanged, and
the documented system-DNS limitation still applies.

Request retry/timeout settings are validated before info workers start, even
for an empty name list. Invalid settings therefore throw as caller errors
instead of becoming repeated per-batch failures or silently passing for no work.

Loopback regressions reject zero, negative and oversized RPC timeouts and invalid
retry counts without a request, through direct GET and empty/nonempty info
calls. The exact maximum RPC timeout and the largest representable whole-second
download sum are accepted against a fast local endpoint; an overflowing download
sum is rejected without contacting that endpoint.

All 28 GCC Release strict-warning tests passed. `aur_rpc`, `aur_cache` and
`resolver` also passed under Clang Debug with ASan/UBSan and leak detection.
`git diff --check` passed.

### Do not retry known response-body overflows (2026-12-02)

The vendored HTTP reader already identifies fixed-length and chunked payload
overflows, but its client mapped that result back to a generic read error.
Because actual read failures are retryable, oversized RPC responses could be
downloaded repeatedly. The client now preserves the existing
`ExceedMaxPayloadSize` error for this condition. Pacmkr's existing retry
whitelist treats it as permanent; non-RPC downloads also expose the more precise
diagnostic. Other read and compression-error behavior remains unchanged.

Loopback regressions return fixed-length and chunked RPC bodies one byte above
16 MiB. Each makes one request and yields a payload-limit failure, while an
independent valid response padded to exactly 16 MiB succeeds. Existing truncated
read recovery still retries and succeeds. Small fixed/chunked download-limit
tests now also require the specific payload-limit diagnostic and empty bodies.

All 28 GCC Release strict-warning tests passed. `aur_rpc`, `aur_cache` and
`resolver` also passed under Clang Debug with ASan/UBSan and leak detection.
`git diff --check` passed.

### Full sanitizer and ownership audit (2026-12-02)

After the shared HTTP and worker-lifetime changes, rebuilt every sanitizer
target and ran the entire 28-test suite with Clang 23.1.5 Debug, strict warnings
as errors, ASan/UBSan and leak detection. All 28 passed with no skips, including
real libalpm, makepkg, chroot, checkpoint, CLI and process-cancellation fixtures.
The full run took 35.38 seconds on this machine; this is validation duration,
not a performance comparison.

Targeted clang-tidy checks for core/C++/Unix analyzer issues, use after move and
dangling handles reported no findings in the build scheduler, development
checker and RPC client. This is a bounded check of three translation units,
not a proof of repository-wide correctness. Commands, actual compiler flags and
full test output are preserved in
[`full-sanitizer-2026-12-02.txt`](validation/full-sanitizer-2026-12-02.txt).
`git diff --check` passed. This iteration adds integration evidence rather than
changing runtime behavior.

### Avoid repeated literal-root provider scans (2026-12-02)

The resolver now parses root identities once and computes selected root-provider
names once per constraint-propagation pass. Literal-root selection no longer
scans all requested roots for alternate providers before applying its existing
rule that an explicitly requested package resolves to itself. That rule now
uses indexed root expressions rather than reparsing/scanning the root vector.
Versioned virtual requirements and explicit provider choices retain their
existing selection behavior.

Provided expressions are validated on metadata hydration, so skipping incidental
candidate scans does not make malformed provisions go unnoticed. A regression
rejects an invalid unused provision on a literal root. Another combines duplicate
versioned roots, a literal package and a requested provider for a newer virtual
constraint, verifying targets, edges, deduplicated build units and no extra
provider search. Existing ambiguity, explicit-choice, late-constraint and split
package regressions continue to pass.

The optional `benchmark_resolver` target uses production resolver/graph code
with deterministic in-memory AUR/native-absence stand-ins and real libalpm
expression/version semantics. Fixture construction and graph fingerprinting
are outside the timed interval. One discarded pair and five alternating pairs
were run per scenario. All nine scenarios retained graph fingerprints and
metadata/provider call counts. Median times for 1,000 independent roots were:

| Root shape | Previous | Updated |
| --- | ---: | ---: |
| Literal | 489.151 ms | 7.217 ms |
| Versioned literal | 510.229 ms | 7.824 ms |
| Virtual | 980.805 ms | 329.017 ms |

For versioned roots, native version comparisons fell from 8,000 to 6,000.
Virtual roots still perform candidate scans; this does not remove every
quadratic resolver path. These are synthetic CPU measurements without HTTP,
not end-to-end package-operation improvements. Raw samples, counters, source
hashes and the prior resolver implementation are preserved in
[`resolver-roots-2026-12-02.json`](benchmarks/resolver-roots-2026-12-02.json).

All 28 GCC Release strict-warning tests passed, and the optional benchmark
target built with strict warnings. `resolver` and `deps` also passed under
Clang Debug with ASan/UBSan and leak detection. `git diff --check` passed.

### Index requested-root capabilities (2026-12-02)

Hydrated resolver metadata now indexes each package's own name and unique
provided names. Requested-root provider selection intersects that capability
index with the currently requested providers, scanning the smaller set and
then applying the existing full version checks. This avoids testing every
requested package against each unrelated virtual requirement. Candidate order,
explicit-choice precedence and requested-root preference remain unchanged;
transitive packages in the index do not gain root-provider preference.

The regression includes a transitive alternative provider alongside an explicit
requested provider and repeated `Provides` entries. It verifies the original
provider choice, dependency edges, complete node set and absence of extra
provider discovery. Existing tests retain coverage for incompatible versions,
unversioned provisions, explicit/ambiguous choices and late metadata hydration.

The same in-memory resolver benchmark used one discarded pair and five
alternating retained pairs for each of nine cases. All graph fingerprints,
metadata/provider call counts and native version-comparison counts agreed.
At 1,000 roots, measured medians were:

| Shape | CPU before | CPU after | Peak RSS before | Peak RSS after |
| --- | ---: | ---: | ---: | ---: |
| Literal | 7.283 ms | 7.303 ms | 13,832 KiB | 14,012 KiB |
| Versioned literal | 7.833 ms | 8.177 ms | 14,196 KiB | 14,448 KiB |
| Virtual | 332.507 ms | 9.375 ms | 14,884 KiB | 15,316 KiB |

The index adds per-resolution storage proportional to unique package/capability
associations. Versioned-literal CPU time increased about 4.4% in this fixture;
the improvement targets virtual-root candidate scans. Peak RSS comes from the
C++ helper's `/proc/self/status` `VmHWM` after resolution and fingerprinting,
outside the CPU timing interval. These are bounded synthetic measurements,
not HTTP or end-to-end operation claims. Raw samples, source/helper snapshots,
hashes and counters are preserved in
[`resolver-capabilities-2026-12-02.json`](benchmarks/resolver-capabilities-2026-12-02.json).

All 28 GCC Release strict-warning tests passed, and the updated benchmark
target built with strict warnings. `resolver` and `deps` also passed under
Clang Debug with ASan/UBSan and leak detection. `git diff --check` passed.

### Index graph groups and satisfied dependency names (2026-12-02)

Final graph assembly now records package-base membership once instead of
scanning every package for every scheduled base. Members retain package-name
order from the original sorted node map. Public build-order and stage vectors
reserve their known sizes before copying members. A set of seen dependency
expressions also replaces repeated scans of the satisfied-dependency summary;
the first encountered dependency still supplies its kind and source, and
per-package dependency edges remain complete.

Regressions verify exact split-member order and duplicate installed/official
requirements across packages and runtime/make/check dependency kinds. The
summary retains its original order, source and first runtime kind, while all
six per-package edges remain present.

The in-memory resolver benchmark now includes four-member split bases and
unique installed dependencies. One discarded pair and five alternating retained
pairs were measured for 15 fixtures, with identical graph fingerprints and
metadata/provider/version-comparison counts. These are complete resolver CPU
measurements, not isolated assembly timings. At 5,000 roots:

| Shape | CPU before | CPU after | Peak RSS before | Peak RSS after |
| --- | ---: | ---: | ---: | ---: |
| Literal | 108.312 ms | 25.180 ms | 30,896 KiB | 31,532 KiB |
| Versioned literal | 118.698 ms | 26.428 ms | 32,808 KiB | 33,492 KiB |
| Virtual | 119.815 ms | 32.982 ms | 37,208 KiB | 37,920 KiB |
| Split | 48.769 ms | 23.053 ms | 30,152 KiB | 30,312 KiB |
| Installed dependency | 144.619 ms | 42.247 ms | 36,720 KiB | 37,864 KiB |

The extra indexes increase temporary memory. At 100 roots, split and installed-
dependency medians rose by about 1%; the other shapes improved. No HTTP, native
transaction or end-to-end build-time improvement is claimed. Raw timing and
whole-helper `VmHWM` samples, source/helper snapshots and counters are in
[`resolver-assembly-2026-12-02.json`](benchmarks/resolver-assembly-2026-12-02.json).

All 28 GCC Release strict-warning tests passed, and the extended benchmark
target built with strict warnings. `resolver` and `deps` also passed under
Clang Debug with ASan/UBSan and leak detection. `git diff --check` passed.

### Filter selected-package conflicts by capability (2026-12-02)

Conflict checks within the selected AUR graph now reuse the hydrated capability
index instead of testing every conflict expression against every selected
package. Only selected packages advertising the relevant name reach the full
version check. Self-conflicts remain excluded, abandoned hydrated candidates
are ignored, and matching candidates retain package-name order for stable
diagnostics. This does not add host/repository conflict checks beyond the
existing native transaction behavior.

Regressions cover an abandoned dependency subtree whose cached metadata matches
a selected package's conflict, unversioned provisions under versioned conflicts,
incompatible provided versions, self-conflicts and actual matching conflict
diagnostics. Conflict expressions are now parsed even in a one-package plan,
so malformed selected conflicts fail consistently instead of being skipped
merely because there is no other package to compare.

The in-memory CPU benchmark exercised 15 fixtures with one discarded pair and
five alternating retained pairs. All graph fingerprints and metadata/provider/
native version-comparison counts agreed. At 1,000 roots:

| Conflict shape | CPU before | CPU after | Peak RSS before | Peak RSS after |
| --- | ---: | ---: | ---: | ---: |
| Absent counterpart | 73.523 ms | 4.593 ms | 14,360 KiB | 14,420 KiB |
| Own provided capability | 139.389 ms | 5.059 ms | 14,880 KiB | 14,856 KiB |
| Selected but incompatible version | 69.260 ms | 4.673 ms | 14,408 KiB | 14,432 KiB |

The last fixture still performs all 1,000 native version comparisons. Literal
and virtual controls without conflicts varied by roughly -5% to +5% across
the tested sizes; no control-workload improvement is claimed. Packages sharing
a capability may still require multiple version checks. These are synthetic
resolver measurements without HTTP or native transactions, not end-to-end
package-operation gains. Samples, source/helper snapshots and counters are in
[`resolver-conflicts-2026-12-02.json`](benchmarks/resolver-conflicts-2026-12-02.json).

All 28 GCC Release strict-warning tests passed, and the extended benchmark
target built with strict warnings. `resolver` and `deps` also passed under
Clang Debug with ASan/UBSan and leak detection. `git diff --check` passed.

### Bound output draining after worker exit (2026-12-02)

After reaping a build worker, the scheduler previously kept draining output
until EOF or a quiet interval. A session-detached background writer could keep
refilling that pipe and prevent the drain from finishing. The remaining drain
now has a byte budget equal to the pipe capacity, with a 1 MiB fallback if the
capacity query fails. Short reads count only the bytes actually received, so
the buffered tail remains recoverable. The read end closes after final fragment
emission. Normal per-turn reads and process-group ownership rules are unchanged.

The deterministic regression confirms leader exit before asking a detached
producer to refill the pipe after every captured line. The producer offers up
to 4,096 refills; the bounded drain returns before exhausting them. The test
then closes its control channel and reaps the detached producer. A negative
control restoring only the old unbounded tail loop fails the refill-budget
assertion, after producer cleanup. Existing tests still preserve complete
normal output, split/final fragments, cancellation and foreground behavior.

All 28 GCC Release strict-warning tests passed. The expanded `scheduler` test
also passed under Clang Debug with ASan/UBSan and leak detection. The final-
source negative control failed exactly at the expected refill-budget assertion.
`git diff --check` passed.

### Keep capture pipes separate from caller standard streams (2026-12-02)

All 13 native capture/feed pipe creation sites now use a shared close-on-exec
factory that places both ends above stdin/stdout/stderr. When callers close
standard streams, pipe allocation can reuse those numbers; subsequent dup2 and
close operations could otherwise close a newly redirected output before exec.
The factory also closes both ends if relocation fails, preserving the caller's
closed streams and errno. Existing scheduler/development-specific relocation
code is consolidated into this shared implementation.

Archive hashing duplicates borrowed input before redirecting stdout, so a
temporary file occupying stdin or stdout remains a stable input source.
Temporary hash inputs close on exec, with the intended stdin duplicate retained.
The PKGBUILD evaluator explicitly retains its private FD 3 metadata channel
when its pipe end already occupies that number. Source-command fork failure
also closes its newly created pipe ends.

The new `process` regression checks normal streams and all seven combinations
of closed streams, descriptor placement/flags, binary text/file hashing and
real tar archive source-receipt publication. A descriptor-limit fixture forces
relocation failure and verifies cleanup without closing the existing stderr.
The real PKGBUILD parser/pkgver regression also exercises all seven closed-
stream combinations. Existing scheduler, review, source, chroot and build tests
cover the migrated consumers.

All 29 tests passed in GCC Release and a fresh full Clang Debug ASan/UBSan
build, both with strict warnings as errors and no skipped tests. Three isolated
negative controls fail when restoring the unsafe receipt reader, borrowed-input
hash redirection or raw pkgver pipe. Compiler flags, complete suite output,
negative-control diagnostics and source hashes are preserved in
[`pipe-io-2026-12-02.txt`](validation/pipe-io-2026-12-02.txt).
`git diff --check` passed. The build capture hook already selects makepkg's
active architecture arrays; that behavior remains covered by the real parser
and build fixtures.

### Reject incomplete command captures and retry interrupted reads (2026-12-02)

Four blocking capture loops previously treated an interrupted `read` like EOF.
The shared read primitive now retries `EINTR`, while metadata/pkgver evaluation,
source commands, packaging checksums and Git review reject other capture errors.
These paths use owned child waiting instead of assuming a zero-initialized
status means success when `waitpid` fails. Reader ownership also closes the
pipe before child cleanup on exception paths. Command signal exits retain
`128 + signal` through the existing child owner.

Failed optional curl header capture now yields an unknown progress total instead
of interpreting partial headers. A failed `pkgver` capture leaves the existing
version unchanged, even when the captured prefix looks like a valid version.

Deterministic linker wrappers exercise metadata and pkgver capture with `EINTR`
before data, `EIO` after data and an unavailable status after the child has
actually been reaped. Faults are restricted to the owning test PID and capture
pipes; production binaries carry no wrapper flags. Negative controls bypassing
the retry, ignoring read failure or treating missing status as success each
fail the corresponding regression.

All 29 tests passed in GCC Release and full Clang Debug ASan/UBSan builds with
strict warnings as errors, leak detection and no skipped tests. Compiler flags,
complete suite output, isolated negative-control diagnostics and source hashes
are preserved in
[`capture-read-2026-12-02.txt`](validation/capture-read-2026-12-02.txt).
`git diff --check` passed.

### Prepare command arguments before fork (2026-12-02)

Source commands, packaging commands, Git review and chroot archive inspection
now prepare argument vectors and path strings in the parent, before creating
pipes or forking. Explicit C++ argument-allocation failures therefore occur
before a child or pipe exists. The child branches retain descriptor cleanup,
checked redirection and `execvp`; argument values, PATH lookup and inherited
environment/working-directory behavior remain unchanged. Source and review
redirection failures now exit before executing the command.

All 29 tests passed in GCC Release and full Clang Debug ASan/UBSan builds with
strict warnings as errors, leak detection and no skips. Existing real-command,
Git review, source, packaging and chroot fixtures exercise these paths.
`git diff --check` passed. No performance improvement is claimed for this
targeted launch change.

### Reject truncated metadata fields (2026-12-02)

The shared NUL-delimited metadata decoder now rejects an unterminated final
field. Previously it discarded that tail, so a complete record followed by a
partial next field could be accepted and applied. Both evaluated PKGBUILD output
and function metadata use this decoder; decoding finishes before metadata is
applied.

The function-metadata regression truncates a following dependency record at every
nonempty incomplete byte boundary. Every case rejects the input and preserves
existing description, dependencies, package names, and variables. Complete prefix
and complete two-record inputs remain accepted. Reverting only the decoder check
makes the new rejection assertion fail, confirming coverage of the original bug.

Validation: all 29 tests passed in GCC Release (23.17 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.97 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Keep source architecture consistent with Bash (2026-12-02)

The Bash evaluator selected architecture-specific source and checksum arrays
using its effective `CARCH`, while C++ appended arrays using `uname`. A foreign
`CARCH` therefore silently lost those selected entries. The evaluator now emits
its effective `CARCH` as scalar metadata, and the decoder uses that recorded
value. Function metadata retains the recorded architecture when it does not
supply a replacement. The nonexecuting content parser uses a literal recipe
`CARCH`, then a nonempty environment `CARCH`, then the host architecture; it
continues to leave shell expressions unevaluated.

Regressions cover environment selection, a literal recipe override, and an
executed command substitution that overrides the environment. Common sources
remain first, active architecture sources and all seven checksum arrays follow,
and inactive architecture arrays stay excluded. A function-metadata merge also
retains the evaluated architecture after the caller changes its environment.
Restoring host-only selection makes the source assertion fail.

Validation: all 29 tests passed in GCC Release (23.17 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.94 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Include architecture-specific dependency metadata (2026-12-02)

Compared the evaluator with the installed makepkg `util/schema.sh`. In addition
to sources and checksums, makepkg permits architecture-specific `depends`,
`makedepends`, `checkdepends`, `optdepends`, `provides`, `conflicts`, `replaces`,
and `options`. Both PKGBUILD parsing paths now append these active-architecture
arrays after their common counterparts. Previously they were ignored, including
required dependencies consumed by build setup.

The Bash protocol now emits an empty-array reset even when an array is unset.
Without that reset, a recipe containing only architecture-specific arrays could
retain its initial content-parser entries and append them a second time during
Bash evaluation. This also ensures Bash's evaluated absence replaces stale array
values inferred from the text.

Extended the architecture regressions to cover every added array under environment
and recipe overrides, inactive-array exclusion, and architecture-only recipes
without common arrays. Isolated negative controls removing dependency appends
or restoring the old unset-array behavior fail the corresponding assertions.

Validation: all 29 tests passed in GCC Release (23.15 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (28.19 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Trust evaluated function presence (2026-12-02)

After Bash evaluation, `has_function()` previously searched raw recipe text when
its function list did not contain a name. A `pkgver()` in a disabled branch or
removed by `unset -f` could therefore be treated as present, causing static-version
recipes to attempt an unavailable dynamic-version function. The same lookup
also informs checkpoint dynamic-version state and artifact reuse eligibility.

File parsing now marks Bash's function list authoritative, including when it is
empty. The evaluator records all live recipe functions before declaring its own
protocol helpers, preserving lookup of custom helpers and functions created with
`eval`. Content-only inspection retains its nonexecuting textual fallback.

Regressions exercise disabled definitions, removed functions, live build hooks,
dynamic and custom functions, helper exclusion, copied metadata, and an empty
function list. Static-version updates succeed without even requiring a source
directory. Restoring textual fallback fails the new absent-`pkgver` assertion.

Validation: all 29 tests passed in GCC Release (23.20 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.27 seconds), with no skips
or sanitizer diagnostics. Both strict-warning builds and `git diff --check`
passed.

### Discard scalar values removed during Bash evaluation (2026-12-02)

File parsing previously overlaid Bash output on the content-parser result. If a
recipe assigned `epoch`, `pkgbase`, `pkgdesc`, `url`, `install`, or `changelog`
and subsequently unset it, the omitted Bash record left the inferred value in
place. This could retain an incorrect package base or version epoch, or refer to
an install script the evaluated recipe no longer selected.

Typed file metadata now starts from a fresh representation and comes entirely
from Bash's output. Raw content and custom variables remain available for
inspection; known scalar variable entries are repopulated from evaluated values.
Empty `pkgbase` and `epoch` reset their optional fields, so package-name fallback
and an unprefixed version work as they do when those values are omitted. Executed
assignments also update the variable view for both optional fields.

Regressions cover unset optional scalars, empty optionals, computed base/epoch,
and retained raw text/custom variables. Restoring the old overlay makes the new
package-base assertion fail. Existing partial function-metadata merge behavior
remains covered by its separate tests.

Validation: all 29 tests passed in GCC Release (23.17 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (28.11 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Validate dynamic versions before adopting them (2026-12-02)

Compared `pkgver()` output handling with the installed makepkg
`lint_pkgbuild/pkgver.sh` and `update_pkgver` implementation. Dynamic versions
now reject colons, hyphens, non-ASCII bytes, forward slashes, and whitespace.
Only trailing newlines are removed, matching Bash command substitution; leading
or trailing spaces are no longer silently repaired. Embedded NUL bytes are also
rejected so downstream C-string consumers cannot observe a truncated version.

The real Bash regression matrix covers valid VCS-style versions, multiple final
newlines, empty output, every ASCII whitespace category, forbidden separators,
UTF-8/non-ASCII bytes, and embedded NUL. Rejection preserves both the previous
version and its variable entry. Restoring the old validator fails the matrix's
rejection assertion.

Validation: all 29 tests passed in GCC Release (23.15 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (28.03 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Isolate function discovery from recipe field splitting (2026-12-02)

A recipe's global `IFS` affected the evaluator's three-field `read` of
`declare -F`. With colon, newline-only, or empty separators, live function names
were lost. This could skip `pkgver()` updates and omit split package functions.
Function enumeration now uses Bash's name-only `compgen -A function` and reads
each complete name with explicit empty `IFS`, before protocol helpers are defined.

Real recipe regressions cover colon, newline-only, and empty `IFS`, checking both
function discovery and split-package sections, then executing `pkgver()` and
verifying the adopted version. Restoring the inherited-IFS reader fails the
function-presence assertion. An initial check of `extdebug` showed that it does
not change this no-argument `declare -F` format; no fix was needed for that option.

Validation: all 29 tests passed in GCC Release (23.18 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (28.07 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Separate recipe logging from dynamic-version output (2026-12-02)

The version evaluator captured the stdout of both sourcing the recipe and running
`pkgver()`. Top-level diagnostics could therefore reject an otherwise valid
version, and a numeric log prefix could silently produce a different valid
version. The installed makepkg implementation captures the function result after
the recipe has been sourced.

The evaluator now sends only `pkgver()` output through its private FD 3 pipe.
Recipe-source stdout and ordinary stderr keep their inherited destinations. The
private descriptor follows the same close-on-exec handling as metadata evaluation,
including when it already occupies FD 3.

Real recipe regressions cover numeric logging and a diagnostic line before the
function definition. Both adopt exactly the function's version. Restoring shared
stdout capture fails the numeric-prefix assertion. Existing closed-standard-stream
and interrupted/failed-read tests continue to cover both capture channels.

Validation: all 29 tests passed in GCC Release (23.17 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (28.04 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Source the selected recipe without PATH lookup (2026-12-02)

Both Bash evaluators changed into the recipe's parent directory but passed its
bare filename to `source`. Bash searches `PATH` for a bare source filename, so a
same-named file elsewhere could supply metadata or version logic instead of the
selected recipe. Changing directory alone did not select the intended file.

Both source commands now use an explicit `./` prefix with the quoted filename.
This bypasses PATH search and also supports recipe filenames beginning with a
hyphen. Relative recipe resources still resolve in the selected recipe directory.

Real recipe tests prepend a shadow directory to PATH and exercise `PKGBUILD`,
a leading-hyphen filename, and a filename containing spaces. Metadata and dynamic
versions come from the intended file; a marker confirms that neither evaluator
executes the shadow recipe. Independently restoring bare-filename sourcing in
each evaluator causes its marker assertion to fail.

Validation: all 29 tests passed in GCC Release (23.15 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.98 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Prepare evaluator filesystem paths before fork (2026-12-02)

Both Bash evaluators now compute the recipe's parent directory and filename
before creating the capture pipe and forking. The child uses those already-owned
paths for `chdir` and the Bash argument. Previously `parent_path()` and
`filename()` constructed filesystem path objects in the child, where allocation
or an exception is undesirable after forking a multithreaded process.

This removes those explicit C++ path allocations from the child and places their
possible failures before pipe ownership begins. It does not claim that the entire
fork/exec path is async-signal-safe; existing environment and exec calls remain.

Validation: both full strict-warning builds passed. All five selected tests
(`pkgbuild`, `process`, `build_pipeline`, `checkpoint`, `chroot`) passed in GCC
Release (6.05 seconds) and Clang Debug with ASan/UBSan and leak detection
(15.47 seconds), with no skips. This includes the existing path-selection,
closed-standard-stream, and capture-failure regressions. `git diff --check`
passed. The full 29-test suites were not rerun for this path-preparation-only
change.

### Preserve repository registration after a short write (2026-12-02)

The local repository registry writer previously checked only that its temporary
file opened. Buffered write or close failure still led to renaming that file over
the registry and returning success. A storage error could therefore discard
existing registrations even though the temporary-file scheme appeared atomic.

Saving now explicitly closes the stream and checks its state before renaming.
A failed write removes the incomplete temporary file, returns the existing command
error status, and leaves the published registry unchanged. This checks write
completion; it does not add power-loss durability guarantees.

The regression forks an isolated process with a 16-byte `RLIMIT_FSIZE` and ignored
`SIGXFSZ`, forcing an actual partial file write. It verifies failure status,
byte-for-byte preservation of the old registry, temporary-file cleanup, and a
successful retry after the limit no longer applies. Removing the stream check
makes the failed-save status assertion fail.

Validation: all 29 tests passed in GCC Release (23.20 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.38 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Drop stale signatures when replacing repository archives (2026-12-02)

Adding an unsigned archive over a same-named signed repository archive previously
left the old `.sig` beside the new bytes. The later `repo-add` invocation could
therefore see a detached signature belonging to the previous archive. After an
external archive is copied successfully, an absent incoming signature now removes
the destination's stale signature. Signed replacements still copy their incoming
signature, and adding a file already in the repository preserves its signature.

The repository test uses a `repo-add` observer executable to record the exact
archive and optional signature presented to the tool. It covers an initial signed
archive, unsigned replacement, signed replacement, and an archive already in the
repository, including an incoming path containing spaces and an apostrophe.
Removing stale-signature cleanup makes the unsigned-replacement assertion fail.
This exercises file pairing and argument transport, not cryptographic validation
or a transaction across multiple file copies.

Validation: all 29 tests passed in GCC Release (23.18 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.35 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Discover executable tools without a shell (2026-12-02)

Tool lookup previously spawned a shell and `which`, then read at most 255 path
bytes. A valid executable in a longer directory path was returned as a truncated,
unusable filename. Discovery also depended on an unrelated external utility.

Lookup now walks PATH entries directly and returns the first regular executable
file, following symlinks and skipping inaccessible or non-executable candidates.
Empty entries mean the current directory, explicit paths bypass the search, and
an unset PATH uses the platform's `_CS_PATH` default. Tool names are treated
literally, without shell parsing. This removes the shell/which launch per lookup; repeated-call measurements are
recorded below.

Filesystem regressions cover paths longer than 256 bytes, discovery with no
`which` in PATH, candidate order, directories and non-executable files, working
and broken symlinks, empty/leading/trailing PATH entries, explicit paths, literal
spaces, invalid empty/NUL names, and the unset-PATH default. Restoring the original
lookup fails the long-path assertion.

Validation: all 29 tests passed in GCC Release (23.17 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.34 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Report repository tool signal failures (2026-12-02)

The repository runner applied `WEXITSTATUS` to `system()` results without checking
`WIFEXITED`. A real self-terminating tool probe produced raw status 15, for which
that unchecked macro yielded zero. Repository operations could therefore report
success after their tool was killed by a signal.

Repository commands now prepare their complete argument vector in the parent,
launch the discovered executable with `fork`/`execvp`, and wait through the shared
owned-child helper. Normal exit codes are retained, signaled exits map to
`128 + signal`, and wait failures return an error. There is no command-string
quoting layer; `execvp` retains its executable-script fallback behavior.

Real observer tools exercise exit code 37, SIGTERM (143), and SIGINT (130) for
both add and remove actions. Existing file-pairing tests continue to exercise
arguments containing spaces and an apostrophe. Restoring the old runner fails
the signal-status assertion.

Validation: all 29 tests passed in GCC Release (23.15 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.30 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Refuse registry updates after invalid input (2026-12-02)

Registry loading previously skipped malformed lines, overwrote duplicate names,
and treated an unopened stream like an empty registry. A later save could publish
only the surviving entries and silently lose registration data.

Loading now distinguishes a missing registry from inspection/open/read failures,
requires a regular file target, validates every nonblank record and nonempty
path, rejects duplicate names and embedded NULs, and reports the offending line.
No command sees the staged map until the complete input passes. Dangling registry
symlinks are errors rather than permission to replace the link with a fresh file.
New registrations reject newline/NUL directory names before creating directories,
because this line-based format cannot represent them. Existing blank lines and
a final record without a newline remain accepted.

Regressions verify invalid names, missing delimiters, empty paths, duplicate names,
NUL paths, directory and dangling-symlink registries, blank lines, final records
without newlines, and rejected unrepresentable registration paths. Listing, creating, and deleting
reject malformed snapshots without changing their bytes or creating a new
repository directory. Restoring the old loader fails the malformed-input test.

Validation: all 29 tests passed in GCC Release (23.15 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.41 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Serialize registration changes across processes (2026-12-02)

Atomic registry renames did not protect read/modify/write operations: two writers
could read the same snapshot, collide on the temporary filename, or publish a
snapshot missing the other's changes. Create and delete now take an exclusive
advisory `flock` before loading and hold it through saving. The separate stable
`.lock` inode remains valid when the registry is replaced by rename. Descriptor
ownership releases the lock on returns and exceptions, acquisition retries EINTR,
and close-on-exec prevents descriptor leakage. The lock descriptor is moved above
standard streams when necessary, preserving closed stdin/stdout/stderr.

Only registration mutations take this lock. List reads complete renamed snapshots;
archive/database tool execution continues to use its own existing behavior.
Serialization applies to cooperating writers using this registry lock.

The real contention regression holds the lock in the parent, observes two child
writers reaching the blocking lock call, and then releases them. Both concurrent
creations survive; concurrent removals both apply. A test-only linker wrapper
injects one EINTR and supplies observation handshakes before real `flock` calls,
without sleeps or a timing-based race. Seven closed-standard-stream combinations
verify descriptor placement at acquisition. Existing failed-load/write cases also
verify that later operations can reacquire the lock. Negative controls removing
serialization or descriptor relocation fail their respective assertions. The
wrapper is absent from production link commands.

Validation: all 29 tests passed in GCC Release (23.20 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.76 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Measure repeated native tool lookup (2026-12-02)

Added the optional `benchmark_tool_lookup` target. It resolves GCC, Clang, mold,
llvm-config, and a missing tool repeatedly under the same inherited PATH, records
resolved paths and a result fingerprint, and excludes initial resolution from the
timed loop. It is excluded from normal builds and does not launch the discovered
tools.

Five alternating before/after pairs, each containing 250 timed lookups, produced
matching resolved paths, found counts, and fingerprints. The median per lookup
was 746.13 microseconds for the former shell/which implementation and 7.12
microseconds for direct lookup, about 104.8 times faster on this machine. These
are warm repeated-helper timings, including result fingerprinting, rather than
full CLI startup or network-operation timings.

The [raw measurement artifact](benchmarks/tool-lookup-2026-12-02.json) records
all pairs, order, compiler and flags, source hashes, both function implementations,
resolved tools, and benchmark limitations. The baseline differs only by restoring
`find_tool` from the recorded HEAD. Reproduce the current measurement with
`cmake --build build-loop --target benchmark_tool_lookup`, followed by
`build-loop/benchmark_tool_lookup 50`.

Validation: the optional benchmark built with strict warnings in GCC Release and
Clang Debug ASan/UBSan configurations. Both builds agreed on a ten-lookup smoke
run; seven invalid argument forms returned status 2 in each build, with no
sanitizer diagnostics. `git diff --check` passed. No production code changed in
this measurement iteration; the full 29-test suites were not rerun.

### Validate complete external artifact checksum records (2026-12-02)

External artifact hashing already rejected read errors and unsuccessful checksum commands,
but accepted any output beginning with 64 lowercase hexadecimal digits and a
space. A missing terminator, wrong filename or stdin marker, or additional records
could therefore be accepted as a cache fingerprint.

The parser now requires exactly the binary checksum record requested from
`sha256sum`: file hashes include the exact filename and NUL terminator selected
by `--zero`, while stdin hashes include the binary marker, `-`, and newline.
The digest must still be lowercase hexadecimal and the command must succeed.

A real file with newline/backslash characters verifies unescaped filename
handling. A checksum-command fixture exercises complete file/stdin records,
truncated records, extra output, wrong markers and names, invalid hexadecimal,
and nonzero command exits in both input modes. Restoring prefix-only validation
fails the rejection matrix. Existing real hashing, source receipts, and all closed
standard-stream combinations continue to pass.

Validation: all 29 tests passed in GCC Release (23.17 seconds) and Clang Debug
with AddressSanitizer/UndefinedBehaviorSanitizer (27.76 seconds), with no skips.
Both strict-warning builds and `git diff --check` passed.

### Hash artifact inputs natively when OpenSSL is enabled (2026-12-02)

OpenSSL-enabled builds now use its EVP SHA-256 implementation for the shared
artifact digest APIs. Text hashes consume the existing bytes directly, avoiding
both a temporary file and a checksum subprocess. File hashes stream through a
64 KiB buffer with interrupted-read retry, explicit read-error rejection, and
close-on-exec descriptor ownership. Every EVP operation is checked, and digests
retain the same 64-character lowercase hexadecimal representation.

The existing `PACMKR_USE_OPENSSL=OFF` configuration keeps the validated external
checksum implementation, without adding a direct OpenSSL dependency to that
configuration. Cache fingerprint material and tool lists are unchanged.

Tests check standard empty, `abc`, and million-`a` vectors, a binary NUL-containing
payload, and a 65,537-byte binary input crossing the file buffer boundary. Golden
binary values were cross-checked with Python hashlib and the real checksum tool.
Both text and file APIs match those values in native and fallback builds. Missing,
directory, and embedded-NUL paths reject. Existing unusual-filename, closed-stream,
source-receipt, and checkpoint coverage continues to pass.

Native-only tests prove that a fake checksum executable is not invoked, hashing
works with an empty PATH, and text hashing works under descriptor exhaustion.
Forcing the external implementation into that native-only resource test fails
as expected. The fallback build still runs the malformed checksum-record matrix.

Validation: all 29 tests passed in GCC Release (23.15 seconds) and Clang Debug
ASan/UBSan (23.16 seconds), with no skips. A fresh strict-warning GCC Release
OpenSSL-disabled build passed `process`, `build_pipeline`, and `checkpoint`
(three tests, 5.74 seconds). Its target flags omit the OpenSSL macro and its link
command has no direct libssl/libcrypto entries. `git diff --check` passed.
Per-input API measurements are recorded below.

### Measure native artifact hashing (2026-12-02)

Added the optional `benchmark_hash` target for text and file digest APIs. It
checks every digest, records the first observed call separately, and measures
repeated warm calls after input preparation. Five alternating pairs for each
mode and size compare identical strict-warning GCC Release flags, with OpenSSL
enabled for EVP and disabled for the validated checksum-command fallback. All
results and fingerprints agree with each other and Python hashlib for the fixed
binary byte pattern.

Median warm-call times on this machine:

| Input | Text: external → native (ms) | File: external → native (ms) |
| --- | ---: | ---: |
| 1 KiB | 0.720 → 0.00054 | 0.762 → 0.00111 |
| 1 MiB | 1.490 → 0.378 | 1.265 → 0.418 |
| 16 MiB | 11.546 → 6.008 | 8.399 → 6.867 |

For 1 MiB inputs this is 3.94 times faster for text and 3.03 times faster for
files. Gains narrow as input size grows. First-call costs differ substantially
from warm small-input results: for 1 KiB text the median is 0.886 → 0.441 ms;
for 1 KiB files it is 0.871 → 0.438 ms. These are API timings, excluding process
startup and data preparation; file data is already in the filesystem cache.

The [raw artifact](benchmarks/artifact-hash-2026-12-02.json) records all 40 pairs,
including empty inputs, first-call timings, repetitions, compiler/flags/defines,
tool versions, source hashes, digests, and limitations. Reproduce a current case
with `cmake --build build-loop --target benchmark_hash`, then
`build-loop/benchmark_hash file 1048576 20`. The OpenSSL-disabled build runs the
same helper for comparison. No full CLI or build speedup is inferred.

Validation: the helper built with strict warnings in Release, ASan/UBSan, and
OpenSSL-disabled configurations. Each passed four golden-data smoke cases and
nine invalid argument forms, with no sanitizer diagnostics. `git diff --check`
passed. This measurement iteration changes no production behavior; full suites
were not rerun.

### Share checksums with package provenance metadata (2026-12-02)

The native `Package::write_buildinfo()` helper had a separate `sha256sum` parser that took the
first whitespace-delimited token. GNU checksum output prefixes that token with a
backslash when the filename needs escaping, so a recipe filename containing a
newline or backslash produced an invalid 65-character `pkgbuild_sha256sum` field.

Moved the native/fallback digest implementation into the core checksum module,
exposing only file and text SHA-256 functions. Package metadata now uses that
shared module. Existing artifact-cache digest entry points remain forwarding
wrappers, preserving their interface and the established native/fallback behavior.
This also removes the second, weaker checksum parser from package generation.

The regression writes `.BUILDINFO` for the existing newline/backslash filename
fixture and checks its digest field against the exact known binary-payload hash.
It also checks the new core APIs against the retained artifact-cache entry points.
Restoring the former package parser fails the `.BUILDINFO` field assertion.

Validation: all 29 tests passed in strict-warning GCC Release and Clang Debug
ASan/UBSan builds (23.17 seconds each), with no skips. The OpenSSL-disabled
`process`, `build_pipeline`, and `checkpoint` tests also passed (three tests,
6.19 seconds). Existing SHA-256 vectors, malformed fallback records, closed
streams, and descriptor-exhaustion cases remain covered. `git diff --check`
passed.

### Preserve BUILDINFO when recipe hashing fails (2026-12-02)

`write_buildinfo()` opened its output with truncation before computing the recipe
digest. An unreadable or missing recipe therefore left a partial metadata file,
overwriting any previously complete `.BUILDINFO` even though the operation
reported failure.

Recipe hashing now finishes before opening the metadata output. Regressions check
that a missing recipe both preserves an existing metadata file byte for byte and
creates no new metadata file in a fresh package directory. Restoring the former
ordering fails the preservation assertion.

Validation: strict-warning builds passed. The three relevant tests (`process`,
`build_pipeline`, `checkpoint`) passed in GCC Release (1.28 seconds), Clang Debug
ASan/UBSan (2.52 seconds), and OpenSSL-disabled GCC Release (5.62 seconds), without
skips. `git diff --check` passed. The full suites were not rerun for this localized
ordering change.

### Report incomplete native package metadata writes (2026-12-02)

The native `Package` metadata helpers previously checked only that output files
opened. `.PKGINFO` ignored close failure, and `.BUILDINFO` relied on destructor
flushing without checking the stream. Buffered write errors could therefore return
success with partial metadata. Both helpers now explicitly close their streams
and throw a package error if writing or closing failed.

These public helpers are exercised directly by tests; current production CLI
archive packaging delegates to makepkg. This is a helper-API correctness fix,
not a claimed change to makepkg's metadata handling.

The regression forks isolated writers with a 16-byte `RLIMIT_FSIZE` and ignored
`SIGXFSZ`, verifies a real 16-byte partial file for each metadata type, and requires
an error. Repeating the write without that limit succeeds. Independently removing
each stream check fails its respective regression.

Validation: strict-warning builds passed. `process`, `build_pipeline`, and
`checkpoint` passed in GCC Release (three tests, 1.28 seconds), Clang Debug
ASan/UBSan (three tests, 2.56 seconds), and OpenSSL-disabled GCC Release (three
tests, 5.47 seconds), without skips. `git diff --check` passed. Full suites were
not rerun for this localized error-reporting change.

### Publish artifact manifests after checked I/O (2026-12-02)

The active build-cache writer checked stream flushing before close, but ignored
close failure before renaming its temporary file. It also reused a predictable
PID-based staging path. The CLI calls this writer after a successful build and
warns when it returns false.

Manifest saves now create an exclusive, user-private, close-on-exec staging file
with `mkostemp` in the destination directory. A write loop retries EINTR, handles
short writes, and rejects errors or zero progress. Checked close happens before
rename publication; descriptor ownership is released first to prevent a second
close after a reported close error. Failed saves attempt to unlink only the
staging file actually created. Embedded-NUL manifest paths reject before I/O.

The pipeline test injects interrupted writes, a real 17-byte partial write,
a subsequent write error, zero progress, and a late close error after closing the
actual descriptor. Failures preserve an existing manifest byte for byte and leave
it usable; interrupted/short successful writes publish a complete replacement.
Checks cover exactly-once descriptor closure and close-on-exec flags. A preexisting
predictable temporary-path symlink and its target stay untouched. Independently
ignoring close errors or restoring predictable staging fails the new assertions.
Fault wrappers are absent from production link commands.

Validation: all 29 tests passed in strict-warning GCC Release and Clang Debug
ASan/UBSan builds (23.17 seconds each), without skips. OpenSSL-disabled `process`,
`build_pipeline`, and `checkpoint` also passed (three tests, 6.19 seconds).
`git diff --check` passed.

### Check checkpoint close before publication (2026-12-02)

Checkpoint saves already retried partial/interrupted writes and synced file and
directory data, but renamed the staged file while it was still owned by a
descriptor whose eventual close status was ignored. Temporary descriptors also
lacked close-on-exec.

Staging now uses `mkostemp` with close-on-exec. After file sync, a checked close
releases descriptor ownership before rename, so a reported close error preserves
the previous checkpoint. Successful publication retains the existing parent
directory sync. Cleanup uses the existing template string directly, avoiding
another allocation after temporary-file creation.

The checkpoint regression observes real sync/close calls and injects an EIO after
closing the actual output descriptor. The previous checkpoint stays byte-for-byte
unchanged, readable, and digest-valid; no staging file remains. A successful save
updates the phase and syncs the parent directory. Both paths check close-on-exec
and exactly-once output closure. Negative controls ignoring close failure or
restoring inheritable staging fail their respective assertions. Observer wrappers
are limited to the checkpoint test executable in every build configuration.

Validation: all 29 tests passed in strict-warning GCC Release (23.17 seconds) and
Clang Debug ASan/UBSan (23.18 seconds), without skips. OpenSSL-disabled `process`,
`build_pipeline`, and `checkpoint` passed as well (three tests, 6.54 seconds).
`git diff --check` passed.

### Invalidate tracking for unusable source receipts (2026-12-02)

After successful installation, source-receipt loading could retain an old tracked
revision when `sources` was null or empty: no replacement record was queued.
A non-array object containing revision-shaped values could also be accepted.
Conflicting worktree commits for the same URL/ref were not detected, despite the
tracking map being able to store only one commit for that pair.

Installation now requires a nonempty source array, validates every revision,
rejects conflicting commits for an identical URL/ref, and deduplicates identical
revisions. Invalid receipts follow the existing unknown-revision path, clearing
prior tracking for that package while preserving unrelated packages. Valid source
arrays continue to advance tracking after archive hash/name verification.

The regression uses an isolated XDG state directory and a real archive. It checks
null/empty arrays and objects, revision-shaped objects, conflicting duplicate
heads, valid capture advancement, identical duplicates, and unrelated-state
preservation. Restoring the previous empty-source handling or removing conflict
validation fails the respective unknown-tracking assertion. No network lookup is
needed by the regression.

Validation: all 29 tests passed in strict-warning GCC Release and Clang Debug
ASan/UBSan builds (23.17 seconds each), without skips. OpenSSL-disabled `process`,
`build_pipeline`, and `checkpoint` passed too (three tests, 6.50 seconds).
`git diff --check` passed.

### Share checked private-file persistence with revision tracking (2026-12-02)

Post-install tracking errors already produce a warning without changing the
successful package-transaction status. The underlying revision-state writer,
however, ignored close failures and used a predictable staging filename.

Extracted the checked byte writer into the core `atomic_file::write_private`
module and reused it for artifact manifests and development-package state. It
uses exclusive mode-0600, close-on-exec staging, retries interrupted writes,
handles short writes, rejects zero progress, checks close before rename, and
cleans up failed staging. Callers retain their own locking and error policies:
artifact caching returns false, while revision tracking reports a source error.
The existing state lock and file format are retained. Checkpoints keep their
separate file/directory fsync protocol.

An isolated tracking-state regression reuses the real I/O fault shims to verify
partial/error, zero-progress, and close failures preserve the prior state and
leave no staging file. Interrupted and short successful writes produce readable
updated tracking. It checks owner-only permissions, close-on-exec, and exactly
one output close. Existing artifact-manifest fault and symlink cases also pass
through the shared implementation. Negative controls ignoring checked close or
swallowing tracking-save errors fail their respective consumer assertions.

Validation: all 29 tests passed in strict-warning GCC Release and Clang Debug
ASan/UBSan builds (23.20 seconds each), without skips. OpenSSL-disabled `process`,
`build_pipeline`, and `checkpoint` passed too (three tests, 6.51 seconds).
`git diff --check` passed.

### Use exclusive staging for the repository registry (2026-12-02)

The registry's existing lock serialized cooperating writers, but saving still
opened a fixed `.tmp` path with truncation. A preexisting symlink there could
redirect writes into another file and then replace the registry with that link.

Registry serialization now uses the shared checked private-file writer. Exclusive
staging avoids the fixed path, preserves the existing locking and TSV format,
checks writes and close, cleans up failed staging, and publishes owner-only
registry files. The standalone `pacmkr-repo` target compiles the small core writer
directly, keeping its existing lightweight dependency set.

The regression leaves a stale `.tmp` symlink pointing at a sentinel file and
verifies that create/delete updates preserve both. It also checks owner-only
permissions and staging cleanup after the real partial-write test. Existing
concurrency, closed-stream, parser-validation, archive/signature, and exit-status
regressions remain active. Restoring fixed-path staging fails the symlink test.

Validation: all 29 tests passed in strict-warning GCC Release (23.18 seconds) and
Clang Debug ASan/UBSan (23.17 seconds), without skips. Four OpenSSL-disabled tests
(`local_repo`, `process`, `build_pipeline`, `checkpoint`) passed in 6.47 seconds.
The actual standalone CLI passed create/list/delete, private-mode, and stale-link
checks in all three configurations. `git diff --check` passed.

## Preserve AUR snapshots when persistence fails (2026-12-02)

The metadata snapshot and content-addressed name catalog now use the shared
private atomic writer. Both previously used a predictable PID staging path and
renamed it after an unchecked stream close. Exclusive staging, checked writes
and close, and replacement only after success preserve the previous file on I/O
failure. New snapshots are owner-readable and writable only. Serialization and
catalog signatures remain unchanged; this does not add an fsync guarantee.

The resolver regression now imposes a real 16-byte file-size limit during a
forced refresh instead of blocking a particular temporary filename. It verifies
that successful RPC answers remain fresh in memory, the previous disk snapshot
survives, and a later refresh persists successfully after the limit is removed.
The metadata regression also leaves a stale PID temporary symlink beside the
cache and verifies that its target remains unchanged, the cache stays a regular
private file, and the new entry survives reload. A negative-control build using
the old predictable writer fails that symlink-preservation assertion.

Validation: all 29 release tests and five affected OpenSSL-disabled tests passed.
The first sanitizer suite passed 28 tests and failed the existing Git cancellation
fixture's child-status assertion, without a sanitizer diagnostic. That test then
passed ten consecutive isolated runs, and the full sanitizer recheck passed all
29 tests. The intermittent child-status failure remains unexplained.

## Strengthen the Git cancellation fixture (2026-12-02)

The intermittent `aur_git` child-status failure from the preceding iteration
could not be reproduced in 1,100 diagnostic runs (500 serial, then four parallel
workers running 150 each). Its original cause remains unproven.

The fixture now executes a native helper with a child instead of a shell waiting
for `sleep`. Both processes inherit ignored SIGINT/SIGTERM dispositions before
the readiness file is published, and neither exits naturally or reaps the other.
The test requires both adopted children to have died from SIGKILL, preserving the
partial-checkout and staging-cleanup assertions. This strengthens the previous
any-signal assertion without relying on shell wait behavior. The final reap loop
retries EINTR and prints the wait error or unexpected status before asserting.
Production cancellation behavior is unchanged.

Validation: 100 consecutive `aur_git` runs passed in each of the strict release
and ASan/UBSan builds. Both full suites passed all 29 tests (23.16 s release,
23.17 s sanitizer). A separate link-time fault-injection control returned EINTR
on the first adopted-child reap: the current test passed, while a variant with
the retry removed aborted at the reap assertion. `git diff --check` passed.

## Prepare Git checkout arguments before fork (2026-12-02)

The AUR checkout helper now builds and reserves its argument-pointer vector in
the parent. Previously its forked child allocated the vector before `execvp`,
which could enter allocator state inherited from another thread. Argument storage
stays alive until the owned child is reaped; PATH lookup, shell-script fallback,
exit-status handling, and inherited process-group behavior remain unchanged.
This removes the helper's explicit child-side C++ allocation, not every possible
post-fork hazard in the scheduler's C++ worker model.

The Git test uses test-only linker wrappers for fork and scalar C++ allocation.
During a direct checkout, a child-side allocation exits with status 94 before it
can use the allocator. The production binary has no wrappers. A negative-control
build with argument-vector construction restored to the child aborts during the
first checkout, confirming that the regression check detects the original path.

Validation: strict release, ASan/UBSan, and OpenSSL-disabled builds each passed
20 consecutive `aur_git` runs, including real clone/update, split-base reuse,
parallel fetch, failure preservation, and process-group cancellation cases.
Both rebuilt full suites passed all 29 tests (23.17 s each); `git diff --check`
passed.

## Isolate chroot archive publication staging (2026-12-02)

Chroot archive publication previously copied with overwrite enabled into a
predictable PID temporary path. A stale symlink at that path redirected the
copy into another file; the later unsafe-output check rejected publication only
after the target had already been overwritten. The copy now takes place inside
an exclusively created mode-0700 staging directory beside the destination. Its
new archive path cannot alias an existing temporary file, and rename still
replaces the destination only after the copy succeeds. The standard file copy
retains source archive permissions. Cleanup unlinks only the staged archive and
removes the owned directory, including on partial-copy failure.

The chroot integration test directly publishes a real archive beside a stale
PID temporary symlink, verifies that the symlink and its target remain untouched,
and compares the published bytes and permissions with the source. A replacement
archive with different valid metadata is then published under a 16-byte file-size
limit. The test requires a copy failure and checks that the previous archive and
manifest are unchanged and no staging directory remains. A negative-control
build using the old copy helper overwrote the symlink target before aborting at
the existing unsafe-output check, confirming the original failure mode.

Validation: both rebuilt full release and ASan/UBSan suites passed all 29 tests
(23.18 s and 23.17 s). After tightening the partial-copy assertion, the chroot
test passed again in release, sanitizer, and OpenSSL-disabled builds, without
skips. `git diff --check` passed. This preserves per-file replacement semantics;
it does not introduce a transaction across multiple split-package archives or
an fsync guarantee.

## Check chroot result-manifest completion (2026-12-02)

The chroot result manifest now uses the shared private atomic writer. Previously,
its exclusive but predictable PID staging file rejected stale temporary paths,
left failed writes behind, and ignored close errors before rename. The new path
uses fresh exclusive staging, checks close before replacement, cleans up failed
staging, and retains mode 0600. The manifest format and archive hash validation
are unchanged. Other chroot configuration writes still use their existing
exclusive-create helper.

A test-only, PID-scoped write/close wrapper identifies the manifest's JSON write
and reports EIO after actually closing its descriptor. Publication must throw,
preserve the previous manifest bytes, and leave no temporary manifest. Because
archive replacement precedes the manifest, the test also requires the installer
to reject the previous manifest against the changed archive. A retry beside a
stale PID temporary symlink then succeeds, preserves the symlink target, creates
a private regular manifest, and passes the installer's archive-hash validation.
A negative-control build restoring the old manifest writer incorrectly reports
success after the injected close error and fails the expected-error assertion.

Validation: the chroot integration test passed without skips in strict release,
ASan/UBSan, and OpenSSL-disabled builds. Both rebuilt full suites passed all 29
tests (23.19 s release, 23.17 s sanitizer); `git diff --check` passed.
This is per-file atomic replacement, not a transaction over all archive files and
the manifest, and it adds no fsync guarantee.

## Validate all chroot outputs before publication (2026-12-02)

Chroot publication now inspects the complete archive set and verifies every
required split-package name before copying files or removing old signatures.
Previously validation and publication were interleaved, so a valid early archive
could replace the previous build before a later malformed or duplicate archive,
or a missing required output, caused failure. The second pass publishes only
after the existing package-name, version, base, uniqueness, and completeness
checks all succeed. Each archive is inspected once, as before; optional base-debug
outputs remain supported.

The integration test uses replacement archive bytes different from the previous
successful build and retains its signature. It checks three failures: a missing
split output, a later archive duplicating the first package's metadata, and a
corrupt later archive. Every case must preserve the previous archive, signature,
and manifest. A negative-control build restoring interleaved publication changes
the archive before detecting the missing split output and fails the preservation
assertion.

Validation: the chroot integration test passed without skips in strict release,
ASan/UBSan, and OpenSSL-disabled builds. Both rebuilt full suites passed all
29 tests; `git diff --check` passed.
This prevents changes on validation failure; later copy, signing, or manifest I/O
failures still have per-file replacement semantics rather than a multi-file
transaction.

## Sign staged chroot archives before replacement (2026-12-02)

Chroot signing now completes on a staged archive before replacing the published
archive or signature. Previously the archive was replaced first, and GPG wrote
directly to its final `.sig` path: a failed command could truncate an existing
signature or follow a signature symlink. Signatures now use a fresh private
staging directory and must be nonempty regular files, without symlinks, after a
successful GPG exit. Only then are the archive and signature renamed into place.
The signing argument vector is also prepared before fork. A shared internal
staging owner handles archive/signature cleanup and preserves the existing
archive-copy permission behavior.

The integration fixture now writes partial output before a simulated GPG failure.
With replacement archive bytes different from the previous build, failed signing,
success with empty output, and success without output must all preserve the old
archive, signature, and manifest. The old result remains usable by the installer's
hash validation. A successful retry replaces a final signature symlink without
changing its target. Each failure also checks that staging directories disappear.
Separate negative controls restore direct GPG output and signing after archive
replacement; they fail the signature- and archive-preservation assertions,
respectively.

Validation: the chroot test passed without skips in strict release, ASan/UBSan,
and OpenSSL-disabled builds. Both rebuilt full suites passed all 29 tests
(23.19 s release, 23.16 s sanitizer); `git diff --check` passed. The
signer fixture exercises publication and command failure semantics, not real
cryptographic verification. Archive/signature renames are still separate
operations, and publication across multiple archives is not transactional.

## Keep chroot staging names independent of archive length (2026-12-02)

Chroot staging directories now use the short sibling basename
`.pacmkr-stage-XXXXXX` instead of appending a suffix to the destination filename.
Appending the suffix rejected otherwise valid archive names near the filesystem's
NAME_MAX limit. Exclusive private directory creation and same-directory rename
semantics remain unchanged for archive copies and GPG signature staging.

The integration test queries the destination filesystem's name limit, publishes
a real archive whose filename leaves exactly four bytes for `.sig`, and checks
the resulting archive, signature, installer hash validation, and staging cleanup.
A negative-control build restoring the destination-derived staging name aborts
with ENAMETOOLONG on that valid boundary case.

Validation: full strict release and sanitizer builds passed. The focused chroot
integration test passed without skips in release, ASan/UBSan, and OpenSSL-disabled
builds (0.33 s, 0.64 s, 1.20 s), including the existing copy, signing, manifest,
and split-output failure regressions. `git diff --check` passed. The full test
suite was not rerun for this staging-name change.

## Support maximum-length names in the shared atomic writer (2026-12-02)

The shared private atomic writer now creates a short sibling temporary file
named `.pacmkr-tmp-XXXXXX`. Appending a staging suffix to the destination name
previously rejected valid names at the filesystem's NAME_MAX limit. Exclusive
creation, mode 0600, close-on-exec descriptors, checked writes and close, cleanup,
and same-directory replacement semantics remain unchanged.

The process regression queries the filesystem limit and creates then replaces
a private binary file with a basename exactly that long. It checks content,
permissions, and the absence of leftover temporary files. Existing repository
registry and chroot manifest failure tests now also check the new staging-name
prefix; artifact-manifest and source-tracking tests already enumerate all allowed
files. A negative-control build restoring destination-derived temporary names
aborts with ENAMETOOLONG at the new boundary case.

Validation: all 29 release tests (23.21 s), all 29 ASan/UBSan tests (23.19 s),
and seven affected OpenSSL-disabled tests (1.30 s) passed without skips. Strict
builds and `git diff --check` passed.

## Check and clean up chroot configuration writes (2026-12-02)

The exclusive-create chroot configuration writer now checks close and unlinks
its newly created file on write or close failure. Previously a late close error
was ignored, while a partial write left a truncated configuration at a path that
later exclusive creation would reject. Existing files and symlinks still fail
at open before cleanup is armed; their contents and targets remain untouched.
Descriptor ownership is released before checked close so an error cannot cause
a second close of a reused descriptor.

The chroot test's PID-scoped I/O wrapper now covers configuration text as well
as manifest JSON. It writes eight real configuration bytes before injecting EIO,
and separately injects EIO after actually closing a complete configuration.
Both failures must be reported and leave no configuration file. After clearing
the existing fresh-product-directory reservation, preparation at the same log
path succeeds with a complete private configuration. Further attempts against
the existing file or a symlink fail without replacing either. Two negative
controls restoring the old helper respectively ignore the close error and leave
the partial file, failing the corresponding assertions.

Validation: full strict release and sanitizer builds passed. The focused chroot
integration test passed without skips in release, ASan/UBSan, and OpenSSL-disabled
builds (0.34 s, 0.65 s, 1.21 s). `git diff --check` passed. The full test suite was
not rerun for this configuration-writer change.

## Publish source-capture hooks atomically (2026-12-02)

The source-provenance hook writer now uses the shared private atomic writer,
checking writes and close before replacement. It previously truncated the
requested path directly and checked flush but not close. The change applies to
both native makepkg-library overlays and chroot hooks; hooks are sourced by the
build user and now receive mode 0600 directly.

This also fixes a reserved-name collision in makepkg overlays. Overlay creation
links existing library hooks before writing `zz-pacmkr-sources.sh`; if the library
already contained that name, the previous writer followed the link and overwrote
the original library file. Atomic replacement now replaces only the overlay
symlink. A regression verifies that the original remains unchanged, the overlay
hook becomes a regular file, and unrelated overlay links are retained. A negative
control restoring the previous writer overwrites the original and fails that
preservation assertion.

PID-scoped I/O tests exercise a real partial write followed by EIO, a zero-byte
write, and a late close error. Each failure must throw, preserve the previous
complete hook, and remove staging. Interrupted and short successful writes must
produce the complete hook with private permissions and close-on-exec descriptors.

Validation: strict builds passed; all 29 release tests (23.17 s), all 29 ASan/UBSan
tests (23.16 s), and three affected OpenSSL-disabled tests (1.30 s) passed without
skips. `git diff --check` passed. Source-receipt sidecar serialization remains a
separate path; this change covers writing the capture hook itself.

## Invalidate failed source captures and preserve setup failures (2026-12-02)

The Bash source-capture hook now removes the previous snapshot for its current
phase before enumeration or Git lookup, and stops when source enumeration fails.
Previously a failed Git lookup removed only its temporary file, leaving an older
complete snapshot at the final path. Matching old start/end snapshots could then
be mistaken for a fresh capture. Publication now sees the missing failed phase,
declines the receipt, and invalidates any previous archive sidecar.

For libmakepkg's readonly hook list, the wrapper around `prepare_buildenv` now
returns the original setup function's failure before running source capture.
Previously a successful capture could mask that setup error.

Bash integration tests generate matching nonempty Git snapshots and successfully
publish a receipt, then inject Git or enumeration failures at both start and end.
Each failure must return nonzero, remove its old phase snapshot, make publication
fail, and leave no archive receipt. A separate readonly-wrapper test requires the
original setup exit status 37 to survive. Negative controls restoring the masked
setup status and stale snapshot retention fail their corresponding assertions.

Validation: strict builds passed; all 29 release tests (23.19 s), all 29 ASan/UBSan
tests (23.16 s), and three affected OpenSSL-disabled tests (1.33 s) passed without
skips. `git diff --check` passed.

## Use exclusive temporary snapshots in the Bash capture hook (2026-12-02)

The source-capture hook now obtains a private temporary file with mktemp instead
of redirecting into a predictable PID filename. The previous redirection followed
stale temporary symlinks and could overwrite their targets. Failed writes and
renames now remove the owned temporary file; rename uses GNU mv's no-target-directory
mode so the final path is treated as a file. Explicit clobber redirection applies
only to the newly created private file and preserves operation when a recipe has
enabled Bash's noclobber option.

Integration tests plant PID temporary symlinks during both capture phases and
verify their targets and links survive, completed snapshots are private regular
files, and valid snapshots still publish a receipt. Injected mktemp and rename
failures at both phases must invalidate the old snapshot, reject receipt
publication, and leave no temporary files. Existing Git and enumeration failure
checks now also enumerate the capture directory for cleanup. Separate negative
controls restore predictable staging and omit rename-failure cleanup; both fail
the relevant preservation/cleanup assertions.

Validation: strict builds passed; all 29 release tests (23.21 s), all 29
ASan/UBSan tests (23.19 s), and three affected OpenSSL-disabled tests (1.40 s)
passed without skips. `git diff --check` passed.

## Reject failed source helpers before recording commits (2026-12-02)

The Bash capture hook now checks statuses from libmakepkg's protocol, URL,
fragment, and filename helpers. Previously failed helpers could print plausible
output and still produce an apparently successful snapshot. In particular, an
empty filename could send Git to srcdir itself instead of the intended checkout.
The hook now rejects empty URLs and empty, dot, or parent-directory basenames,
and removes its temporary snapshot on each helper or validation failure. Valid
non-Git sources retain the existing skip behavior.

The integration fixture makes each helper fail independently, including helpers
that print a valid-looking value before returning failure. It also tests empty
URL/filename results and dot/parent filenames. Both start and end captures must
fail, invalidate the old phase snapshot, reject receipt publication, and leave
no staging. Negative controls using the previous hook incorrectly accept a
failed protocol helper and a successful-but-empty filename, failing the capture
status assertion in each case.

Validation: strict builds passed; all 29 release tests (23.17 s), all 29 ASan/UBSan
tests (23.16 s), and three affected OpenSSL-disabled tests (1.59 s) passed without
skips. `git diff --check` passed.

## Stage archive source receipts exclusively (2026-12-02)

Archive source-receipt sidecars now write inside fresh private sibling directories
and rename only after complete writes and checked close. The old predictable PID
temporary path followed stale symlinks and ignored close failure before publishing.
The new writer uses exclusive close-on-exec creation, retries interrupted writes,
and removes its owned staging file and directory on failure. Receipt files retain
the previous 0666-and-umask permissions, rather than becoming unconditionally
private or publicly readable. The existing policy of invalidating old receipts
before verification is unchanged, so failed publication leaves provenance unknown.

A real-archive regression plants a PID temporary symlink and checks that it and
its target remain untouched while the final receipt becomes a regular file.
Isolated children verify exact permissions under umasks 0022 and 0077. The Bash
capture integration also injects partial-write and late-close failures during
sidecar publication, requiring failure, no receipt, staging cleanup, and a
successful retry. Negative controls restore predictable staging and unchecked
close; they fail the preservation and publication-status assertions respectively.

Validation: strict builds passed; all 29 release tests (23.15 s), all 29 ASan/UBSan
tests (23.15 s), and three affected OpenSSL-disabled tests (1.62 s) passed without
skips. `git diff --check` passed. Receipt replacement remains per archive, with no
multi-file transaction or fsync guarantee.

## Compute hybrid-search exact-name flags once (2026-12-02)

Hybrid search already had deterministic tie-breakers, but its sort comparator
repeatedly copied and lowercased package names to check exact-name priority.
It now computes one case-insensitive exact-match flag per result before sorting,
stored in a compact bitmap. Ranking weights, metric order, repository priority,
and truncation are unchanged.

The optional `benchmark_hybrid_search` target runs the complete hybrid-search
function against offline repository/AUR fixtures. It measures explicit votes,
popularity, and updated sorts after an untimed index warmup. Three alternating
before/after process pairs supply 27 timing samples per variant, sort, and
scenario. Ordered name/database/version checksums and result counts match in
every pair, including full-result runs and an uppercase exact-name query.

Measured median speedups (synthetic local search, not network or CLI timing):

| Packages per source | Results returned | Votes | Popular | Updated |
| ---: | ---: | ---: | ---: | ---: |
| 100 | 50 | 1.64× | 1.64× | 1.55× |
| 100 | 200 | 1.62× | 1.75× | 1.65× |
| 1000 | 50 | 1.86× | 2.32× | 1.97× |
| 1000 | 2000 | 1.92× | 2.46× | 2.00× |
| 5000 | 50 | 2.62× | 2.62× | 2.09× |
| 5000 | 10000 | 2.76× | 2.65× | 2.10× |

Raw timings, source hashes, environment, and checksums are in
`doc/benchmarks/hybrid-exact-ranking-2026-12-02.json`; the adjacent baseline patch
reconstructs the measured pre-change source from the optimized source. Reproduce
a current run with `cmake --build build-loop --target benchmark_hybrid_search`
and `build-loop/benchmark_hybrid_search 5000 9 50`.

Validation: all 29 release tests (23.19 s), all 29 ASan/UBSan tests (23.17 s), and
the OpenSSL-disabled hybrid-search test passed. The optional benchmark builds
with strict warnings in all three configurations; small fixture checksums agree
across builds and invalid zero input is rejected. `git diff --check` passed.

## Reuse prepared repository search data (2026-12-02)

Hybrid search now moves its already-built repository name/description documents
into the combined ranking corpus instead of reconstructing them. Candidate
membership uses indexed flags instead of a tree set, preserving insertion order
and distinct entries from different repositories. Exact-capability flags computed
during the repository scan are reused during candidate construction rather than
recomputed. Input package metadata remains intact; the repository index owns its
indexed data independently of the moved temporary documents.

The unchanged offline benchmark compares against the preceding exact-name-flag
optimization. Checksums and result counts match for all six fixture sizes/limits
and three explicit sort orders. Measured median speedups are:

| Packages per source | Results returned | Votes | Popular | Updated |
| ---: | ---: | ---: | ---: | ---: |
| 100 | 50 | 1.025× | 1.017× | 1.017× |
| 100 | 200 | 1.035× | 1.057× | 1.056× |
| 1000 | 50 | 1.070× | 1.062× | 1.048× |
| 1000 | 2000 | 1.053× | 1.061× | 1.001× |
| 5000 | 50 | 1.053× | 0.996× | 1.059× |
| 5000 | 10000 | 1.055× | 1.045× | 1.027× |

Timing improvements are modest and not universal: the 5,000-per-source, top-50
popular case measured 0.4% slower. A separate allocation probe counted
781,702 scalar C++ new calls before and 691,642 after
(11.5% fewer). That count includes fixture initialization, index warmups,
result checksums, and six searches across the three metrics; it does not count
every allocator entry point. Instrumented timings are excluded from the speed
table. The timing fixture contains no capabilities, so it does not quantify the
additional benefit of avoiding repeated capability checks.

Raw data, source hashes, sampling details, and probe scope are in
`doc/benchmarks/hybrid-document-reuse-2026-12-02.json`. Adjacent probe source and a
baseline patch support reproduction. The new baseline patch followed by the
previous exact-name baseline patch reconstructs both measured historical sources;
the reconstructed hashes were verified. These measurements cover synthetic local
hybrid search, not network or full CLI time.

Validation: all 29 release tests (23.19 s), all 29 ASan/UBSan tests (23.16 s), and
the OpenSSL-disabled hybrid-search test passed. Strict benchmark builds and small
fixture checksum checks passed in all three configurations. Existing capability,
repository-priority, case-insensitive exact-name, and explicit-sort regressions
remain green. `git diff --check` passed.

## Select only the requested hybrid-search results (2026-12-02)

Hybrid search now partially sorts its result indices when the requested limit
is smaller than the match set, then moves only those selected results into the
return vector. Previously it sorted and moved every result before truncation.
All candidates are still scored and considered, including for explicit metric
sorts. Complete-result requests retain the existing full sort and comparator.
The selection step now costs O(n log k) for k retained results instead of sorting
all n, while the remaining retrieval and BM25 work is unchanged.

The unchanged offline benchmark compares with the preceding repository-document
reuse optimization. Every before/after checksum and result count agrees across
three corpus sizes, top-10/top-50/full limits, and all three explicit sort modes.
Measured median speedups are:

| Packages per source | Results returned | Votes | Popular | Updated |
| ---: | ---: | ---: | ---: | ---: |
| 100 | 10 | 1.041× | 1.043× | 1.077× |
| 100 | 50 | 1.180× | 1.012× | 1.010× |
| 100 | 200 | 0.982× | 0.996× | 1.004× |
| 1000 | 10 | 1.023× | 1.060× | 1.050× |
| 1000 | 50 | 1.063× | 1.093× | 0.993× |
| 1000 | 2000 | 1.015× | 0.997× | 0.982× |
| 5000 | 10 | 1.206× | 1.131× | 1.013× |
| 5000 | 50 | 1.184× | 1.180× | 1.012× |
| 5000 | 10000 | 0.993× | 0.995× | 0.995× |

The strongest measured gains are limited votes/popularity searches over 10,000
candidates (1.13–1.21×); updated sorting changes little, and full-result medians
remain within about 2% of baseline. The separate top-50 allocation probe requested
178,206,932 bytes before and 167,222,132 after (6.2% fewer),
with unchanged allocation-call counts. These totals include fixture setup,
warmups, checksums, and six searches, and count scalar C++ new call sites rather
than every allocator entry point. Instrumented timings are excluded.

Raw samples, quartiles, source hashes, and measurement scope are in
`doc/benchmarks/hybrid-topk-2026-12-02.json`. Its baseline patch followed by the
repository-reuse and exact-name patches reconstructs all three measured baseline
sources; reconstructed hashes were verified. Measurements cover synthetic offline
hybrid search and do not establish network or full CLI speedups.

Validation: all 29 release tests (23.16 s), all 29 ASan/UBSan tests (23.18 s), and
the OpenSSL-disabled hybrid-search test passed. Strict benchmark builds and small
fixture checksums passed in all three configurations. `git diff --check` passed.

## Reserve known hybrid-search vector sizes (2026-12-02)

Hybrid search now reserves candidate, capability-flag, and document storage from
the known repository/AUR candidate count. Once BM25 returns the ranked matches,
result and rank vectors reserve that exact count too. This avoids geometric
buffer growth and repeated moves while filling the vectors; ranking and result
selection retain their existing paths.

The unchanged offline benchmark compares against the preceding partial-sort
optimization. Ordered result checksums and counts match in every paired run.
Measured median speedups are:

| Packages per source | Results returned | Votes | Popular | Updated |
| ---: | ---: | ---: | ---: | ---: |
| 100 | 10 | 1.060× | 1.059× | 1.036× |
| 100 | 50 | 1.080× | 1.060× | 1.059× |
| 100 | 200 | 1.030× | 1.036× | 1.043× |
| 1000 | 10 | 1.078× | 1.095× | 1.087× |
| 1000 | 50 | 1.023× | 1.077× | 1.097× |
| 1000 | 2000 | 0.985× | 1.007× | 1.062× |
| 5000 | 10 | 1.094× | 1.108× | 1.124× |
| 5000 | 50 | 1.115× | 1.109× | 1.098× |
| 5000 | 10000 | 1.054× | 0.992× | 1.022× |

Limited searches over 10,000 candidates measured 1.09–1.12× faster. Full-result
changes are smaller and mixed, including a 1.5% slowdown in the 1,000-per-source
votes case. The separate allocation probe requested 167,222,130 bytes before
and 107,100,258 after (36.0% fewer), with scalar C++ allocation calls falling
from 631,942 to 631,558. These whole-program probe totals include
fixture setup, warmups, checksum validation, and six searches; they are not peak
resident memory or a count of every allocator entry point. Instrumented timings
are excluded from the speed table.

Raw samples, quartiles, hashes, and scope are in
`doc/benchmarks/hybrid-reserve-2026-12-02.json`. The reserve, partial-sort,
repository-reuse, and exact-name baseline patches reconstruct all four measured
baseline sources from the current source; hashes were verified. Measurements
cover synthetic offline hybrid search, not network or full CLI time.

Validation: all 29 release tests (23.19 s), all 29 ASan/UBSan tests (23.17 s), and
the OpenSSL-disabled hybrid-search test passed. Strict benchmark builds and small
fixture checksum checks passed in all three configurations. `git diff --check`
passed.

## Compare normalized names without temporary strings (2026-12-02)

Hybrid search now compares exact-name and capability candidates against the
already-normalized query through string views. Unequal lengths are rejected
immediately; equal-length inputs use the same unsigned-byte tolower conversion
as before. Previously every comparison copied and lowercased the entire name,
even when its length made a match impossible. Query normalization remains once
per search.

The unchanged offline benchmark compares with the preceding vector-reservation
optimization. All paired result checksums and counts agree. Measured median
speedups are:

| Packages per source | Results returned | Votes | Popular | Updated |
| ---: | ---: | ---: | ---: | ---: |
| 100 | 10 | 1.061× | 1.070× | 1.085× |
| 100 | 50 | 1.074× | 1.056× | 1.022× |
| 100 | 200 | 1.069× | 1.057× | 1.042× |
| 1000 | 10 | 1.102× | 1.062× | 1.046× |
| 1000 | 50 | 1.065× | 1.051× | 1.060× |
| 1000 | 2000 | 1.030× | 1.059× | 1.068× |
| 5000 | 10 | 1.020× | 1.018× | 1.016× |
| 5000 | 50 | 1.037× | 1.044× | 1.047× |
| 5000 | 10000 | 1.077× | 1.071× | 1.074× |

Measured timing ratios range from about 1.02–1.10×. The separate allocation probe
counted 631,558 scalar C++ new calls before and 571,564 after (9.5% fewer).
These totals include fixture setup, warmups, checksums, and six searches, and do
not count every allocator entry point. The timing fixture contains no capability
names, so it does not quantify the additional capability-comparison benefit.
Instrumented timings are excluded from the speed table.

Raw samples, quartiles, hashes, and measurement scope are in
`doc/benchmarks/hybrid-name-match-2026-12-02.json`. The name-match, reserve,
partial-sort, repository-reuse, and exact-name patches reconstruct all five
measured baseline sources from the current source; hashes were verified.
Measurements cover synthetic offline search rather than network or full CLI
execution.

Validation: all 29 release tests (23.19 s), all 29 ASan/UBSan tests (23.16 s), and
the OpenSSL-disabled hybrid-search test passed. Strict benchmark builds and small
fixture checksums passed in all three configurations. `git diff --check` passed.

## Preserve search-index caches on failed saves (2026-12-02)

BM25 index serialization now delegates persistence to the shared private atomic
writer. Previously it wrote to a destination-derived PID/timestamp path, checked
flush, and ignored stream close before replacement. Saves now use exclusive
close-on-exec staging, checked writes and close, and cleanup on failure. Cache
files are mode 0600; the public header documents their private-file policy. The
binary layout, fingerprint, checksum, and size limits remain unchanged.

The BM25 regression now uses an isolated temporary directory and injects a real
17-byte partial write followed by EIO, plus EIO after actually closing the staging
descriptor. Each save must return false, preserve the old cache byte for byte,
keep it loadable with its old fingerprint, and leave no staging. Normal retries
must save and load a replacement fingerprint successfully. A separate case saves
and loads a cache whose basename reaches the filesystem's NAME_MAX limit.
Negative controls that ignore checked close or restore destination-derived
staging fail the corresponding save-status and filename-boundary assertions.

Validation: strict builds passed; all 29 release tests (23.21 s), all 29 ASan/UBSan
tests (23.16 s), and four affected OpenSSL-disabled tests (0.03 s) passed without
skips. Existing corrupt-index and ranking tests remain green. `git diff --check`
passed. This is checked atomic replacement without an fsync guarantee.

## Read search-index caches from one validated descriptor (2026-12-02)

The BM25 loader now opens a close-on-exec descriptor and obtains its size from
fstat on that same descriptor. Previously pathname size lookup preceded opening,
so replacement between the two operations could pair one file's size with another
file's contents. The loader rejects nonregular files and invalid/NUL-containing
paths, retains the 128 MiB bound, retries interrupted reads, and checks for actual
EOF after reading the advertised bytes. Appended data or an EOF-check error now
causes a cache miss instead of accepting a previously valid prefix. Nonblocking
open prevents a FIFO path from hanging before its type can be rejected.

PID-scoped read faults cover EINTR, a successful 17-byte short read, an error or
premature EOF after partial data, an error during the final EOF check, and a real
append after the initial read. Valid interrupted/short reads must load; incomplete,
grown, or uncertain snapshots must be rejected. Further cases cover directories,
FIFOs, a sparse file exceeding the bound, and a NUL-containing path that would
otherwise resolve to an existing cache. Read descriptors must be close-on-exec.
The BM25 test now has a 45-second timeout to bound blocking-open regressions.
Negative controls removing EOF verification, read retry, and NUL-path rejection
fail their corresponding assertions.

Validation: strict builds passed; all 29 release tests (23.18 s), all 29 ASan/UBSan
tests (23.16 s), and four affected OpenSSL-disabled tests (0.04 s) passed without
skips. Existing corrupt-cache and ranking tests remain green. `git diff --check`
passed.

## Reject conflicting duplicate legacy catalog metadata (2026-12-02)

The AUR catalog parser now compares repeated legacy package records instead of
silently accepting the last record's consumed metadata. Identical records remain
valid; conflicting version, vote, popularity, or out-of-date values reject the
entire downloaded catalog before it can replace healthy cached state. Modern
name-only duplicates retain their existing deduplication behavior.

Catalog regressions cover mixed LF/CRLF name lists and identical legacy records
split across gzip members. The identical-record fixture uses a package name that
was not previously cached and checks its downloaded metadata, preventing fallback
to an older cache from making a rejected download appear successful. Conflicting
records are separated by another package row; each affected metadata field is
tested independently, requiring the previous cached package, freshness, and disk
snapshot to survive. A negative-control build using last-row-wins handling fails
the healthy-cache preservation assertion.

The fixture now checks HTTP request deltas per refresh instead of a hard-coded
total. Its intentional transport-failure case expects zero requests after server
shutdown; downloaded invalid catalogs still require one request.

Validation: strict builds passed; both full suites passed all 29 tests (23.22 s
release, 23.16 s ASan/UBSan), and three affected OpenSSL-disabled tests passed
(0.03 s). After strengthening the fresh-package success case, the catalog test
passed again without skips in all three configurations. `git diff --check` passed.

## Bound persisted AUR name reads through a shared file reader (2026-12-02)

Persisted AUR name catalogs now use the same descriptor-based bounded-read logic
as BM25 caches. Previously the names loader checked pathname size and then read
an unbounded iterator stream, so growth or replacement after the check could
exceed its intended 16 MiB limit. The new `file_io::read_regular_file` utility
validates and sizes one opened regular-file descriptor, caps allocation before
reading, retries interruptions, and requires EOF after the expected bytes.
BM25 retains its 128 MiB limit and format-minimum checks; names retain their
16 MiB limit, signature, final-newline, ordering, and per-name validation.

The shared API returns an owned optional string, supports empty files and regular
symlink targets, rejects invalid/nonregular paths and failed/incomplete reads,
and closes its descriptor before callers parse the contents. Existing BM25
fault tests now exercise this shared implementation, including short reads,
EINTR, partial errors/EOF, appended data, EOF-check errors, descriptor flags,
nonregular paths, and oversized files.

Direct checks cover exact byte bounds, a bound one byte too small, missing and
empty files, symlinks, and all closed-standard-stream combinations. Every valid
catalog fixture now reloads its persisted names through LoadOnly initialization
and requires the same names without another catalog request. Negative controls
removing the shared byte bound and EOF verification fail the corresponding
boundary and growth-rejection assertions.

Validation: strict builds passed; all 29 release tests (23.19 s), all 29 ASan/UBSan
tests (23.17 s), and five affected OpenSSL-disabled tests (0.13 s) passed without
skips. `git diff --check` passed. This change bounds name catalogs and BM25 index
reads; the metadata JSON loader is a separate path.

## Treat broken metadata-cache paths as optional-cache failures (2026-12-02)

AUR metadata loading now opens its stream directly instead of first calling the
throwing pathname-existence overload. A self-referential cache symlink previously
raised a filesystem exception before the parsing guard could return a cache miss.
The freshness helper likewise uses its existing error-code timestamp lookup
without a preceding throwing existence probe, returning stale when that lookup
fails. Successful cache reads and timestamp policy retain their existing paths.

A filesystem regression installs a real symlink loop at the metadata-cache path,
requires LoadOnly initialization to return empty/untrusted state, and verifies
that initialization leaves the link intact. Applying a checked RPC result then
replaces the broken link through the existing atomic writer; the metadata and
freshness survive shutdown/reload. A second loop created after loading must make
the freshness query return false while leaving usable in-memory answers intact,
and a later checked result repairs persistence again. Separate negative controls
restore the initialization and freshness probes; both throw filesystem errors
at their respective loop cases.

Validation: strict builds passed; all 29 release tests (23.17 s), all 29 ASan/UBSan
tests (23.20 s), and three affected OpenSSL-disabled tests (0.03 s) passed without
skips. `git diff --check` passed. This fixes pathname-error handling; the metadata
JSON stream parser remains a separate path from the bounded index/name reader.

## Reject non-regular and failed metadata-cache streams (2026-12-02)

Metadata-cache initialization now opens the cache with O_NONBLOCK and O_CLOEXEC,
checks that the opened descriptor identifies a regular file, and transfers that
same descriptor to an owned C stream for JSON parsing. A FIFO with no writer no
longer blocks startup, and directories are rejected before parsing. The reader
retains streaming parsing rather than allocating a second whole-file buffer or
introducing an arbitrary metadata-size limit. Regular-file symlinks retain the
normal open behavior.

After parsing, the loader checks the stream error indicator before validating or
publishing any cache state. The JSON file adapter treats failed reads like EOF,
so a complete JSON prefix followed by an I/O failure could otherwise publish
package records and fresh positive/negative check markers. All stream and raw
file ownership paths close their descriptor, including parsing exceptions.

The cache regression covers a directory and a real FIFO without a writer. A
link-time fgetc wrapper buffers a small valid document, verifies close-on-exec,
then replaces its underlying descriptor with a write-only descriptor. The
resulting EOF read sets the actual stream error indicator; initialization must
reject the metadata and timestamps, while a subsequent healthy read of the
unchanged file succeeds. The cache test now has a 60-second CTest timeout.
Separate controls confirm the old stream blocks on the FIFO and that removing
the error-indicator guard publishes metadata and fails the regression.

Validation: strict builds passed; all 29 release tests (23.17 s), all 29 ASan/UBSan
tests (23.16 s), and the OpenSSL-disabled metadata-cache test passed without skips.
`git diff --check` passed. This does not impose a byte limit on metadata JSON or
change the standalone cache freshness helper's timestamp policy.

## Make the public cache freshness helper reject clock rollback (2026-12-02)

The public AUR metadata freshness helper now requires a regular cache file and a
modification time in the preceding three hours. Future timestamps are stale,
matching the existing conservative policy for per-package check timestamps.
Comparing timestamps against the TTL boundary avoids subtracting an arbitrary
file timestamp from the current time. A timestamp exactly one TTL old is stale.

The regression starts with loaded, fresh metadata, moves its file timestamp four
hours into the future and four hours into the past, and checks that restoring
the timestamp restores freshness. Replacing the loaded file with a recent
directory or FIFO must also report stale without losing in-memory answers;
applying checked RPC metadata restores a normal fresh file. The header now
states this helper's file-based contract and points upgrade checks to the
separate per-package checked_recently API. There are no production callers of
is_fresh, so this change does not claim a CLI upgrade behavior improvement.

Validation: the affected metadata-cache test passed in strict GCC Release,
Clang ASan/UBSan, and OpenSSL-disabled builds; `git diff --check` passed. Separate controls
removing either the future-time guard or the file-type guard fail their
respective freshness regressions. Full suites were not repeated for this
isolated helper change.

## Keep source/log cleanup within real cache directories (2026-12-02)

Source/log cleanup now uses non-following file status checks for both cleanup
roots and candidate directories. A directory symlink is retained instead of
being treated as an old source tree, and a symlink replacing an entire cleanup
root is skipped rather than traversed. Recursive byte estimation excludes
symlink targets, handles entry errors without throwing, and only adds successful
file-size results. Iteration uses error-code increments rather than the throwing
range-loop increment. Estimated bytes are credited only after the candidate was
successfully removed; partial or failed deletion is not reported as reclaimed.

The search/cache regression includes old and recent trees, external directory
links, dangling links both inside candidates and at the cleanup root, and an
external file linked from an old tree. Successful cleanup must report exactly
ten owned payload bytes, retain the external targets and top-level links, and
leave recent trees alone. A non-root permission fixture denies deletion and
requires zero reported removals and freed bytes before a normal retry. Finally,
replacing both cleanup roots with symlinks must leave their external old tree
intact. An old-code control fails the dangling-link/denied-removal regression.
These pathname checks do not provide an atomic defense against concurrent path
replacement; freed-byte totals remain estimates rather than allocated blocks.

Validation: all 29 release tests (23.17 s), all 29 ASan/UBSan tests (23.19 s),
and the affected OpenSSL-disabled search/cache test passed without skips. Strict
builds and `git diff --check` passed.

## Bound artifact-manifest reads and reject non-file signatures (2026-12-02)

Artifact-cache lookup now uses the shared regular-file reader with its existing
one-MiB manifest limit. The size limit applies to the opened descriptor rather
than a separate pathname query: short reads, growth beyond the measured size,
read failures and non-regular input all produce cache misses. Embedded-NUL paths
are rejected rather than opening a valid pathname prefix. The JSON format and
archive/hash comparison stay unchanged.

Archive metadata collection now rejects an existing signature unless it is a
regular file before hashing. A FIFO replacing a signature previously blocked
both cache lookup and recording; it now produces a miss or failed record. The
existing manifest survives a rejected record. Regular-file symlinks retain their
existing behavior; pathname status checks do not make concurrent replacement
atomic.

Build-pipeline regressions cover an embedded-NUL manifest pathname, FIFO and
directory manifests, an oversized manifest, successful recovery after restoring
the original bytes, and a regular signature replaced by a FIFO. Restoring the
signature must restore a valid lookup without rewriting the signed manifest.
Old-code controls separately accept the NUL-truncated manifest path and block on
the FIFO signature. Shared-reader short/error/growth tests remain in the index
suite rather than duplicating the same fault machinery here.

Validation: all 29 release tests (23.20 s), all 29 ASan/UBSan tests (23.19 s),
and the affected OpenSSL-disabled build-pipeline test passed without skips.
Strict builds and `git diff --check` passed.

## Hash an opened regular file in both checksum backends (2026-12-02)

The shared SHA-256 file API now opens inputs with O_NONBLOCK and O_CLOEXEC and
requires the opened descriptor to identify a regular file. FIFOs, symlinks to
FIFOs, directories and devices fail instead of blocking or hashing a different
kind of input. Regular-file symlinks and regular procfs files retain support.
The OpenSSL backend reads this validated descriptor directly.

The OpenSSL-disabled backend now passes the validated descriptor to sha256sum
through stdin, using the existing descriptor duplication above standard streams.
The child no longer reopens a pathname after validation, so replacing that path
cannot switch its input to another inode or a FIFO. Its strict result parser
requires the stdin binary record (64 lowercase hex digits followed by ` *-` and
newline) for both file and text hashing. SHA-256 values and the public API remain
unchanged; the internal helper invocation no longer includes a filename.

The process regression requires file hashing to reject a real FIFO with no
writer, its symlink, and /dev/null. Existing golden binary/empty/large vectors,
odd filenames, and all closed-standard-stream combinations pass through both
backends. A fallback-only helper replaces the input pathname before invoking
the real sha256sum; the result must still match the originally opened bytes.
Malformed, truncated, duplicate, uppercase, incorrectly labeled and failed helper
results remain rejected. This validates input type and inode selection, not a
snapshot guarantee against concurrent writes to the opened inode.

Validation: strict builds passed; all 29 release tests (23.15 s), all 29
ASan/UBSan tests (23.16 s), and four affected OpenSSL-disabled tests (9.20 s)
passed without skips. `git diff --check` passed.

## Read complete bounded source-provenance receipts (2026-12-02)

Both provenance input formats now use the shared bounded regular-file reader:
the NUL-delimited build snapshots and the installed archive's JSON sidecar.
Their existing one-MiB limits now apply to the opened descriptor and complete
read rather than a pathname size check followed by a separate unbounded stream.
Short reads, read failures, growth past the measured length and non-regular files
are rejected before parsing. Snapshot parsing uses an owned in-memory stream;
its magic, field delimiters, completion marker and trailing-byte rules remain
unchanged. Installed receipt validation retains archive hash, package identity,
revision and duplicate-source checks.

The process regression truncates a valid build snapshot at every byte boundary,
including immediately before its final NUL, and requires publication to fail and
invalidate stale output receipts. It also rejects trailing bytes and a FIFO
snapshot, then restores a valid capture for existing successful publication and
closed-standard-stream tests. Installed FIFO and oversized JSON receipts must
clear tracking only for their affected package while unrelated tracking remains.
Existing index tests cover shared-reader read failures and concurrent growth;
these receipt tests concentrate on publication and tracking behavior.

Validation: strict builds passed; all 29 release tests (23.17 s), all 29
ASan/UBSan tests (23.19 s), and two affected OpenSSL-disabled tests (1.64 s)
passed without skips. `git diff --check` passed.

## Load development state without blocking on special files (2026-12-02)

Development-package state loading now opens with O_NONBLOCK and O_CLOEXEC,
checks the opened descriptor for regular-file status, and reads that same file
through an owned C stream. A FIFO without a writer or a directory yields empty
tracking instead of blocking or attempting to parse a special file. Regular-file
symlinks remain supported. POSIX getdelim keeps line-by-line parsing and the
existing row-validation behavior without adding a whole-file allocation or an
arbitrary file-size limit.

Validated rows are returned only after clean EOF. A stream read failure discards
all staged rows rather than treating a valid prefix as evidence of installed
build revisions. Descriptor, stream and line-buffer ownership cover every exit
and exception path. The development test now has a 60-second CTest timeout.

The regression rejects directory and FIFO state paths, then reads healthy rows
through a regular-file symlink. A getdelim wrapper buffers an intact state file,
checks close-on-exec, replaces the underlying descriptor with a write-only one,
and observes the real stream error when buffered rows run out. Tracking must be
empty for that failed read and usable again on a fresh read of the intact file.
Using explicit getdelim avoids GCC's inline getline rewrite bypassing the test
wrapper; the same injection is exercised in GCC and Clang builds. A control that
removes the final stream-error guard trusts partial state and fails the regression.

Validation: strict builds passed; all 29 release tests (23.17 s), all 29
ASan/UBSan tests (23.19 s), and the affected OpenSSL-disabled development test
passed without skips. `git diff --check` passed.

## Reject special checkpoint paths before blocking open (2026-12-02)

Checkpoint reads now open with O_NONBLOCK in addition to their existing
O_NOFOLLOW and O_CLOEXEC flags. The existing descriptor-based private-file check
then rejects a FIFO without waiting for a writer. Ownership, single-link,
private-permission, regular-file, format and digest validation remain unchanged.
Empty or embedded-NUL checkpoint paths are rejected before open, preventing a
valid checkpoint prefix from being interpreted as the requested path.

The checkpoint regression creates a private FIFO without a writer and requires
an ordinary validation failure. A valid checkpoint pathname followed by NUL and
a suffix must fail path validation; a subsequent read of the actual checkpoint
still succeeds. Existing symlink, permissions, digest corruption, exclusive use,
close-failure and resume validation cases remain in the same test.

Validation: the checkpoint test passed in strict GCC Release, Clang ASan/UBSan,
and OpenSSL-disabled builds without skips; `git diff --check` passed. Full suites
were not repeated for this isolated input-open change.

## Retry interrupted checkpoint locks and validate session paths early (2026-12-02)

Checkpoint sessions now retry flock when it returns EINTR. Actual nonblocking
contention still reports that the checkpoint is already in use, while other lock
failures report a lock error with its underlying error message. This avoids
misdiagnosing a signal interruption or filesystem failure as another active
session. Existing private-file and no-follow lock-file checks remain in place.

Session setup also rejects embedded-NUL paths before normalizing the path,
creating its parent directory or opening its lock. Read-only checkpoint loading
already rejects such paths; session setup now enforces that contract before its
own filesystem operations.

The checkpoint test wraps flock in the parent process, injects one EINTR and
requires successful session construction after retry, then injects EIO and
requires the distinct lock-error diagnosis. Its existing held-session case still
verifies real contention. An invalid resume path under a nonexistent parent must
fail path validation without creating that parent directory.

Validation: strict builds passed; all 29 release tests (23.15 s), all 29
ASan/UBSan tests (23.16 s), and the affected OpenSSL-disabled checkpoint test
passed without skips. `git diff --check` passed.

## Distrust conflicting persisted development revisions (2026-12-02)

The development-state parser now treats two valid but different commits for the
same package/URL/ref as conflicting installed-build evidence. It removes every
staged source for that package and ignores its remaining rows for that load.
Removing only the disputed source would leave partial known-source tracking,
which bypasses fresh metadata discovery and could omit an upstream source.
Identical duplicate rows remain accepted, and unrelated healthy packages retain
their installed revisions. Loading and checking still leave the disk file alone;
a later successful build can replace the affected package's state normally.

The regression tests both conflict orders, sources appearing before and after
the conflict, a repeated row after invalidation, and an identical duplicate for
an unrelated healthy package. The affected package must have no tracking and be
reported by a fresh upstream check; the healthy sibling must retain tracking.
The serialized input must remain byte-for-byte unchanged after checking.

Validation: strict builds passed; all 29 release tests (23.17 s), all 29
ASan/UBSan tests (23.17 s), and the affected OpenSSL-disabled development test
passed without skips. `git diff --check` passed.

## Require complete dynamic-recipe reads for checkpoint fingerprints (2026-12-02)

Checkpoint fingerprinting for recipes with pkgver() now reads recipe text through
the shared bounded regular-file reader. Its existing 64-MiB per-recipe limit is
enforced on the opened descriptor and complete read, replacing a pathname size
check followed by an unbounded stream iterator. Short reads, growth, non-regular
inputs and I/O errors fail validation before normalization and hashing. The
existing pkgver/pkgrel normalization and generated VCS-mirror exclusions stay
unchanged.

The checkpoint regression injects a read failure for the dynamic recipe's exact
inode in the parent process, after reading valid recipe bytes but before clean
EOF. Resume must report incomplete checkpoint input, preserve checkpoint bytes,
and avoid rebuilding the already completed VCS stage. Clearing the injection
must allow a normal resume without rebuilding that stage. Existing shared-reader
tests cover size boundaries, short reads and concurrent growth; this fixture
verifies how a read failure affects actual resume validation.

Validation: the checkpoint test passed in strict GCC Release (1.32 s), Clang
ASan/UBSan (2.74 s), and OpenSSL-disabled (6.35 s) builds without skips.
`git diff --check` passed. Full suites were not repeated for this isolated
reader change.

## Reject control bytes in development-state package names (2026-12-02)

Development-state writing and loading now share a package-name check rejecting
empty names, ASCII control bytes and DEL. The previous writer rejected only tab,
CR and LF, while the reader accepted embedded NUL and other controls in its
package key. Valid names retain their prior handling; this does not introduce a
new complete package-name grammar.

The writer validates every incoming name and revision before creating the state
directory or opening its lock. Invalid records therefore fail without these
filesystem side effects. Existing empty revision lists still invalidate tracking
for valid package names, and successful recording retains the locked atomic
state update.

The development regression rejects incoming names containing NUL, tab, LF, CR,
ESC and DEL before any state lock appears. Persisted rows containing NUL, ESC or
DEL must not establish tracking or contaminate the returned package set; an
unrelated healthy row remains usable. Existing invalid-revision, source receipt,
build-only and failed-install behavior is checked by the affected development,
build and process tests.

Validation: three affected tests passed in strict GCC Release (9.55 s), Clang
ASan/UBSan (9.58 s), and OpenSSL-disabled (10.08 s) builds, without skips.
`git diff --check` passed. Full suites were not repeated for this validation
change.

## Reject redirected development-state lock paths (2026-12-02)

Development-state recording now opens its lock with O_NOFOLLOW and O_NONBLOCK
and requires the opened descriptor to identify a regular file. Previously a
symlink silently redirected locking to its target, and a FIFO could be used as
the lock object. Both paths now fail before flock or state mutation. Ordinary
regular-file locking retains its blocking serialization and EINTR retry behavior;
O_NONBLOCK here prevents special-file open behavior, not waiting on a legitimate
contended regular lock. The checks validate the opened object but do not make
arbitrary concurrent lock-path replacement safe.

The development test replaces an existing lock first with a symlink to an
external sentinel and then with a FIFO. Both recording attempts must fail while
leaving the replacement object, state bytes and external target unchanged.
Removing the replacement must allow a normal record to recreate and use a
regular lock. Existing process and development-build tests verify that receipt
installation and ordinary state recording still work.

Validation: three affected tests passed in strict GCC Release (9.70 s), Clang
ASan/UBSan (8.79 s), and OpenSSL-disabled (9.83 s) builds, without skips.
`git diff --check` passed. Full suites were not repeated for this lock-path
validation change.

## Reject redirected repository-registry writer locks (2026-12-02)

Repository-registry writers now open their lock with O_NOFOLLOW and O_NONBLOCK
and require the opened descriptor to identify a regular file. A symlink can no
longer redirect registry serialization to another inode, and a FIFO is rejected
before flock. Descriptor relocation above standard streams, close-on-exec,
blocking regular-file serialization and EINTR retry behavior are retained.
Lock-free listing still reads a complete published registry snapshot even when
the writer-lock path is unusable. These checks do not make concurrent lock-path
replacement atomic.

The registry test replaces its lock with an external-target symlink and a FIFO.
Create and delete must both fail without changing registry bytes, creating a
repository directory, replacing the bad lock, or changing its external target.
Listing must succeed. After removing the replacement, create/delete must recover
through a normal regular lock. Existing contention and closed-stream cases run
in the same test.

Validation: the affected test and strict standalone pacmkr-repo build passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. Separate real
CLI create/delete/list checks in all three builds verify both rejected lock
types and recovery. `git diff --check` passed. Full suites were not repeated for
this isolated registry-lock change.

## Stage repository archive copies before replacing published files (2026-12-02)

Local-repository add now copies each incoming archive or detached signature into
an exclusive private sibling directory and renames the completed file to its
published destination. Previously overwrite_existing followed a destination
symlink and could truncate an external target; a failed copy could also damage
the old repository file. Completed staged copies replace the link itself, and
handled copy failures leave the prior destination intact. Short fixed staging
basenames avoid extending a potentially long archive filename. Cleanup removes
the staging file and directory on handled failures and successful publication.

The registry regression replaces archive and signature destinations with links
to external sentinels and requires successful add to preserve both targets while
publishing regular replacement files. A child with a real 16-byte RLIMIT_FSIZE
and ignored SIGXFSZ attempts a different 128-byte archive copy; failure must
preserve the old archive/signature pair and leave no staging directory. Existing
unsigned replacement and in-repository archive/signature behavior still pass.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. Separate CLI
checks with a stub repo-add in all three builds verified staged replacement and
sentinel preservation. `git diff --check` passed. Archive and signature renames
are separate operations, and repo-add failure does not roll back files already
published; this change does not provide a multi-file transaction or fsync
persistence. Full suites were not repeated for this isolated copy-path change.

## Validate all repository-add archive paths before copying (2026-12-02)

Repository add now normalizes and validates the entire incoming archive-path
list before copying any archive or signature. Previously a valid first archive
was published before a missing, non-regular or wrongly named later input caused
an error, leaving files changed even though repo-add never ran. The validation
rules are unchanged; they now complete for all inputs before publication starts.
The normalized paths are retained for copying, and tool arguments reserve their
known final size.

The registry regression changes a valid first archive and signature, then adds
a missing file, a wrong-extension file or a directory as the second argument.
Each failure must retain the original published pair and the stub tool's prior
capture. A valid two-archive request must still copy both files. Separate real
CLI cases in all three builds check that invalid later inputs preserve the old
pair and leave the repo-add invocation marker unchanged.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations; the separate
CLI cases passed in all three. `git diff --check` passed. This preflight validates
paths and naming, not archive contents; subsequent I/O, signature-copy or
repo-add failures still do not provide multi-file rollback. Full suites were not
repeated for this isolated repository-add change.

## Reject colliding repository-add destinations (2026-12-02)

Repository-add preflight now tracks each destination filename. Different
normalized source paths with the same filename are rejected before copying:
previously they overwrote the same destination in order and passed that path
twice to repo-add, silently choosing the last source and signature. Repeating
the same normalized source path instead yields one copy and one tool argument.
Distinct filenames retain the original input order. The collision check is
path-based rather than content- or inode-based, since different source paths
can carry different detached signatures even when archive bytes match.

The registry regression submits different archives with the same filename in
both orders and requires failure with the old published archive/signature and
prior tool capture intact. Repeated exact paths and a dot-component alias must
produce only the database and one archive argument. A normal two-archive request
must still forward both archives.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. Separate CLI
checks in all three verify collision rejection without tool execution and one
forwarded archive for repeated paths. `git diff --check` passed. Full suites
were not repeated for this isolated preflight change.

## Validate repository signature sidecar types during preflight (2026-12-02)

Repository-add preflight now distinguishes an absent signature sidecar from an
invalid existing sidecar. Directories, FIFOs, dangling links, looping links and
other status failures reject the request before any archive is copied. Previously
non-regular sidecars were treated as unsigned input, potentially publishing a
replacement archive and deleting its prior signature. Missing sidecars retain
normal unsigned replacement behavior, and links to regular signature files
remain accepted. The validated optional signature path is retained with each
archive for the subsequent copy phase.

The registry regression places each of a directory, FIFO, dangling link and
looping link at a later archive's signature path. Every case must leave the
first published archive/signature pair and prior tool capture intact and avoid
publishing the later archive. A regular-file signature symlink must still copy
its contents without changing its target. This checks sidecar file type, not
cryptographic signature validity or concurrent path replacement.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. Separate CLI
checks with a stub repo-add in all three builds verify all four rejected types,
unchanged published files and no tool invocation. `git diff --check` passed.
Full suites were not repeated for this isolated sidecar-preflight change.

## Resolve repo-add before publishing repository files (2026-12-02)

Repository add now resolves its required repo-add executable after input preflight
and before copying archives or signatures. The resolved path is passed to the
launcher, avoiding a second tool lookup after publication. Previously a missing
repo-add was discovered only after replacement files had already been copied.
Repository removal uses the same resolver/launcher separation without changing
its arguments or process exit-status handling.

The registry regression removes the stub tool from a restricted PATH, submits
a changed archive/signature pair, and requires failure with the original
published pair and prior tool capture unchanged. Restoring the helper and PATH
allows existing successful-add cases to continue. Separate standalone CLI cases
in all three builds verify the missing-tool diagnostic, unchanged published
files, and successful replacement once the tool is restored.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. Separate CLI
cases passed in all three. `git diff --check` passed. Early resolution detects a
currently unavailable tool; it does not guarantee subsequent exec success or
roll back publication if the executable later disappears or fails. Full suites
were not repeated for this isolated launch-preflight change.

## Stage each repository archive/signature pair before publication (2026-12-02)

Repository add now copies an archive and its optional detached signature into
one private staging directory before publishing either file. Previously the
archive was renamed into place before its signature was copied, so a signature
copy failure could leave a new archive beside the old signature. A handled copy
failure now discards both staged files and preserves the prior published pair.
Unsigned replacement still removes an old signature after publishing its
archive, and already-in-repository inputs retain their existing sidecars.

The registry file-size-limit regression now distinguishes archive-copy failure
from signature-copy failure: the latter uses an eleven-byte replacement archive
that fits the real sixteen-byte limit and a 128-byte signature that does not.
Both cases must fail with the old pair intact and no staging directory left.
Existing destination-symlink, unsigned replacement, preflight and tool-exit cases
still pass.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. Separate CLI
checks in all three force signature-copy failure, verify pair preservation and
cleanup, then retry without the limit and verify both replacements. `git diff
--check` passed. The publication renames remain separate: rename failure, crash,
a later archive failure or repo-add failure still does not provide a multi-file
transaction or rollback. Full suites were not repeated for this isolated
copy-order change.

## Reject directory-valued repository destinations during preflight (2026-12-02)

Repository add now inspects archive and signature destination paths before any
copying. A directory occupying either path rejects the batch immediately;
status errors other than a missing path also fail preflight. Previously a later
archive destination directory or a signature destination directory could cause a
predictable publication/removal failure after earlier archives had changed.
Non-following status checks retain safe replacement of destination symlinks,
including links whose targets are directories; the link itself can be replaced
or removed without traversing its target.

The registry regression tests both signed and unsigned later inputs with a
nonempty directory at either destination. Every request must fail while leaving
the earlier published pair, directory sentinel and prior tool capture unchanged.
When the signature destination is blocked, the later archive must remain
unpublished. Existing destination-symlink and successful replacement tests run
alongside these cases.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. `git diff
--check` passed. The preflight does not reserve output paths against concurrent
replacement or guarantee later rename success; publication remains separate
renames without a batch transaction. Full suites were not repeated for this
isolated destination-validation change.

## Validate the opened repository-registry stream (2026-12-02)

Registry loading now opens with O_NONBLOCK and O_CLOEXEC, validates regular-file
status on that descriptor, and parses the same opened file through an owned C
stream. Previously a pathname type check preceded a separate blocking ifstream
open, allowing path replacement to bypass the check. The initial existence
inspection still distinguishes an absent registry from an existing dangling
link. Streamed getdelim parsing preserves blank lines, final records without
newline, duplicate detection and existing record validation, without adding an
arbitrary size cap or a whole-file buffer.

The existing final-read check is retained as explicit C stream error and EOF
checks. A test wrapper buffers a valid registry, checks close-on-exec, replaces
the stream descriptor with a write-only descriptor, and observes the real read
error when buffering runs out. List, create and delete must all reject that
failed read while retaining the original registry and avoiding directory
creation. An actual FIFO registry without a writer must reject promptly and
remain untouched. Existing malformed records, directory/dangling-link inputs,
concurrent writers and closed-standard-stream cases remain in the suite.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. Separate CLI
checks in all three reject a FIFO registry and successfully list a restored
regular registry. `git diff --check` passed. Full suites were not repeated for
this isolated registry-reader change.

## Reject archive/signature output-name collisions (2026-12-02)

Repository-add preflight now reserves both the archive filename and its .sig
output name for every unique input. Previously collision detection covered only
archive filenames, allowing a second input named like the first archive's
signature to overwrite that signature or be removed by unsigned replacement.
The batch now fails before copying, independent of argument order. Unsigned
inputs also reserve their sidecar path because they remove any stale signature
there. This adds output-namespace validation without imposing a new archive
extension grammar.

The registry regression supplies an archive and a distinct source whose filename
matches its signature destination. Both argument orders, with and without an
incoming signature on the first archive, must reject while preserving the old
published pair and prior tool capture. Existing duplicate-input deduplication
and normal multi-archive requests remain valid.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. `git diff
--check` passed. Full suites were not repeated for this isolated output-name
validation change. An earlier cleanup-age probe showed that the filesystem API
already rejects the tested out-of-range timestamp; no cleanup change was made.

## Finish staging the entire repository-add batch before publication (2026-12-02)

Repository add now retains each copied archive/signature pair in an owned staging
object and begins publication only after all requested copies complete. A later
archive or signature copy failure therefore discards every staged pair without
changing earlier published files. Staging owners clean up constructor failures,
normal scope exits and publication exceptions; successful publication removes
the empty staging directories before repo-add runs. Already-in-repository inputs
still avoid copying, and duplicate-input handling and argument order remain
unchanged.

The registry regression stages a small first replacement pair, then uses a real
sixteen-byte file-size limit to fail either a 128-byte later archive or a later
signature. Both previously published pairs and prior tool capture must remain
unchanged, with no staging directories left. Existing single-pair copy failure,
symlink, preflight, successful multi-archive and tool-exit cases remain covered.

Validation: strict registry tests and standalone pacmkr-repo builds passed in
GCC Release, Clang ASan/UBSan and OpenSSL-disabled configurations. Separate CLI
checks in all three force both late-copy failures, verify both old pairs and
cleanup, and successfully retry the batch without the limit. `git diff --check`
passed. Staging now temporarily holds all replacement bytes for the batch;
publication still uses separate renames and does not roll back rename failures,
crashes or a subsequent repo-add failure. Full suites were not repeated for this
isolated repository-copy lifecycle change.

## Include input directories in build-reuse fingerprints (2026-12-02)

Artifact-reuse identity now includes each non-excluded input directory's relative
path, permissions and modification timestamp. Previously empty directories were
invisible to the fingerprint, so adding a directory that a recipe tests could
incorrectly reuse an older archive. Directory entries also count against the
existing 1,000-input budget; the 64-MiB byte budget continues to apply to file
contents. Existing .git, src and pkg exclusions remain unchanged.

Generated-output filename exclusions now apply to regular files rather than
silently excluding directories whose names end in .log or contain .pkg.tar.
Unknown symlink inputs still decline reuse. Existing manifests naturally miss
when the new directory material changes their identity; no format rewrite is
needed for otherwise compatible metadata.

The build-pipeline regression checks actual build counts after empty-directory
creation, permission changes, timestamp changes, removal and creation/removal of
a directory named feature.log. Each change must rebuild once, while unchanged
inputs retain cache hits. A separate control omitting directory material fails
the first creation case by incorrectly reusing its previous build.

Validation: the affected build-pipeline test passed in strict GCC Release,
Clang ASan/UBSan and OpenSSL-disabled builds. `git diff --check` passed. Full
suites were not repeated for this isolated fingerprint-input change.

## Validate input directories when resuming checkpoints (2026-12-02)

Checkpoint input fingerprints now include non-excluded directory paths,
permissions and modification timestamps, tagged distinctly from file hashes.
These entries count against the existing 4,096-input budget. Previously ordinary
directories were skipped, so their addition, removal or metadata changes could
escape resume validation. Filename-based archive/log output exclusions now apply
to regular files, allowing a directory named feature.log to remain a real input.
Existing generated-tree and remote-source exclusions are retained.

The checkpoint regression starts with an empty source-tree directory in a real
plan, then requires resume to reject its permission change, timestamp change,
removal, and addition of a separate log-named directory. Restoring the original
paths, permissions and timestamps must allow resume without rebuilding or
reinstalling the completed stage. Existing dynamic-version normalization,
generated mirrors, file changes and interrupted-install cases remain covered.

Validation: strict full builds passed; all 29 release tests (23.15 s), all 29
ASan/UBSan tests (23.17 s), and the affected OpenSSL-disabled checkpoint test
(7.00 s) passed without skips. `git diff --check` passed. These full suites also
cover the preceding artifact-reuse directory-fingerprint change.

## Fingerprint declared local-input metadata despite output-like names (2026-12-02)

Artifact-reuse identity now records permissions, modification timestamp and
resolved relative target path alongside the content hash for declared local
sources, install scripts and changelogs. These files were already content-hashed,
but output-like names such as declared.log could exclude them from the later
ordinary-input scan. Mode or timestamp changes then escaped the fingerprint;
retargeting a declared symlink to an identical-metadata file also escaped it.
The declared-input records now carry this information directly. Existing
containment and regular-file checks remain unchanged.

The build-pipeline regression exercises all three declaration types with a
.log-named file. Unchanged inputs must hit; permission and timestamp changes
must rebuild. It then creates two targets with identical contents, permissions
and timestamps and requires symlink retargeting between them to rebuild once,
followed by a cache hit. Restoring the original recipe and removing the fixture
inputs returns to normal reuse behavior.

Validation: the affected build-pipeline test passed in strict GCC Release
(0.78 s), Clang ASan/UBSan (3.40 s), and OpenSSL-disabled (2.17 s) builds.
`git diff --check` passed. Full suites were not repeated for this isolated
fingerprint-material change.

## Apply reuse input budgets to declared files before hashing (2026-12-02)

Artifact-reuse identity now accounts for declared local sources, install scripts
and changelogs before hashing them, using the same 64-MiB and 1,000-entry budgets
as ordinary inputs. Previously these files were hashed before the ordinary scan,
and output-like filenames such as budget.log could bypass its limits entirely.
The shared accounting table counts a normalized resolved file once across its
multiple declaration roles and its ordinary scan entry; directories still count
as entries with zero content bytes. A changed size observed on a repeated path
also declines reuse. Subtraction-based remaining-budget checks avoid overflow
when comparing file sizes.

The build-pipeline regression uses sparse .log-named files: one byte over 64 MiB
must decline reuse in each of the three declared-input roles, and two 33-MiB
sources must fail the aggregate budget. A single 33-MiB file repeated as source,
install and changelog must remain eligible, confirming that shared declarations
do not multiply its cost. Existing small-input cache-hit and metadata-change
cases remain in the same test.

Validation: the affected build-pipeline test passed in strict GCC Release
(0.81 s), Clang ASan/UBSan (3.55 s), and OpenSSL-disabled (2.25 s) builds.
`git diff --check` passed. Accounting uses observed filesystem sizes; this does
not provide a snapshot against concurrent writes while hashing. Full suites
were not repeated for this isolated budget-accounting change.

## Reuse each recipe-input digest within one identity calculation (2026-12-02)

Artifact-reuse identity now stores an optional digest with each budget-accounted
input. Declared source/install/changelog roles and the ordinary input scan reuse
that digest rather than hashing the same resolved path repeatedly. The memo is
local to one identify call; later calculations still read fresh file data and
metadata. Existing size-consistency checks and serialized fingerprint fields are
unchanged. Tool, configuration and executable hashing stay on their prior paths.

A separate native read probe compares pre-memoization and optimized code using
the complete build-pipeline fixture. Its 33-MiB budget.log is read once in an
aggregate-budget rejection and four times in an eligible repeated-role identity
before the change; it is read once per calculation afterward. Observed reads
for that file fall from 173,015,040 bytes/2,640 positive read calls to 69,206,016
bytes/1,056 calls: 60% fewer bytes in the whole fixture and one digest instead of
four in the eligible identity. This measures POSIX read traffic for one fixture
file, not physical disk I/O, total program I/O or application latency.

Raw results, compiler flags and source hashes are saved in
`doc/benchmarks/reuse-input-hash-2026-12-02.json`; the probe and optimized-to-before
baseline patch are alongside it. Instrumented timings are deliberately omitted.
Validation: existing build-pipeline cache-hit, metadata-change, symlink-retarget,
shared-input and budget regressions passed in strict GCC Release, Clang
ASan/UBSan and OpenSSL-disabled builds. `git diff --check` passed. Full suites
were not repeated for this local digest-reuse change. Concurrent mutation is
not made atomic by this per-call memo.

## Process each checkpoint input path once per fingerprint (2026-12-02)

Checkpoint input collection now skips an already-recorded regular-file path
before accounting or hashing it again. Previously the directory scan, explicit
local source/install/changelog list, and final recipe insertion could repeatedly
hash and count the same path. A legitimate file shared across declarations could
therefore exceed the 128-MiB budget solely through double counting. Distinct
paths retain separate entries and symlink metadata, and file-type validation
still occurs before deduplication. Remaining-budget comparisons now use
subtraction rather than adding a potentially overflowing file size.

The checkpoint regression builds and resumes a plan containing one sparse
48-MiB .log file declared as source, install and changelog. It must build and
install once and remain resumable. A separate plan declaring distinct 48-MiB
and 81-MiB inputs must still reject the aggregate budget before any build. The
existing dynamic-recipe normalization and read-failure cases continue to pass.

Validation: the affected checkpoint test passed in strict GCC Release (1.72 s),
Clang ASan/UBSan (3.45 s), and OpenSSL-disabled (7.85 s) builds. `git diff --check`
passed. Per-calculation deduplication is not a concurrent filesystem snapshot;
full suites were not repeated for this isolated input-accounting change.

## Reject malformed archive paths before source-receipt cleanup (2026-12-02)

Source-provenance publication now validates every archive path before removing
any old receipt. Empty paths, embedded NUL and non-regular archive paths reject
the batch without cleanup. Previously appending .pacmkr-sources.json to a string
containing NUL still passed a truncated prefix to filesystem operations; receipt
invalidation could therefore remove the archive itself. A malformed later path
could also remove earlier valid receipts before publication failed.

The makepkg --packagelist decoder now rejects NUL within a record before path
normalization or file lookup, closing the upstream path by which binary tool
output could become a truncated filesystem pathname. Valid line-delimited
archive paths retain their current behavior.

The process regression supplies a valid archive followed by a NUL-suffixed
archive path, empty path, missing file or directory, and requires failure while
preserving the real archive digest and valid receipt bytes. The build-pipeline
fixture makes its real mock makepkg emit a NUL-containing packagelist record;
archive discovery must report the invalid byte, then succeed normally once the
injection is cleared. Existing receipt publication and chroot cases still pass.

Validation: strict full builds passed; all 29 release tests (23.18 s), all 29
ASan/UBSan tests (23.29 s), and three affected OpenSSL-disabled tests (3.84 s)
passed without skips. `git diff --check` passed.

## Reject archive lists overlapping source-receipt destinations (2026-12-02)

Source-provenance publication now collects archive directory-entry paths before
cleanup and rejects a list in which one archive is another archive's
.pacmkr-sources.json destination. Previously both paths could pass regular-file
validation, then receipt invalidation would delete the listed overlapping file.
The overlap check resolves parent directories while retaining the final filename,
matching entry-removal semantics and detecting symlinked parent aliases without
following a final archive symlink to a different entry.

The process regression supplies an archive together with its existing receipt,
in both argument orders, using both the direct receipt path and a symlinked
parent alias. Every case must return failure while retaining the real archive
digest and exact original receipt bytes. Existing valid publication, closed
standard streams, umask, source tracking and chroot cases continue to pass.

Validation: three affected tests passed in strict GCC Release (1.46 s), Clang
ASan/UBSan (4.65 s), and OpenSSL-disabled (3.86 s) builds. `git diff --check`
passed. The preflight does not lock directory paths against concurrent
replacement. Full suites were not repeated for this isolated receipt-path
validation change.

## Share tool digests for aliases resolving to one executable (2026-12-02)

Artifact-reuse identity now memoizes tool digests by resolved file path within
one calculation. Compiler aliases such as clang and clang++ can share a binary;
previously each name hashed its full contents independently. The serialized
tool keys and original lookup paths stay unchanged, as do configuration and
current-executable hashing. Later identity calculations build a fresh memo.

A strict native probe links pre-change and optimized implementations into one
process and points clang/clang++ to a shared 16-MiB executable fixture. Both
identities must be valid and have exactly equal fingerprints. Observed parent
reads of that compiler fall from 33,554,432 to 16,777,216 bytes. This halves reads
of the shared fixture binary, not total identity work, application latency or
physical disk I/O. The probe records no instrumented timings.

Results, source hashes, flags and the optimized-to-before patch are saved in
`doc/benchmarks/reuse-tool-hash-2026-12-02.json` and its companion files. The
baseline namespace adjustment used for same-process comparison is recorded.
Validation: the existing build-pipeline suite passed in strict GCC Release,
Clang ASan/UBSan and OpenSSL-disabled builds, including between-call tool-change
invalidation. `git diff --check` passed. Full suites were not repeated for this
local digest-reuse change; concurrent executable mutation is not made atomic.

## Reject empty per-directory package lists before installation (2026-12-02)

Native makepkg --packagelist decoding now rejects a successful command whose
output contains no archive paths, including blank-only output. Previously it
returned an empty vector. During a multi-directory install, other directories'
outputs could keep the combined vector nonempty and allow a partial install.
The missing directory's archive discovery now fails before the aggregate install
starts. Chroot result manifests already require a nonempty archive array, and
existing no-build/no-archive caller guards remain unchanged.

The build-pipeline fixture emits zero-byte and blank-only packagelists and
requires the new per-directory error. It then makes only the second directory in
a real parallel batch return an empty list; the batch must fail without another
installation call even though the first directory has valid archives. Clearing
the injection lets the existing normal builds and installation cases continue.

Validation: three affected tests passed in strict GCC Release (11.94 s), Clang
ASan/UBSan (16.39 s), and OpenSSL-disabled (19.51 s) builds, covering build
pipelines, checkpoint resume and development-source builds. `git diff --check`
passed. Full suites were not repeated for this archive-discovery change.

## Read bounded complete chroot result manifests (2026-12-02)

Chroot archive discovery now reads its result manifest through the shared
regular-file reader with the existing one-MiB limit. Size validation applies to
the opened descriptor and complete read rather than a separate pathname query
followed by an unbounded JSON stream. Missing, embedded-NUL, non-regular,
oversized, short, growing or failed reads reject before parsing; root, recipe,
format, nonempty archive array and artifact/signature validation remain unchanged.

The chroot regression starts from a valid published manifest and rejects its
NUL-suffixed pathname, an oversized copy, a FIFO without a writer, and a directory.
Restoring complete valid bytes at the test path must restore archive discovery,
and the original manifest must remain byte-for-byte intact. Existing shared
reader tests cover read errors and growth, while the chroot fixture verifies
consumer validation and recovery.

Validation: three affected tests passed in strict GCC Release (3.16 s), Clang
ASan/UBSan (7.95 s), and OpenSSL-disabled (11.43 s) builds, covering chroot
publication, checkpoint resume and build pipelines. `git diff --check` passed.
Full suites were not repeated for this isolated manifest-reader change.

## Reject duplicate canonical archive paths in chroot results (2026-12-02)

Chroot result reading now rejects a repeated canonical archive path after each
record's existing artifact/signature validation. Previously identical records
or differently spelled paths to the same canonical entry could both be returned
for installation. The publisher already rejects duplicate package outputs;
the reader now enforces path uniqueness rather than trusting array repetition.
Valid distinct paths retain manifest order, and final symlink-output rejection
remains unchanged.

The chroot regression appends a duplicate record using its exact pathname, a
dot-component pathname and a symlinked parent-directory alias. Each record still
has matching content hashes, so it must fail specifically on duplicate canonical
path detection. Restoring the original valid manifest must recover normal archive
discovery, while the published original manifest stays unchanged.

Validation: three affected tests passed in strict GCC Release (3.18 s), Clang
ASan/UBSan (7.94 s), and OpenSSL-disabled (11.45 s) builds, covering chroot,
checkpoint and build-pipeline consumers. `git diff --check` passed. This validates
canonical path uniqueness, not package-name uniqueness across distinct files or
hard links. Full suites were not repeated for this isolated manifest validation.

## Reject repeated package identity fields before chroot publication (2026-12-02)

Chroot output preflight now rejects repeated parsed pkgname, pkgbase, pkgver or
arch fields in .PKGINFO. Previously its map silently kept the final value,
allowing an earlier conflicting identity value to disappear before validation.
These single-value identity fields now require unambiguous input, including
when a repeated value is identical. Repeatable metadata such as depend retains
its existing handling.

The chroot regression creates real archives containing each duplicated identity
field, with both identical and conflicting earlier values followed by the valid
expected header. Every case must fail specifically on the duplicate field and
preserve the previously published archive, signature and manifest bytes. A
restored archive with repeated depend fields passes the existing later successful
publication cases.

Validation: three affected tests passed in strict GCC Release (3.20 s), Clang
ASan/UBSan (7.96 s), and OpenSSL-disabled (11.51 s) builds, covering chroot,
checkpoint and build-pipeline consumers. `git diff --check` passed. Full suites
were not repeated for this isolated metadata-preflight change.

## Reject binary NUL bytes in devtools package metadata (2026-12-02)

Chroot output preflight now rejects any NUL byte in extracted .PKGINFO text
before interpreting fields or publishing archives. Previously a NUL-containing
pkgver still passed the nonempty version check, while NUL in unused fields could
be ignored entirely. The guard applies to every parsed line without restricting
ordinary non-NUL text or repeatable dependency fields.

The chroot regression creates real archives with NUL inserted into the version
value and into the description. Both must fail on the binary-metadata check
while preserving the existing archive, signature and result manifest. Restoring
the normal text metadata continues through the later successful publication
cases, including repeated dependency fields.

Validation: three affected tests passed in strict GCC Release (3.20 s), Clang
ASan/UBSan (8.00 s), and OpenSSL-disabled (11.48 s) builds, covering chroot,
checkpoint and build-pipeline consumers. `git diff --check` passed. Full suites
were not repeated for this isolated package-metadata validation change.

## Validate artifact-manifest paths before invalidation (2026-12-02)

The artifact-cache invalidation API now rejects empty and embedded-NUL manifest
paths before filesystem removal. Lookup and recording already reject malformed
paths; invalidation previously passed them directly to remove, allowing a
NUL-containing Identity path to remove its valid pathname prefix. Normal
invalidation and repeated invalidation of a missing valid path retain their
existing behavior. Internally generated identities already use valid paths;
this closes the public helper's malformed-input gap.

The build-pipeline regression supplies empty and NUL-suffixed identities and
requires a path-validation error with the real manifest bytes unchanged. It
also removes a valid recorded manifest and repeats invalidation to verify
idempotent missing-file behavior. Existing failed-write preservation and cache
lookup cases remain covered.

Validation: the affected build-pipeline test passed in strict GCC Release
(0.80 s), Clang ASan/UBSan (3.51 s), and OpenSSL-disabled (2.22 s) builds.
`git diff --check` passed. Full suites were not repeated for this isolated
invalidation-path check.

## Preserve development state when recording encounters read errors (2026-12-02)

Development-state loading now distinguishes best-effort query use from the
writer's read-modify-write path. Queries continue to return unknown tracking for
unreadable state. Recording instead throws on observed open/type/stream errors
rather than treating them as an empty map and replacing unrelated records with
only the new installed package. A missing file still permits first-time state
creation; existing legacy-header and malformed-row migration policies remain
unchanged. The strict load runs while the existing writer lock is held.

The development regression injects a genuine stream read error after buffering
valid state, then attempts to record a new package. Recording must report the
read failure, preserve the original serialized bytes, retain the healthy prior
package and avoid adding the new package. The same test already checks that a
query under the injected failure returns unknown and recovers on a fresh read.
Existing process and development-build tests verify normal receipt recording.

Validation: three affected tests passed in strict GCC Release (9.81 s), Clang
ASan/UBSan (8.79 s), and OpenSSL-disabled (9.76 s) builds. `git diff --check`
passed. Full suites were not repeated for this isolated state-read policy change.

## Reject conflicting captured development-state updates (2026-12-02)

Development-state recording now canonicalizes the complete incoming update by
package and URL/ref before filesystem operations. Different commits for one
source within a package are rejected, as are repeated package records with
different normalized revision sets. This includes an empty/unknown record mixed
with known revisions for the same package. Previously application order silently
selected the last revision or package record. Identical repeated source and
package records are accepted and applied once; distinct package names remain
independent even when they share upstream URLs.

The development regression tries both commit orders, single-record source
conflicts, repeated-package conflicts with an otherwise valid sibling update,
and known-versus-empty records in both orders. Each rejection must preserve
serialized state exactly and avoid committing the sibling. Identical repeated
revisions and package records must remain accepted without changing existing
state. Normal recording then continues through existing update checks.

Validation: three affected tests passed in strict GCC Release (9.58 s), Clang
ASan/UBSan (8.64 s), and OpenSSL-disabled (9.60 s) builds, covering development
queries, receipt installation and source-build recording. `git diff --check`
passed. Full suites were not repeated for this isolated update-validation change.

## Require unambiguous native archive names for provenance receipts (2026-12-02)

Native provenance package-name extraction now scans all captured .PKGINFO lines
instead of returning at the first pkgname field. Repeated package names,
including identical repeats, and empty names reject receipt publication. NUL
bytes anywhere in the captured metadata also reject it, including fields after
a valid first name that the previous early return ignored. The existing bounded
metadata capture and child-status checks remain unchanged.

The process regression repacks real archives with conflicting and identical
package-name repeats, an empty name, and a NUL-containing description after a
valid header. Publication must fail and leave no stale source receipt. Restoring
the exact original archive bytes must restore successful publication and the
original receipt bytes. Existing closed-stream, umask and tracking tests then
continue with the recovered archive.

Validation: three affected tests passed in strict GCC Release (9.99 s), Clang
ASan/UBSan (10.30 s), and OpenSSL-disabled (10.98 s) builds, covering process
capture, development builds and chroot publication. `git diff --check` passed.
Full suites were not repeated for this isolated provenance-metadata change.

## Report provenance success only after publishing a receipt (2026-12-02)

Source-provenance publication now returns success only if at least one matched
archive receipt was actually written. Previously an empty archive list or a
list consisting entirely of names absent from the captured build returned true
without any receipt, suppressing the caller's verification warning. Unmatched
extra outputs remain skippable, preserving normal behavior for automatically
generated debug packages alongside declared packages.

The process regression requires an empty list to fail without changing an
existing valid receipt. A valid archive header with an unlisted package name
must fail publication and leave no stale receipt. Mixed declared/debug archive
lists in both orders must succeed, retain the declared package's valid receipt,
and leave the unlisted debug package without a receipt. Existing malformed
metadata and recovery cases remain covered.

Validation: three affected tests passed in strict GCC Release (10.06 s), Clang
ASan/UBSan (10.32 s), and OpenSSL-disabled (11.00 s) builds, covering process
capture, development builds and chroot publication. `git diff --check` passed.
Full suites were not repeated for this isolated publication-status change.

## Validate captured revisions before writing source receipts (2026-12-02)

Source snapshot parsing now applies the existing development revision validator
to each URL/ref/commit and rejects conflicting commits for one URL/ref. Previously
it validated framing only, so identical start/end snapshots with invalid or
contradictory revisions could produce a successful receipt that installation
later rejected. Publication now fails at capture validation instead. Identical
repeated revisions retain their existing representation and remain accepted.

The process regression writes matching start/end snapshots containing an unsafe
URL, wildcard ref, malformed commit or conflicting commits. Each must fail
publication and leave no receipt. A snapshot repeating the same valid revision
must succeed, and restoring the original snapshots must reproduce the original
valid receipt bytes. Existing installed-receipt validation remains an independent
check rather than relying on producer correctness.

Validation: three affected tests passed in strict GCC Release (10.01 s), Clang
ASan/UBSan (10.34 s), and OpenSSL-disabled (10.99 s) builds, covering process
capture, development builds and chroot publication. `git diff --check` passed.
Full suites were not repeated for this isolated snapshot-validation change.

## Deduplicate canonical aliases in native package discovery (2026-12-02)

Native makepkg --packagelist decoding now deduplicates by canonical archive path
rather than lexical spelling alone. A symlinked parent or final file alias can
no longer return the same canonical archive multiple times for installation,
checkpoint recording or receipt publication. Regular-file validation remains
in place, and the first reported spelling and input order are preserved in the
returned vector. Distinct canonical paths, including separate hard-link names,
retain their existing behavior.

The build-pipeline mock emits a parent-directory alias first, the real archive
path next, a final symlink alias third, and a distinct archive last. Discovery
must return exactly the first alias spelling and the distinct second archive,
then normal tests continue after removing the alias fixture and injection.

Validation: three affected tests passed in strict GCC Release (11.82 s), Clang
ASan/UBSan (16.36 s), and OpenSSL-disabled (19.47 s) builds, covering build
pipelines, checkpoint resume and development builds. `git diff --check` passed.
Full suites were not repeated for this isolated discovery-deduplication change.

## Resolve packagelist parent navigation before lexical normalization (2026-12-02)

Native archive discovery now validates and resolves the reported filesystem path
before lexical normalization. Previously a symlink followed by .. was collapsed
textually first, which could select a different existing archive from the file
named by makepkg. Paths containing parent-navigation components now return their
resolved canonical path, preventing later consumers from repeating the unsafe
lexical collapse. Ordinary paths retain their prior normalized first spelling,
and canonical-path deduplication remains in place.

The build-pipeline fixture creates a symlink to a nested directory, an intended
archive in its real parent, and a different decoy archive at the path produced
by lexical normalization. The mock makepkg reports the symlink/../archive path.
Discovery must return the intended archive and its contents while leaving the
decoy untouched. Existing first-alias spelling, distinct-output order, empty
output and NUL-rejection cases remain covered.

Validation: strict full builds passed; all 29 release tests (23.15 s), all 29
ASan/UBSan tests (23.85 s), and three affected OpenSSL-disabled tests (19.55 s)
passed without skips. `git diff --check` passed.

## Repository paths preserve symlink parent navigation (2026-12-02)

Repository registration and archive import previously collapsed `..` lexically before filesystem access. A path through a directory symlink could therefore create a repository in the wrong directory or import a different existing archive and signature. Paths containing parent navigation now resolve their parent directories before normalization while preserving the final archive filename. Import checks the original path before normalization. The public command helper also rejects NUL-containing arguments before filesystem operations.

Regression tests cover registration through a symlink followed by `..`, archive and signature import with different existing contents at the lexical destination, and NUL-containing archive arguments without changing published files. The local repository test and standalone `pacmkr-repo` builds passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled configurations. Separate CLI probes passed registration and archive/signature import in all three configurations. The full test suites were not repeated for this isolated repository-helper change. These checks do not provide protection against concurrent filesystem path replacement.

## Checkpoint paths retain filesystem parent navigation (2026-12-02)

The CLI and checkpoint session constructor previously normalized parent navigation lexically. A checkpoint path containing a directory symlink followed by `..` could select a different checkpoint and lock file from those selected by filesystem resolution. The CLI and saved resume options now preserve the absolute path components. The session resolves the parent directory before selecting the final checkpoint filename and its sibling lock, retaining the existing refusal to follow final checkpoint symlinks.

The recovery regression now creates and resumes a checkpoint through such a path while preserving an unrelated file at the lexically normalized location. It checks that the intended checkpoint and lock exist, no lock appears beside the unrelated file, and a second session using the resolved spelling sees the same held lock. CLI tests verify that both checkpoint and resume arguments retain parent navigation. The checkpoint and CLI tests passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds (six test executions). The full suites were not repeated for this change. Parent resolution does not establish a snapshot against concurrent path replacement.

## Chroot paths preserve symlink parent navigation (2026-12-02)

Chroot CLI arguments and configured output/source-cache paths previously collapsed `..` lexically before filesystem access. A directory symlink followed by parent navigation could select another chroot or dependency archive, or create output/cache directories at a different location. The CLI now preserves absolute path components for `--chroot` and `--chroot-package`. Chroot preparation uses filesystem-aware weak canonicalization for `PKGDEST` and `SRCDEST`, supporting destinations that do not yet exist.

CLI regressions check preservation of parent navigation for both options. A preparation regression uses a directory symlink followed by `..` for the chroot, output directory, and source cache; it verifies the resolved command root and the locations created for output and source storage. Chroot and CLI tests passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds (six test executions). Full suites were not repeated for this change. Preparation uses mocked devtools and does not exercise a real privileged chroot. Resolution is not a snapshot against concurrent path replacement.

## AUR checkout destinations follow filesystem navigation (2026-12-02)

Single and batch AUR fetches previously normalized destination paths lexically before accessing them. A directory symlink followed by `..` could consequently clone or update a checkout in the wrong cache directory. Both paths now resolve the destination with filesystem-aware weak canonicalization before selecting package subdirectories, supporting cache directories that do not yet exist. The resolved destination also supplies the fetcher's per-command memoization key.

Real local Git regressions cover single and batch clones through parent navigation, absence of checkouts at the incorrect lexical destination, and repeated requests through the resolved spelling after the origin advances. Repeated requests preserve the checkout already reviewed by that fetcher. The AUR Git test passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds. Full builds and all 29 tests also passed in Release (23.20 seconds) and ASan/UBSan (23.57 seconds), validating the recent repository, checkpoint, chroot, and AUR path changes together. Raw integration logs are `/tmp/pacmkr-path-integration-build-loop-tests.log` and `/tmp/pacmkr-path-integration-build-loop-sanitize-tests.log`. Resolution does not protect against concurrent path replacement.

## Checkpoint declarations hash filesystem-resolved inputs (2026-12-02)

Checkpoint input rules previously normalized local source, install, and changelog paths lexically. For a declaration containing a directory symlink followed by `..`, this could hash a different existing file and permit resume after the actual declared input changed. Rules now preserve the absolute path components so regular-file checks and hashing follow filesystem resolution. Existing symlink metadata tracking and content budgets remain in use.

The recovery test declares the same external input in all three roles through parent navigation, with an unrelated existing file at the lexically normalized location. It checks the three saved declarations, rejects resume after changing the intended input, verifies the unrelated file remains untouched, and resumes after restoring the intended contents. Checkpoint tests passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds. The full suites were not repeated for this isolated input-rule change.

## AUR fetch arguments reject embedded NUL bytes (2026-12-02)

The fetcher accepted embedded NUL bytes in destination paths and origin strings, while filesystem and process APIs interpret only the prefix before NUL. Single and batch fetching now reject these malformed inputs. Destination validation precedes path resolution; origin validation precedes memoized returns and Git execution. Batch validation finishes before staging directories or workers are created.

Real local Git tests cover malformed destinations and origins in both APIs, a valid batch request followed by a malformed origin, and malformed origins for already reviewed checkouts. They verify that no rejected or preceding batch checkout appears and existing local recipe changes remain untouched. The AUR Git test passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds. Full suites were not repeated for this isolated fetch-input change.

## AUR clone checks preserve dangling symlink entries (2026-12-02)

Checkout and clone-temporary existence checks previously followed symlinks. A dangling checkout link appeared absent and could be replaced by a successful clone. A pre-existing dangling link at the clone-temporary name also appeared absent, allowing failed-clone cleanup to remove an entry the fetcher did not create. Both checks now inspect symlink status so existing dangling entries are rejected and preserved.

Real local Git regressions exercise dangling checkout links through single and batch APIs, and a dangling link at the direct clone-temporary name. They verify rejection, preservation of link targets, absence of unwanted checkout creation, and successful retry after explicitly removing the links. AUR Git tests passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds. Full suites were not repeated for this change. These preflight checks do not make temporary-path ownership atomic against concurrent path replacement.

## AUR clone cleanup starts after exclusive reservation (2026-12-02)

An absence check alone did not establish ownership of the temporary checkout path. Another creator could populate that path between the check and Git execution, after which failure cleanup could remove its data. The fetcher now reserves the directory with exclusive `mkdir` and mode 0700. Cleanup ownership becomes active only after successful creation; Git clones into the reserved empty directory. The cleanup guard's path allocation occurs before reservation so an allocation failure cannot strand a newly created directory.

A linked `mkdir` fault injector creates a competing directory and sentinel immediately before reservation. The regression verifies reservation failure, preservation of the sentinel, no published checkout, and successful retry after explicit removal. It also verifies private permissions on a successful checkout. The parallel Git barrier now requires the clone directory to exist when Git starts. AUR Git tests, including existing failed-clone and process-group cancellation coverage, passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds. Full suites were not repeated. Exclusive reservation closes the initial ownership race; it does not prevent later replacement by an actor able to modify the parent directory.

## Checkpoint generated-directory exclusions resolve filesystem paths (2026-12-02)

Generated-directory rules previously normalized configured `BUILDDIR`, `PKGDEST`, `SRCDEST`, and `LOGDEST` paths lexically. Parent navigation through a directory symlink could therefore exclude a different source directory from checkpoint validation. Rules now weakly canonicalize the specified path, supporting nonexistent output directories. They retain a distinct original path as well, so a directly symlinked generated directory entry remains excluded during traversal.

The recovery regression configures `LOGDEST` through `src/..`, with `src` pointing outside the recipe tree. It verifies exclusion of the actual output location and continued tracking of a source directory at the incorrect lexical location. Existing permission, timestamp, removal, and recovery assertions exercise that source directory. A directly symlinked `BUILDDIR` additionally verifies that both its entry and resolved destination remain excluded. Checkpoint tests passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds. Full suites were not repeated for this input-rule change.

## AUR reviewed checkouts retain their requested origin (2026-12-02)

Fresh batch requests rejected conflicting origins, but requests for an already memoized checkout skipped that validation. They could silently return a reviewed recipe from another origin. The fetcher now stores each successful checkout's origin alongside its recipe path. Single and batch requests reject a different origin before returning a cached path; batch preflight finishes before any workers start. Identical origin strings continue to reuse the reviewed tree, including split packages and resolved destination aliases. Comparison follows the existing exact-string rule for fresh batch origins.

Real local Git regressions cover conflicts after direct and batch fetches, cached entries repeated with conflicting origins in one batch, a new request preceding a cached conflict, and both orders of fresh duplicate conflicts. They verify no preceding checkout is created and reviewed local changes or older reviewed contents remain untouched. AUR Git tests passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled builds. Full builds and all 29 tests also passed in Release (23.15 seconds) and ASan/UBSan (23.21 seconds), covering the recent fetcher and checkpoint changes together. Logs: `/tmp/pacmkr-origin-integration-build-loop-tests.log` and `/tmp/pacmkr-origin-integration-build-loop-sanitize-tests.log`.

## Repository removal validates package operands before tool execution (2026-12-02)

The repository helper forwarded arbitrary removal operands to `repo-remove`, including option-looking strings. Removal now validates the complete package list before starting the tool: names must be nonempty, cannot begin with a hyphen or dot, and may contain alphanumerics plus `@`, `+`, `_`, `.`, and `-`. This rejects options, paths, whitespace, and control characters while retaining valid package-name punctuation.

Regression tests submit a valid name followed by each malformed operand and verify the tool capture remains unchanged. A successful multi-name request verifies the exact NUL-separated database and package arguments, including punctuation. Local repository tests and standalone helper builds passed in GCC Release, Clang ASan/UBSan, and OpenSSL-disabled configurations. Separate CLI probes in all three configurations verified rejected batches never invoke a mock `repo-remove` and valid operands arrive intact. Full suites were not repeated for this isolated repository-helper change.

## Follow-up source comparison (2026-12-02)

Reviewed local yay `959f0d527e34de63cfba5ff0ec4d6ad6976055c6` and paru
`99ab99a1fe4ba77a8e70d8ee76c58fe05cf91d8b` against pacmkr `84ee0ca`.
The recommendations below are source-derived proposals, not newly implemented
features or measured speedups. Existing benchmark results below remain dated
2026-11-25; they were not rerun for this review.

### Recommended order

1. **Improve development checks and their subprocess boundary.**
   `src/backend/devel.cpp:query_all` launches up to eight asynchronous package
   queries, then waits for the entire batch before launching another. Within
   `query`, sources are checked serially and identical URL/ref pairs across
   packages are queried repeatedly. Paru's `src/devel.rs:possible_devel_updates`
   groups installed split members by package base and gathers asynchronous
   checks; yay's `pkg/vcs/vcs.go` also demonstrates cancellable Git commands.
   Use a bounded rolling queue of unique `(URL, ref)` checks, fan results back
   to package names, and retain deterministic output. Deduplicate unknown
   `.SRCINFO` lookups by base after batched metadata discovery. Keep installed
   revision receipts authoritative: observing a remote head must never advance
   installed state.

   Address subprocess creation at the same seam: current async threads call
   `fork`, and the child calls `setenv` before exec. Replace that child setup
   with `posix_spawnp` and parent-prepared argv/environment/file actions, or a
   dedicated process launcher. This avoids non-async-signal-safe setup after
   fork in a multithreaded process. Preserve protocol restrictions, closed pipe
   ends, timeout behavior, exit-status checks and cancellation/reaping.

   Acceptance: duplicate split sources issue one Git lookup per URL/ref;
   a ninth fast check starts while an earlier slow check is still running;
   concurrency never exceeds the cap; timeout, failure and cancellation leave
   no children; update sets and receipt state match existing semantics.
   Benchmark mixed slow/fast sources, repeated split sources and offline hosts.

2. **Reduce search memory, measuring identical workloads.**
   The existing search follow-up reports Firefox at 388.3 ms fresh / 297.1 ms
   cached with 143.9 / 112.3 MiB peak RSS. It already preserves all 755 results;
   do not use the superseded 1.3-second baseline to describe current behavior.
   Profile cache parsing, immutable index ownership and result hydration before
   changing ranking. Investigate compact or mapped immutable postings only if
   those phases dominate; measure their checksum/validation cost too.
   Yay/paru's lighter search behavior is a useful resource baseline, while
   pacmkr's fuzzy matching remains an intentional extra capability.

   Acceptance: frozen corpus, same freshness policy, exact result sets and
   score/order regression checks, repeated fresh-process latency and peak RSS.
   Record request counts; separate first-use, persisted and offline cases.
   Existing harness: `tests/benchmark_real_corpus.py`. New numbers are needed
   before claiming a further improvement or superiority over either helper.

3. **Add optional Arch news before upgrades.**
   Paru has `NewsOnUpgrade` (`src/install.rs:news`, `src/config.rs`); yay has
   `pkg/news/news.go:PrintNewsFeed`. Pacmkr has no news path in `src`/`include`.
   Display dated titles and links before upgrade confirmation, with bounded
   network time and cached offline fallback. Persist explicit acknowledgement
   rather than treating a failed fetch or redirected output as having read it.
   Specify noninteractive behavior and expose structured news in JSON output.

   Acceptance: new/already acknowledged entries, malformed feed, offline cache,
   timeout, terminal-control escaping, declined upgrade and noninteractive runs.
   This improves upgrade context; it does not detect every manual intervention.

4. **Explore scheduling beyond whole-depth barriers, first in chroots.**
   `src/backend/dep_graph.cpp:schedule` groups units by maximum dependency depth;
   `src/build/build.cpp:run_build_plan` waits for each entire stage.
   For independent roots A (long) and B (short), with C depending only on B,
   C currently waits for A too. A readiness queue can unlock C after B finishes.
   Paru's `src/install.rs` install queue and dependency-sensitive flush condition
   illustrate separating build order from transaction batching; a concurrent
   readiness scheduler is an additional pacmkr design proposal.

   Start in clean chroots, where dependency archives can be passed to isolated
   copies without mutating the host database during another build. Keep host
   stage batching until its database/build consistency contract is redesigned.
   This changes failure/install boundaries and checkpoint representation, so
   it needs an explicit design before replacing current stages.

   Acceptance: diamond DAGs, split bases, failures, cancellation, resume,
   reproducible archive injection, bounded CPU allocation, and no dependency
   use before verified output exists. Measure makespan and transaction counts
   on uneven-duration graphs. Do not promise a gain on linear dependency chains.

5. **Make orphan queries consistent.**
   `src/backend/alpm.cpp:is_orphan` checks `required_by` only, whereas
   `get_orphan_packages` calls `is_unrequired(name, true)` and protects optional
   dependents. The public predicates disagree for an automatically installed
   package used solely as an optional dependency. No current production caller
   of `is_orphan` was found, so this is a latent API inconsistency rather than
   evidence that current removal commands delete such packages.
   Share the optional-dependency-aware predicate and test both APIs against the
   same isolated database fixture before exposing it in more commands.

### Existing capabilities to preserve

Batched RPC, bounded parallel Git preparation, serial review before execution,
versioned providers, exact makepkg outputs, dependency install reasons, optional
build-dependency cleanup, debug-output handling, artifact validation, chroots,
verified source receipts, cancellation and checkpoints already exist. They
should not be presented as missing just because yay/paru also implement them.
The untracked `include/pacmkr/build_cache.h` and `src/core/build_cache.cpp`
were left untouched; CMake already uses `src/build/artifact_cache.cpp`.
Do not introduce a second weaker recipe/checksum/flags-only cache alongside it.

Recommended first implementation: the development-check launcher and unique
rolling queue, followed by the frozen-corpus memory profile. News is a separate
user-facing change; dynamic scheduling is a larger architecture experiment.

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
