import json
import os
import statistics
import subprocess
import sys

# run.py report_dir runs build=so_path ...
# Runs every scenario against every build, one at a time, and writes stats.json, stats.csv and
# the timelines of one streamed run per build and close scenario.

HERE = os.path.dirname(os.path.abspath(__file__))
SCENARIOS = [ 'dc_close_full', 'ws_close_full', 'dc_cycles', 'dc_bulk', 'ws_bulk', 'dc_latency' ]
CLOSE_SCENARIOS = [ 'dc_close_full', 'ws_close_full' ]

report_dir, runs = sys.argv[1], int(sys.argv[2])
builds = dict(argument.split('=', 1) for argument in sys.argv[3:])
os.makedirs(report_dir, exist_ok = True)


def receive(so_path : str, scenario : str, stream : bool = False):
	command = [ sys.executable, os.path.join(HERE, 'receiver.py'), so_path, scenario ] + ([ 'stream' ] if stream else [])
	try:
		output = subprocess.run(command, capture_output = True, text = True, timeout = 120).stdout
	except subprocess.TimeoutExpired as expired:
		output = expired.stdout.decode() if isinstance(expired.stdout, bytes) else (expired.stdout or '')
		return [], { 'error': 'receiver timed out' }
	lines = [ json.loads(line) for line in output.splitlines() if line.startswith('{') ]
	ticks = [ line for line in lines if line.get('type') == 'tick' ]
	results = [ line for line in lines if line.get('type') == 'result' ]
	return ticks, (results[0] if results else { 'error': 'no result' })


stats = {}
timelines = {}
for build, so_path in builds.items():
	for scenario in SCENARIOS:
		key = build + '/' + scenario
		stats[key] = []
		for run in range(runs):
			_, result = receive(so_path, scenario)
			stats[key].append(result)
			print(key, run, json.dumps({ k: v for k, v in result.items() if k not in ('cycles', 'baseline', 'after_close') }), flush = True)
	for scenario in CLOSE_SCENARIOS:
		ticks, result = receive(so_path, scenario, stream = True)
		timelines[build + '/' + scenario] = { 'ticks': ticks, 'result': result }

with open(os.path.join(report_dir, 'stats.json'), 'w') as file:
	json.dump({ 'runs': runs, 'builds': builds, 'stats': stats }, file, indent = 1)
with open(os.path.join(report_dir, 'timelines.json'), 'w') as file:
	json.dump(timelines, file)


def median(values):
	values = [ value for value in values if value is not None ]
	return round(statistics.median(values), 3) if values else None


rows = [ 'build,scenario,runs,errors,recovered,recovery_ms,max_gap_after_close_ms,queued_readable_after_close,cycles_survived,teardown_returned,teardown_s,mbit_s,latency_p50_ms,latency_p95_ms' ]
for key, results in stats.items():
	build, scenario = key.split('/')
	errors = sum(1 for result in results if 'error' in result)
	recovered = sum(1 for result in results if result.get('recovered'))
	teardown = sum(1 for result in results if result.get('teardown_returned'))
	rows.append(','.join(str(value) for value in [ build, scenario, len(results), errors, recovered if scenario in CLOSE_SCENARIOS else '',
		median([ r.get('recovery_ms') for r in results ]), median([ r.get('max_gap_after_close_ms') for r in results ]),
		median([ r.get('queued_readable_after_close') for r in results ]), median([ r.get('cycles_survived') for r in results ]),
		teardown, median([ r.get('teardown_s') for r in results ]), median([ r.get('mbit_s') for r in results ]),
		median([ r.get('latency_p50_ms') for r in results ]), median([ r.get('latency_p95_ms') for r in results ]) ]))
with open(os.path.join(report_dir, 'stats.csv'), 'w') as file:
	file.write('\n'.join(rows) + '\n')
print('\n'.join(rows))
