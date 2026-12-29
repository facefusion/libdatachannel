import concurrent.futures
import json
import os
import signal
import subprocess
import sys

# run.py report_dir runs build=so_path ... [asan:build=so_path ...]
# Runs every DTLS scenario in a fresh process per run and build, 6 at a time. Records the exit status (a crash is a
# signal), whether the process finished before the deadline, the scenario result, and for builds
# prefixed with "asan:" whether AddressSanitizer reported an error.

HERE = os.path.dirname(os.path.abspath(__file__))
SCENARIOS = [ 'lossy_handshake', 'silent_peer', 'flood_after_loss' ]
ASAN_SCENARIOS = []
DEADLINE = 90
PARALLEL = 6

report_dir, runs = sys.argv[1], int(sys.argv[2])
builds = dict(argument.split('=', 1) for argument in sys.argv[3:])
os.makedirs(report_dir, exist_ok = True)


def sanitizer_environment() -> dict:
	libraries = [ subprocess.run([ 'gcc', '-print-file-name=' + name ], capture_output = True, text = True).stdout.strip() for name in ('libasan.so', 'libubsan.so') ]
	return dict(os.environ, LD_PRELOAD = ':'.join(libraries), ASAN_OPTIONS = 'detect_leaks=0:halt_on_error=1', UBSAN_OPTIONS = 'print_stacktrace=1')


def run_once(so_path : str, scenario : str, asan : bool) -> dict:
	environment = sanitizer_environment() if asan else None
	try:
		completed = subprocess.run([ sys.executable, os.path.join(HERE, 'scenario.py'), so_path, scenario ], capture_output = True, text = True, timeout = DEADLINE, env = environment)
		status, stdout, stderr, finished = completed.returncode, completed.stdout, completed.stderr, True
	except subprocess.TimeoutExpired as expired:
		status, stdout, stderr, finished = None, expired.stdout or '', expired.stderr or '', False
		stdout = stdout.decode() if isinstance(stdout, bytes) else stdout
		stderr = stderr.decode() if isinstance(stderr, bytes) else stderr
	results = [ json.loads(line) for line in stdout.splitlines() if line.startswith('{') and '"result"' in line ]
	result = results[0] if results else {}
	signal_name = signal.Signals(-status).name if status is not None and status < 0 else None
	sanitizer = next((line.strip() for line in stderr.splitlines() if 'ERROR: AddressSanitizer' in line or 'runtime error:' in line), None)
	return dict(result, exit_status = status, signal = signal_name, finished = finished, sanitizer = sanitizer)


# The scenarios mostly wait on DTLS timers and measure only their own process, so runs go in parallel
jobs = [ (build + '/' + scenario, index, so_path, build.startswith('asan:')) for build, so_path in builds.items() for scenario in (ASAN_SCENARIOS if build.startswith('asan:') else SCENARIOS) for index in range(runs) ]
stats = { key: [ None ] * runs for key, _, _, _ in jobs }
with concurrent.futures.ThreadPoolExecutor(PARALLEL) as executor:
	futures = { executor.submit(run_once, so_path, key.split('/', 1)[1], asan): (key, index) for key, index, so_path, asan in jobs }
	for future in concurrent.futures.as_completed(futures):
		key, index = futures[future]
		stats[key][index] = future.result()
		print(key, index, json.dumps(stats[key][index]), flush = True)

with open(os.path.join(report_dir, 'stats.json'), 'w') as file:
	json.dump({ 'runs': runs, 'builds': builds, 'stats': stats }, file, indent = 1)
