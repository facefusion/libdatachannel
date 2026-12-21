import json
import os
import statistics
import sys

import matplotlib

matplotlib.use('Agg')
import matplotlib.pyplot as pyplot

# report.py report_dir
# Graphs from stats.json: the outcome of every bug scenario per build and mutant, then master vs PR
# in detail, and the regression scenarios.

report_dir = sys.argv[1]
data = json.load(open(os.path.join(report_dir, 'stats.json')))
stats, runs = data['stats'], data['runs']
builds = [ build for build in data['builds'] if not build.startswith('asan:') ]
COLORS = { 'master': '#c0392b', 'pr': '#2e7d32' }
LABELS = { 'master': 'master', 'pr': 'this PR' }
pyplot.rcParams.update({ 'font.size': 11, 'axes.spines.top': False, 'axes.spines.right': False })


def label(build : str) -> str:
	return LABELS.get(build, build)


def save(figure, name : str) -> None:
	figure.tight_layout()
	figure.savefig(os.path.join(report_dir, name), dpi = 100)
	pyplot.close(figure)


def passed(scenario : str, outcome : dict) -> bool:
	if outcome.get('signal') or not outcome.get('finished') or outcome.get('sanitizer'):
		return False
	if scenario.startswith('interceptor'):
		return outcome.get('correct') == outcome.get('expected') and outcome.get('wrong') == 0
	if scenario == 'cleanup':
		return bool(outcome.get('returned')) and outcome.get('state_closed_with_pointer', 0) > 0
	if scenario == 'exit':
		return outcome.get('exit_status') == 0
	return 'error' not in outcome


def pass_rate(build : str, scenario : str) -> float:
	outcomes = stats.get(build + '/' + scenario, [])
	return 100 * sum(passed(scenario, outcome) for outcome in outcomes) / max(1, len(outcomes))


def outcome_matrix() -> None:
	scenarios = [ ('interceptor_1', 'interceptor\n1 track'), ('interceptor_2', 'interceptor\n2 tracks'), ('cleanup', 'rtcCleanup(): returns,\ncallbacks get user pointer'), ('exit', 'exit with\nlive objects') ]
	asan_builds = [ build for build in data['builds'] if build.startswith('asan:') ]
	rows = builds + asan_builds
	grid = [ [ pass_rate(build, scenario) if (build + '/' + scenario) in stats else float('nan') for scenario, _ in scenarios ] for build in rows ]
	figure, axis = pyplot.subplots(figsize = (12, 1.2 + 0.55 * len(rows)))
	axis.imshow(grid, cmap = 'RdYlGn', vmin = 0, vmax = 100, aspect = 'auto')
	for row, values in enumerate(grid):
		for column, value in enumerate(values):
			axis.text(column, row, '—' if value != value else '%d%%' % value, ha = 'center', va = 'center', fontsize = 12, fontweight = 'bold')
	axis.set_xticks(range(len(scenarios)), [ title for _, title in scenarios ])
	axis.set_yticks(range(len(rows)), [ label(build).replace('asan:', 'ASan: ') for build in rows ])
	axis.set_title('Runs that behave correctly, per build and mutant (%d runs each)' % runs, loc = 'left', fontweight = 'bold')
	axis.spines[:].set_visible(False)
	save(figure, '1-outcome-matrix.png')


def median(build : str, scenario : str, field : str):
	values = [ outcome.get(field) for outcome in stats.get(build + '/' + scenario, []) if isinstance(outcome.get(field), (int, float)) ]
	return statistics.median(values) if values else None


def interceptor() -> None:
	figure, axis = pyplot.subplots(figsize = (12, 5))
	groups = [ ('interceptor_1', '1 track'), ('interceptor_2', '2 tracks') ]
	width = 0.2
	for index, (scenario, title) in enumerate(groups):
		for offset, build in enumerate([ 'master', 'pr' ]):
			outcomes = stats.get(build + '/' + scenario, [])
			crashed = sum(1 for outcome in outcomes if outcome.get('signal'))
			correct = median(build, scenario, 'correct') or 0
			wrong = median(build, scenario, 'wrong') or 0
			x = index + (offset - 0.5) * 2.2 * width
			axis.bar(x - width / 2, correct, width, color = '#2e7d32', label = 'correct' if index == 0 and offset == 0 else None)
			axis.bar(x + width / 2, wrong, width, color = '#c0392b', label = 'wrong (dropped or replaced packet arrived as sent)' if index == 0 and offset == 0 else None)
			caption = label(build) + ('\ncrashed %d/%d' % (crashed, len(outcomes)) if crashed else '')
			axis.text(x, -32, caption, ha = 'center', va = 'top', fontsize = 10)
	expected = median('pr', 'interceptor_2', 'expected') or 300
	axis.axhline(expected, color = '#555555', lw = 1, ls = '--')
	axis.text(1.45, expected + 4, 'expected with 2 tracks', ha = 'right', fontsize = 9)
	axis.set_xticks(range(len(groups)), [ title for _, title in groups ])
	axis.tick_params(axis = 'x', pad = 38)
	axis.set_ylabel('packets (median of runs)')
	axis.legend(loc = 'upper left')
	axis.set_title('Media interceptor: callback drops every 4th packet and replaces another, forwards the rest', loc = 'left', fontweight = 'bold')
	save(figure, '2-interceptor.png')


def bars(name : str, title : str, ylabel : str, values : dict, fmt : str) -> None:
	figure, axis = pyplot.subplots(figsize = (12, 4.6))
	names = list(values)
	for offset, build in enumerate([ 'master', 'pr' ]):
		heights = [ values[name][build] or 0 for name in names ]
		drawn = axis.bar([ index + (offset - 0.5) * 0.4 for index in range(len(names)) ], heights, 0.4, color = COLORS[build], label = label(build))
		for bar, height in zip(drawn, heights):
			axis.text(bar.get_x() + bar.get_width() / 2, height, fmt % height, ha = 'center', va = 'bottom', fontsize = 10)
	axis.set_xticks(range(len(names)), names)
	axis.set_ylabel(ylabel)
	axis.legend()
	axis.set_title(title, loc = 'left', fontweight = 'bold')
	save(figure, name)


outcome_matrix()
interceptor()
bars('3-cleanup.png', 'rtcCleanup() with live objects and callbacks: time until it returns (20 s = deadline, never returned)', 'seconds (median)',
	{ 'rtcCleanup()': { build: median(build, 'cleanup', 'seconds') for build in [ 'master', 'pr' ] } }, '%.2f')
bars('4-exit.png', 'Process exit with live objects: runs that exit cleanly', 'runs (%)',
	{ 'Release': { build: pass_rate(build, 'exit') for build in [ 'master', 'pr' ] }, 'ASan': { build: pass_rate('asan:' + build, 'exit') for build in [ 'master', 'pr' ] } }, '%d%%')
regression = json.load(open(os.path.join(report_dir, 'regression.json')))


def regression_median(build : str, scenario : str, field : str) -> float:
	return statistics.median(result[field] for result in regression[build][scenario])


rounds = len(regression['pr']['messages'])
bars('5-churn.png', 'Regression: create, connect and delete a peer connection pair (median of %d alternating rounds)' % rounds, 'ms per pair',
	{ 'p50': { build: regression_median(build, 'churn', 'pair_ms_p50') for build in [ 'master', 'pr' ] }, 'p95': { build: regression_median(build, 'churn', 'pair_ms_p95') for build in [ 'master', 'pr' ] } }, '%.1f')
bars('6-messages.png', 'Regression: 20000 DataChannel messages of 1 KiB through the C API (median of %d alternating rounds)' % rounds, 'Mbit/s',
	{ 'DataChannel': { build: regression_median(build, 'messages', 'mbit_s') for build in [ 'master', 'pr' ] } }, '%.1f')
print('graphs written to', report_dir)
