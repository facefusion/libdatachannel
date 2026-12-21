import json
import os
import statistics
import sys

import matplotlib

matplotlib.use('Agg')
import matplotlib.pyplot as pyplot

# report.py report_dir
# Draws the graphs from stats.json and timelines.json: master vs PR, plus the mutants where they
# show which part of the fix each test depends on.

report_dir = sys.argv[1]
with open(os.path.join(report_dir, 'stats.json')) as file:
	data = json.load(file)
with open(os.path.join(report_dir, 'timelines.json')) as file:
	timelines = json.load(file)
stats = data['stats']
builds = list(data['builds'])
COLORS = { 'master': '#c0392b', 'pr': '#2e7d32' }
LABELS = { 'master': 'master', 'pr': 'this PR' }
PHASES = { 'flooding': '#f3e5ab', 'closed': '#e1d5f0' }
pyplot.rcParams.update({ 'font.size': 11, 'axes.spines.top': False, 'axes.spines.right': False })


def save(figure, name : str) -> None:
	figure.savefig(os.path.join(report_dir, name), dpi = 100) # 12 in wide at 100 dpi: 1200 px
	pyplot.close(figure)


def color(build : str) -> str:
	return COLORS.get(build, '#7f8c8d')


def label(build : str) -> str:
	return LABELS.get(build, build)


def timeline(scenario : str, name : str, title : str) -> None:
	figure, axes = pyplot.subplots(2, 1, figsize = (12, 6.5), sharex = True)
	for index, build in enumerate([ 'master', 'pr' ]):
		ticks = timelines.get(build + '/' + scenario, {}).get('ticks', [])
		axis = axes[index]
		for phase, shade in PHASES.items():
			times = [ tick['t'] for tick in ticks if tick['phase'] == phase ]
			if times:
				axis.axvspan(min(times), max(times) + 0.1, color = shade, lw = 0)
		axis.plot([ tick['t'] for tick in ticks ], [ tick['rate'] for tick in ticks ], color = color(build), lw = 2)
		axis.set_ylabel('live messages / s')
		axis.set_title(label(build), loc = 'left', fontweight = 'bold', color = color(build))
		axis.set_ylim(0, 260)
		peak = max(ticks, key = lambda tick: tick['rate']) if ticks else None
		if peak and peak['rate'] > 260:
			axis.annotate('burst of held-back pings: %d / s' % peak['rate'], xy = (peak['t'], 255), xytext = (peak['t'] + 0.3, 235), fontsize = 10, arrowprops = { 'arrowstyle': '->' })
	axes[1].set_xlabel('seconds (yellow: unread channel flooded and full, purple: after close())')
	figure.suptitle(title, x = 0.01, ha = 'left', fontsize = 14, fontweight = 'bold')
	figure.tight_layout()
	save(figure, name)


def recovered_rate(build : str, scenario : str) -> float:
	results = stats.get(build + '/' + scenario, [])
	return 100 * sum(1 for result in results if result.get('recovered')) / max(1, len(results))


def mutation_matrix(name : str) -> None:
	figure, axis = pyplot.subplots(figsize = (12, 5.5))
	width = 0.38
	for offset, (scenario, title) in enumerate([ ('dc_close_full', 'DataChannel'), ('ws_close_full', 'WebSocket') ]):
		values = [ recovered_rate(build, scenario) for build in builds ]
		bars = axis.bar([ index + (offset - 0.5) * width for index in range(len(builds)) ], values, width, label = title,
			color = [ '#2a6f97', '#8e5572' ][offset])
		for bar, value in zip(bars, values):
			axis.text(bar.get_x() + bar.get_width() / 2, value + 2, '%d%%' % value, ha = 'center', fontsize = 10)
	axis.set_xticks(range(len(builds)), [ label(build) for build in builds ], rotation = 12)
	axis.set_ylim(0, 115)
	axis.set_ylabel('runs where other traffic resumed after close() (%)')
	axis.legend(loc = 'upper left')
	axis.set_title('Recovery after close(), per build and mutant (%d runs each)' % data['runs'], loc = 'left', fontweight = 'bold')
	figure.tight_layout()
	save(figure, name)


def bars(name : str, title : str, ylabel : str, values : dict, fmt : str = '%.1f') -> None:
	figure, axis = pyplot.subplots(figsize = (12, 5))
	names = list(values)
	groups = [ build for build in [ 'master', 'pr' ] if build in builds ]
	width = 0.8 / len(groups)
	for offset, build in enumerate(groups):
		heights = [ values[name][build] or 0 for name in names ]
		drawn = axis.bar([ index + (offset - (len(groups) - 1) / 2) * width for index in range(len(names)) ], heights, width, label = label(build), color = color(build))
		for bar, height in zip(drawn, heights):
			axis.text(bar.get_x() + bar.get_width() / 2, height, fmt % height, ha = 'center', va = 'bottom', fontsize = 10)
	axis.set_xticks(range(len(names)), names)
	axis.set_ylabel(ylabel)
	axis.legend()
	axis.set_title(title, loc = 'left', fontweight = 'bold')
	figure.tight_layout()
	save(figure, name)


def median(build : str, scenario : str, field : str):
	values = [ result.get(field) for result in stats.get(build + '/' + scenario, []) if result.get(field) is not None ]
	return statistics.median(values) if values else None


timeline('dc_close_full', '1-datachannel-timeline.png', 'DataChannel: four live channels while a fifth is flooded, unread, then closed')
timeline('ws_close_full', '2-websocket-timeline.png', 'WebSocket: a live socket while another socket of the server is flooded, unread, then closed')
mutation_matrix('3-mutation-matrix.png')
bars('4-cycles.png', 'Flood-and-close cycles on one peer connection before the other channels stall (of 20)', 'cycles survived (median)',
	{ 'cycles survived': { build: median(build, 'dc_cycles', 'cycles_survived') for build in builds } }, '%d')
bars('5-teardown.png', 'Runs where deleting the peer connection / server returned within 10 s', 'runs (%)',
	{ scenario: { build: 100 * sum(1 for r in stats.get(build + '/' + scenario, []) if r.get('teardown_returned')) / max(1, len(stats.get(build + '/' + scenario, []))) for build in builds }
	for scenario in [ 'dc_cycles', 'dc_bulk', 'ws_bulk', 'dc_latency' ] }, '%d%%')
regression_path = os.path.join(report_dir, 'regression.json')
regression = json.load(open(regression_path)) if os.path.exists(regression_path) else {}


def regression_median(build : str, scenario : str, field : str):
	values = [ result.get(field) for result in regression.get(build + '/' + scenario, []) if result.get(field) is not None ]
	return statistics.median(values) if values else None


rounds = len(regression.get('pr/dc_bulk', []))
bars('6-throughput.png', 'Regression: 20000 messages of 1 KiB, read by callback (median of %d alternating runs)' % rounds, 'Mbit/s',
	{ 'DataChannel': { build: regression_median(build, 'dc_bulk', 'mbit_s') for build in [ 'master', 'pr' ] },
	'WebSocket': { build: regression_median(build, 'ws_bulk', 'mbit_s') for build in [ 'master', 'pr' ] } })
bars('7-latency.png', 'Regression: one-way latency of 100 Hz pings on an idle DataChannel (median of %d alternating runs)' % rounds, 'ms',
	{ 'p50': { build: regression_median(build, 'dc_latency', 'latency_p50_ms') for build in [ 'master', 'pr' ] },
	'p95': { build: regression_median(build, 'dc_latency', 'latency_p95_ms') for build in [ 'master', 'pr' ] } }, '%.3f')
print('graphs written to', report_dir)
