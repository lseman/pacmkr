#!/usr/bin/env python3
"""Isolated CLI latency benchmark; stdlib only, no host DB or public network.

Each measurement launches a fresh process. "warm" means warm disk caches and
persisted search metadata/indexes, not a long-lived in-process search index.
"first_index" omits persisted BM25 indexes; it is not an OS cold-cache test.
"discovery" also omits the successful remote token query cache.
"""

import argparse
import hashlib
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import tarfile
import tempfile
import threading
import time
from urllib.parse import parse_qs, urlparse


@contextmanager
def mock_aur(packages: dict, delay_ms: float):
    stats = {"requests": 0, "response_bytes": 0}

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            query = parse_qs(urlparse(self.path).query)
            if query.get("type") != ["search"]:
                self.send_error(400)
                return
            time.sleep(delay_ms / 1000)
            term = query.get("arg", [""])[0].lower()
            matches = [p for p in packages.values()
                       if term in (p["Name"] + " " + p["Description"]).lower()]
            body = json.dumps({"type": "search", "results": matches}).encode()
            stats["requests"] += 1
            stats["response_bytes"] += len(body)
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield f"http://127.0.0.1:{server.server_port}", stats
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def fixture(base: Path, count: int) -> tuple[Path, dict]:
    for directory in ("root", "db/local", "db/sync", "hooks", "config", "state"):
        (base / directory).mkdir(parents=True)
    (base / "db/local/ALPM_DB_VERSION").write_text("9\n")
    packages = {}
    with tarfile.open(base / "db/sync/fixture.db", "w:gz") as database:
        for i in range(count):
            name = f"package-{i}"
            description = f"Utility for {('documents', 'images', 'services', 'development')[i % 4]} category {i % 137}"
            if i == 0:
                name, description = "terminal", "Fast terminal emulator with graphics"
            elif i == 1:
                name, description = "image-viewer", "Image viewer supporting photos"
            desc = (f"%NAME%\n{name}\n\n%VERSION%\n1-1\n\n%DESC%\n{description}\n\n"
                    "%ARCH%\nany\n\n%CSIZE%\n1\n\n%ISIZE%\n1\n\n").encode()
            member = tarfile.TarInfo(f"{name}-1-1/desc")
            member.size = len(desc)
            database.addfile(member, io.BytesIO(desc))
            aur_name = f"{name}-git"
            packages[aur_name] = {"Name": aur_name, "PackageBase": aur_name,
                                  "Version": "1-1", "Description": description}
    config = base / "pacman.conf"
    config.write_text(f"[options]\nRootDir = {base / 'root'}\nDBPath = {base / 'db'}\n"
                      f"LogFile = {base / 'pacman.log'}\nHookDir = {base / 'hooks'}\n"
                      f"CacheDir = {base / 'archives'}\nSigLevel = Never\nArchitecture = auto\n"
                      "[fixture]\nServer = file:///unused\n")
    return config, packages


def benchmark(binary: Path, base: Path, args, origin: str, stats: dict,
              config: Path, packages: dict) -> list[dict]:
    cache = base / "cache/pacmkr"
    cache.mkdir(parents=True)
    env = os.environ | {"XDG_CACHE_HOME": str(cache.parent),
                        "XDG_CONFIG_HOME": str(base / "config"),
                        "XDG_STATE_HOME": str(base / "state"),
                        "PACMKR_AUR_ORIGIN": origin, "TERM": "dumb", "NO_COLOR": "1"}
    results = []
    for query in args.query:
        checked = {token.lower(): int(time.time()) for token in query.split()}
        seed = {"packages": packages, "checked": {}, "search_index_complete": True,
                "search_checked": checked}

        def run():
            start = time.perf_counter_ns()
            process = subprocess.run([str(binary), "--config", str(config), "--json", "-Ss", query],
                                     env=env, capture_output=True, text=True, timeout=60, check=True)
            elapsed = (time.perf_counter_ns() - start) / 1e6
            output = json.loads(process.stdout)
            if not output["results"]:
                raise RuntimeError(f"Fixture query returned no results: {query}; "
                                   f"stdout={process.stdout!r}; stderr={process.stderr!r}")
            if {p["source"] for p in output["results"]} != {"repository", "aur"}:
                raise RuntimeError("Fixture must return both repository and AUR results")
            return elapsed, [p["name"] for p in output["results"]]

        for path in cache.glob("*.index"):
            path.unlink()
        (cache / "aur-cache.json").write_text(json.dumps(seed))
        first_ms, expected = run()
        run()  # Warm up process startup, file pages, and persisted indexes.
        requests_before = stats["requests"]
        timings = [run()[0] for _ in range(args.repeats)]
        warm_requests = stats["requests"] - requests_before
        if warm_requests:
            raise RuntimeError("Warm cached search unexpectedly accessed the network")
        discovery = seed | {"search_checked": {}}
        (cache / "aur-cache.json").write_text(json.dumps(discovery))
        requests_before, bytes_before = stats["requests"], stats["response_bytes"]
        discovery_ms, actual = run()
        if expected != actual:
            raise RuntimeError("Cached and discovery searches disagree")
        results.append({"query": query, "result_names": expected, "first_index_ms": first_ms,
                        "warm_median_ms": statistics.median(timings),
                        "warm_min_ms": min(timings), "warm_max_ms": max(timings),
                        "warm_requests": warm_requests, "discovery_ms": discovery_ms,
                        "discovery_requests": stats["requests"] - requests_before,
                        "discovery_response_bytes": stats["response_bytes"] - bytes_before})
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--packages", type=int, default=10000, help="packages per source")
    parser.add_argument("--repeats", type=int, default=15)
    parser.add_argument("--network-delay-ms", type=float, default=25)
    parser.add_argument("--query", action="append")
    args = parser.parse_args()
    if args.packages < 2 or args.repeats < 1 or args.network_delay_ms < 0:
        parser.error("need at least two packages, one repeat, and nonnegative delay")
    args.query = args.query or ["terminal", "termnal", "terminal emulator", "image viewer"]
    output = {"platform": platform.platform(), "python": platform.python_version(),
              "packages_per_source": args.packages, "repetitions": args.repeats,
              "network_delay_ms": args.network_delay_ms, "binary_sha256": {}, "binaries": {}}
    for binary in filter(None, (args.baseline, args.binary)):
        binary = binary.resolve(strict=True)
        with binary.open("rb") as stream:
            output["binary_sha256"][str(binary)] = hashlib.file_digest(stream, "sha256").hexdigest()
        with tempfile.TemporaryDirectory(prefix="pacmkr-benchmark-") as directory:
            base = Path(directory)
            config, packages = fixture(base, args.packages)
            with mock_aur(packages, args.network_delay_ms) as (origin, stats):
                output["binaries"][str(binary)] = benchmark(binary, base, args, origin, stats, config, packages)
    print(json.dumps(output, indent=2))


if __name__ == "__main__":
    main()
