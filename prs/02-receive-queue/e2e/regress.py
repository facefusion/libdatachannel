import json
import os
import subprocess
import sys

# regress.py report_dir rounds master_so pr_so
# Regression scenarios only, master and PR alternating, so both see the same machine load.

HERE = os.path.dirname(os.path.abspath(__file__))
report_dir, rounds, builds = sys.argv[1], int(sys.argv[2]), { 'master': sys.argv[3], 'pr': sys.argv[4] }
results = { build + '/' + scenario: [] for build in builds for scenario in [ 'dc_bulk', 'ws_bulk', 'dc_latency' ] }
for round_index in range(rounds):
	for scenario in [ 'dc_bulk', 'ws_bulk', 'dc_latency' ]:
		for build in (builds if round_index % 2 == 0 else dict(reversed(list(builds.items())))):
			output = subprocess.run([ sys.executable, os.path.join(HERE, 'receiver.py'), builds[build], scenario ], capture_output = True, text = True, timeout = 120).stdout
			result = [ json.loads(line) for line in output.splitlines() if '"result"' in line ][0]
			results[build + '/' + scenario].append(result)
			print(round_index, build, scenario, result.get('mbit_s'), result.get('latency_p50_ms'), result.get('latency_p95_ms'), flush = True)
with open(os.path.join(report_dir, 'regression.json'), 'w') as file:
	json.dump(results, file, indent = 1)
