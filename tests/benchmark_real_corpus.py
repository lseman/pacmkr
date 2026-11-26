#!/usr/bin/env python3
"""Replay real Arch/AUR metadata against isolated pacmkr/yay/paru processes.

No package installation, refresh, recipe evaluation or public requests occur.
Download the AUR dump separately; inputs are hashed in the result. wait4's
maximum child RSS is reported, not summed simultaneous process-tree memory.
"""
import argparse
import gzip
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import statistics
import subprocess
import tarfile
import tempfile
import threading
import time
from urllib.parse import parse_qs, unquote, urlparse


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def measured(command, env, launcher, measurement):
    def expired(*_):
        raise TimeoutError('benchmark process exceeded 120 seconds')
    with tempfile.TemporaryFile() as output, tempfile.TemporaryFile() as errors:
        previous = signal.signal(signal.SIGALRM, expired)
        process = subprocess.Popen([str(launcher), str(measurement), *command], env=env, stdout=output, stderr=errors, start_new_session=True)
        signal.alarm(120)
        try:
            _, status, _ = os.wait4(process.pid, 0)
            process.returncode = os.waitstatus_to_exitcode(status)
        except BaseException:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
            raise
        finally:
            signal.alarm(0)
            signal.signal(signal.SIGALRM, previous)
        elapsed, memory = measurement.read_text().split()
        output.seek(0)
        errors.seek(0)
        return process.returncode, output.read().decode(), errors.read().decode(), float(elapsed), int(memory)


def repository_packages(path):
    packages = {}
    with tarfile.open(path) as archive:
        for item in archive:
            if not item.name.endswith('/desc'):
                continue
            text = archive.extractfile(item).read().decode()
            fields = {}
            for section in text.split('\n\n'):
                lines = section.strip().splitlines()
                if lines and lines[0].startswith('%'):
                    fields[lines[0].strip('%')] = lines[1:]
            packages[fields['NAME'][0]] = fields
    return packages


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pacmkr', type=Path, required=True)
    parser.add_argument('--yay', type=Path, required=True)
    parser.add_argument('--paru', type=Path, required=True)
    parser.add_argument('--aur-dump', type=Path, required=True)
    parser.add_argument('--repository-dir', type=Path, default=Path('/var/lib/pacman/sync'))
    parser.add_argument('--repeats', type=int, default=5)
    parser.add_argument('--tools', nargs='+', choices=('pacmkr', 'yay', 'paru'),
                        default=['pacmkr', 'yay', 'paru'], help='tools to measure (default: all three)')
    parser.add_argument('--delay-ms', type=float, default=20)
    parser.add_argument('--foreign', type=int, default=500)
    parser.add_argument('--aur-updates', type=int, default=10,
                        help='real dependency-free AUR packages installed at an older version')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    catalog = {p['Name']: p for p in json.load(gzip.open(args.aur_dump))}
    repository_inputs = [args.repository_dir / (name + '.db') for name in ('core', 'extra', 'multilib')]
    repos = {}
    for path in repository_inputs:
        for name, package in repository_packages(path).items():
            repos.setdefault(name, package)
    stats = []
    package_names = gzip.compress(('\n'.join(sorted(catalog)) + '\n').encode())
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            query = parse_qs(urlparse(self.path).query)
            self.serve(query)
        def do_POST(self):
            body = self.rfile.read(int(self.headers.get('Content-Length', '0'))).decode()
            self.serve(parse_qs(body))
        def serve(self, query):
            kind = query.get('type', [''])[0]
            path = urlparse(self.path).path
            if path == '/packages.gz':
                time.sleep(args.delay_ms / 1000)
                stats.append({'path': self.path, 'results': len(catalog), 'bytes': len(package_names)})
                self.send_response(200)
                self.send_header('Content-Type', 'application/gzip')
                self.send_header('Content-Length', str(len(package_names)))
                self.end_headers()
                self.wfile.write(package_names)
                return
            if not kind:
                kind = 'search' if '/search/' in path else 'info' if '/info' in path else ''
            if kind == 'search':
                term = query.get('arg', [unquote(path.rsplit('/', 1)[-1])])[0].lower()
                by = query.get('by', ['name-desc'])[0]
                results = [p for p in catalog.values() if term in
                           (p['Name'] if by == 'name' else p['Name'] + ' ' + (p.get('Description') or '')).lower()]
                result_type = 'search'
            elif kind == 'info':
                names = query.get('arg[]', query.get('arg', []))
                results = [catalog[n] for n in names if n in catalog]
                result_type = 'multiinfo'
            else:
                stats.append({'path': self.path, 'error': 'unsupported endpoint'})
                self.send_error(400)
                return
            time.sleep(args.delay_ms / 1000)
            body = json.dumps({'version': 5, 'type': result_type, 'resultcount': len(results), 'results': results}).encode()
            stats.append({'path': self.path, 'method': self.command, 'query': query, 'results': len(results), 'bytes': len(body)})
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        def log_message(self, *_):
            pass
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    origin = f'http://127.0.0.1:{server.server_port}'
    report = {'method': __doc__, 'created_utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
              'platform': platform.platform(), 'python': platform.python_version(),
              'cpu_model': next((line.split(':', 1)[1].strip() for line in Path('/proc/cpuinfo').read_text().splitlines() if line.startswith('model name')), 'unknown'),
              'cpu_affinity': sorted(os.sched_getaffinity(0)), 'load_average_at_start': os.getloadavg(),
              'delay_ms_per_request': args.delay_ms, 'repeats': args.repeats,
              'inputs': {str(p): {'sha256': sha(p), 'bytes': p.stat().st_size} for p in [args.aur_dump, *repository_inputs]},
              'repository_packages': len(repos), 'aur_packages': len(catalog), 'tools': {}, 'results': []}
    try:
        with tempfile.TemporaryDirectory(prefix='pacmkr-real-bench-') as tmp:
            base = Path(tmp)
            launcher = base / 'measure'
            launcher_source = Path(__file__).with_name('benchmark_measure.c')
            subprocess.run(['cc', '-D_DEFAULT_SOURCE', '-O2', '-Wall', '-Wextra', '-Werror', str(launcher_source), '-o', str(launcher)], check=True)
            report['measurement_launcher_sha256'] = sha(launcher_source)
            for directory in ('root', 'db/local', 'db/sync', 'hooks', 'archives'):
                (base / directory).mkdir(parents=True)
            (base / 'db/local/ALPM_DB_VERSION').write_text('9\n')
            for path in repository_inputs:
                shutil.copyfile(path, base / 'db/sync' / path.name)
            installed_repo = sorted(repos)[:300]
            aur_updates = sorted(n for n, p in catalog.items() if n not in repos and
                                 not p['Version'].startswith('0') and
                                 not any(p.get(field) for field in ('Depends', 'MakeDepends', 'CheckDepends', 'Conflicts')))[:args.aur_updates]
            if len(aur_updates) != args.aur_updates or args.foreign < args.aur_updates:
                raise RuntimeError('insufficient dependency-free AUR packages or foreign count')
            installed_aur = aur_updates + sorted(n for n in catalog if n not in repos and n not in aur_updates)[:args.foreign - len(aur_updates)]
            repo_updates = set(installed_repo[:30])
            expected = repo_updates | set(aur_updates)
            for name in installed_repo + installed_aur:
                package = catalog.get(name)
                version = '0-1' if name in expected else repos[name]['VERSION'][0] if name in repos else package['Version']
                location = base / 'db/local' / (name + '-' + version)
                location.mkdir()
                (location / 'desc').write_text(f'%NAME%\n{name}\n\n%VERSION%\n{version}\n\n%ARCH%\nx86_64\n\n%DESC%\nbenchmark installed record\n\n%REASON%\n0\n\n')
            config = base / 'pacman.conf'
            config.write_text(f'[options]\nRootDir = {base}/root\nDBPath = {base}/db\nLogFile = {base}/pacman.log\nHookDir = {base}/hooks\nCacheDir = {base}/archives\nArchitecture = x86_64\nSigLevel = Never\n' +
                              ''.join(f'[{p.stem}]\nServer = file:///unused\n' for p in repository_inputs))
            report['installed'] = {'repository': len(installed_repo), 'aur': len(installed_aur), 'repo_updates': sorted(repo_updates), 'aur_updates': aur_updates,
                                   'scope': 'candidate preparation only; AUR update roots have no dependency edges; no refresh, download or build'}
            for tool in args.tools:
                binary = getattr(args, tool).resolve()
                report['tools'][tool] = {'binary': str(binary), 'sha256': sha(binary),
                                         'version': subprocess.run([str(binary), '--version'], capture_output=True, text=True).stdout.strip()}
                home = base / tool
                home.mkdir()
                env = os.environ | {'HOME': str(home), 'XDG_CONFIG_HOME': str(home / 'config'),
                                    'XDG_CACHE_HOME': str(home / 'cache'), 'XDG_STATE_HOME': str(home / 'state'),
                                    'PACMKR_AUR_ORIGIN': origin, 'TERM': 'dumb', 'NO_COLOR': '1', 'LC_ALL': 'C'}
                prefix = [str(binary), '--config', str(config)]
                if tool != 'pacmkr':
                    prefix += ['--aururl', origin, '--aurrpcurl', origin + '/rpc']
                for workload, query in [('search', 'firefox'), ('search', 'ripgrep'), ('search', 'hyprland'), ('upgrade_candidates', '')]:
                    commands = prefix + (['-Syu', '--dry-run'] if tool == 'pacmkr' else ['-Qu']) if workload == 'upgrade_candidates' else prefix + ['-Ss', query]
                    if workload == 'search' and tool in ('pacmkr', 'paru'):
                        commands += ['--limit', '100000']
                    for mode in ('fresh_metadata', 'persisted_metadata'):
                        samples = []
                        for iteration in range(args.repeats + (1 if mode == 'persisted_metadata' else 0)):
                            if mode == 'fresh_metadata':
                                for directory in ('cache', 'state'):
                                    shutil.rmtree(home / directory, ignore_errors=True)
                            start_request = len(stats)
                            code, stdout, stderr, elapsed, memory = measured(commands, env, launcher, base / 'measurement')
                            if code:
                                raise RuntimeError(f'{tool} {commands}: {code}\n{stdout}\n{stderr}')
                            requests = stats[start_request:]
                            if any('error' in r for r in requests):
                                raise RuntimeError(requests)
                            if workload == 'upgrade_candidates':
                                names = {name.removeprefix('aur/') for name in re.findall(r'^\s*((?:aur/)?[a-zA-Z0-9@._+\-]+)(?::|\s)[^\n]* -> ', stdout, re.M)}
                                if names != expected:
                                    raise RuntimeError(f'{tool} upgrade mismatch: {names ^ expected}\n{stdout}')
                            else:
                                names = set(re.findall(r'^(?:\S+)/([^\s]+)', stdout, re.M))
                                if not names:
                                    raise RuntimeError(f'{tool} search returned no packages: {stdout}')
                            sample = {'ms': elapsed, 'peak_rss_kib': memory,
                                      'requests': len(requests), 'response_bytes': sum(r['bytes'] for r in requests),
                                      'request_details': requests, 'result_names': sorted(names)}
                            if mode != 'persisted_metadata' or iteration:
                                samples.append(sample)
                        report['results'].append({'tool': tool, 'workload': workload, 'query': query, 'mode': mode,
                                                  'command': commands, 'median_ms': statistics.median(s['ms'] for s in samples),
                                                  'samples': samples})
                        print(tool, workload, query, mode, round(report['results'][-1]['median_ms'], 2), flush=True)
            # Identical search term, source corpora and generous limits; report
            # ranking/discovery differences instead of assuming equivalent sets.
            report['search_result_sets'] = {}
            for query in ('firefox', 'ripgrep', 'hyprland'):
                sets = {r['tool']: set(r['samples'][0]['result_names']) for r in report['results'] if r['query'] == query and r['mode'] == 'fresh_metadata'}
                common = set.intersection(*sets.values())
                if query == 'firefox' and any(names != common for names in sets.values()):
                    raise RuntimeError('firefox benchmark requires identical result sets across all tools')
                report['search_result_sets'][query] = {'intersection': sorted(common), 'counts': {t: len(s) for t, s in sets.items()},
                                                       'outside_intersection': {t: sorted(s - common) for t, s in sets.items()}}
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
