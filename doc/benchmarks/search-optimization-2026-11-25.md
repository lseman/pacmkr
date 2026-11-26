# Search startup optimization — 2026-11-25

The main startup bottleneck was representing the complete AUR name list as
126,659 JSON package objects, then loading/copying those objects and rebuilding
index-input strings on each process launch. A
[diagnostic phase profile](search-startup-profile-2026-11-25.txt) measured about
458 ms in the old cache read versus 9.5 ms after compacting it. Those individual
phase samples identify the cause; the repeated measurements below quantify
end-to-end behavior.

## Changes

- Store the full name catalog separately from hydrated package metadata.
  Names use a bounded, sorted file addressed by its content checksum; the JSON
  cache references that immutable generation. Publish the names before the JSON
  reference, so concurrent readers cannot observe partially written generations.
- Migrate complete legacy caches once, preserving enriched metadata and check
  timestamps. Ordinary startup reads only metadata. Search loads compact names
  and validates their checksum; it does not reconstruct the complete document
  list when a matching persisted BM25 index exists.
- Bind the index signature to the name generation, ranked metadata and negative
  info answers. Deleted packages remain excluded across reloads; later positive
  metadata restores them. Corrupt or missing names retain usable metadata and
  trigger catalog recovery. Failed hydration retains name-only offline results.
- Run one owned AUR task while the caller loads/searches repository metadata.
  All libalpm calls stay on the caller's thread; the future joins on success and
  exception paths before the function returns.
- Normalize the name list once, skipping sorting when already ordered. During
  index construction, merge sorted borrowed token views instead of allocating a
  per-document hash table and copied term strings. Field frequencies and BM25
  scoring are unchanged, including repeated terms in both fields.

## Controls and validation

The method is the [real-metadata replay benchmark](real-corpus-2026-11-25.md):
real Arch/AUR metadata, fresh command processes, five samples per condition,
20 ms per AUR response, and separately measured peak RSS. First-use measurements
clear application cache/state, not OS file caches. Persisted samples include an
unmeasured warm-up. Pacmkr's cached-answer freshness policy differs from the
repeated remote checks performed by yay/paru.

The host repository metadata changed after the original goal report. Therefore
the saved pre-optimization binary was rerun against frozen repository copies;
this report uses that new baseline. Input hashes and constructed installed state
match across the new baseline and final reports. Intermediate compact-only and
overlap reports use the same input bytes, despite different source path names.
No project builds/tests overlap the measured benchmark processes.

All old/new package-name sets are checked, including all 755 Firefox results and
the same 40 upgrade candidates. Ripgrep and Hyprland retain pacmkr's additional
fuzzy results, so those query comparisons with yay/paru are not identical-result
workloads. The Firefox comparison is identical-result.

All 24 tests passed in GCC Release (30.05 s) and Clang Debug ASAN/UBSAN
(45.72 s). New regressions cover legacy migration, offline name-only results,
negative/positive metadata changes, reloads, corrupt name files and malformed
generation tags. A numerical BM25 check verifies repeated-token field counts.
The hybrid test proves repository/AUR overlap and libalpm thread ownership;
50 additional executions passed.

Raw reports:

- [Saved old binary, frozen inputs](search-baseline-2026-11-25.json).
- [Compact cache only](search-compact-cache-2026-11-25.json).
- [Compact cache plus overlap, with yay/paru](search-concurrent-2026-11-25.json).
- [Final binary, including index construction and offline fallback](search-final-2026-11-25.json).

To reproduce, freeze `core.db`, `extra.db` and `multilib.db` in a private directory
and pass it through `--repository-dir`; preserve the AUR dump as well:

```sh
/tmp/pacmkr-bench-venv/bin/python tests/benchmark_real_corpus.py \
  --pacmkr build/pacmkr --yay /usr/bin/yay --paru /path/to/paru \
  --repository-dir /path/to/frozen-sync --aur-dump /path/to/aur-meta.json.gz \
  --repeats 5 --output /tmp/search-results.json
```

Use `--tools pacmkr` to measure only a saved baseline or changed pacmkr binary.
The same reports also check upgrade candidates to catch regressions outside
search. Full search behavior remains available during migration, although the
first command reading a large legacy cache still pays its one-time parsing and
migration cost. Cache files are derived data; they do not certify arbitrary
external package inputs.

## Results

Latencies are median [minimum–maximum] milliseconds; RSS is the median of
per-command peak measurements in MiB. The final binary is compared with the
new frozen-input baseline, not the earlier report whose host input changed.

| Query | Before fresh / cached (ms) | Final fresh / cached (ms) | Fresh / cached speedup | Peak RSS before → final, fresh / cached (MiB) |
|---|---:|---:|---:|---:|
| firefox | 1247.2 / 731.2 | 388.3 / 297.1 | 3.21× / 2.46× | 286.2 → 143.9 / 206.8 → 112.3 |
| ripgrep | 1521.5 / 712.7 | 403.4 / 286.9 | 3.77× / 2.48× | 284.1 → 138.3 / 203.8 → 109.9 |
| hyprland | 1598.4 / 761.2 | 434.8 / 303.4 | 3.68× / 2.51× | 287.6 → 143.3 / 206.7 → 112.3 |

### Identical-result Firefox comparison

| Tool | Fresh latency (ms) | Cached latency (ms) | Peak RSS fresh / cached (MiB) | AUR requests fresh / cached |
|---|---:|---:|---:|---:|
| pacmkr | 388.3 [380.3–405.4] | 297.1 [279.2–305.8] | 143.9 / 112.3 | 2 / 0 |
| yay | 467.0 [452.8–472.6] | 462.5 [450.0–498.2] | 82.9 / 82.9 | 1 / 1 |
| paru | 398.8 [396.7–414.9] | 404.9 [391.5–433.2] | 74.4 / 74.3 | 1 / 1 |

The measured final Firefox medians are below both comparator medians. First-use
ranges overlap, so treat that result as comparable first-use latency rather
than a general speed ranking. Cached Firefox search is materially faster in
this fixture. Pacmkr still uses more peak memory than yay/paru because it keeps
the full fuzzy-search corpus/index; memory is substantially lower than before.
Fresh Ripgrep/Hyprland can still be slower than paru while returning additional
fuzzy matches. No claim is made that every query or machine is now faster.

### Isolating the changes

| Firefox stage | Fresh median (ms) | Cached median (ms) |
|---|---:|---:|
| before | 1247.2 | 731.2 |
| compact | 676.7 | 378.3 |
| overlap | 438.9 | 310.2 |
| final | 388.3 | 297.1 |

All stages use identical input bytes. These are separate sequential runs,
so small timing differences include normal machine variability. The final
upgrade-candidate medians also remain consistent with the saved optimized
upgrade path; all 40 candidate names match.
