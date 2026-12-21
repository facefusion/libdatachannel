import json
import os
import subprocess
import sys

# regress.py report_dir rounds master_so pr_so
# Runs the regression scenarios with master and the PR alternating, so both see the same load.

HERE = os.path.dirname(os.path.abspath(__file__))
report_dir, rounds, builds = sys.argv[1], int(sys.argv[2]), { 'master': sys.argv[3], 'pr': sys.argv[4] }
results = { build: { 'handshakes': [], 'messages': [] } for build in builds }
for index in range(rounds):
	order = list(builds) if index % 2 == 0 else list(reversed(list(builds)))
	for build in order:
		for scenario in ('handshakes', 'messages'):
			completed = subprocess.run([ sys.executable, os.path.join(HERE, 'scenario.py'), builds[build], scenario ], capture_output = True, text = True, timeout = 120)
			result = json.loads([ line for line in completed.stdout.splitlines() if '"result"' in line ][0])
			results[build][scenario].append(result)
			print(index, build, scenario, json.dumps(result), flush = True)
with open(os.path.join(report_dir, 'regression.json'), 'w') as file:
	json.dump(results, file, indent = 1)
