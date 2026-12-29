import json
import os
import statistics
import sys

import matplotlib

matplotlib.use('Agg')
import matplotlib.pyplot as pyplot

# report.py report_dir
# Graphs from stats.json (matrix), regression.json (alternating regression runs) and
# live/ticks.json (the live side-by-side run, if recorded).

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
	if outcome.get('signal') or not outcome.get('finished') or outcome.get('sanitizer') or 'error' in outcome:
		return False
	if scenario == 'frame_length':
		return bool(outcome.get('closed'))
	if scenario == 'handshake_flood':
		return bool(outcome.get('closed')) and outcome.get('response', '').startswith('HTTP/1.1 431')
	if scenario == 'fd_exhaustion':
		return outcome.get('accepted_after') == outcome.get('of') and outcome.get('cpu_percent_during', 100) < 50
	if scenario == 'large_message':
		return outcome.get('intact') == outcome.get('of')
	return True


def pass_rate(build : str, scenario : str) -> float:
	outcomes = stats.get(build + '/' + scenario, [])
	return 100 * sum(passed(scenario, outcome) for outcome in outcomes) / max(1, len(outcomes))


def median(build : str, scenario : str, field : str):
	values = [ outcome.get(field) for outcome in stats.get(build + '/' + scenario, []) if isinstance(outcome.get(field), (int, float)) and not isinstance(outcome.get(field), bool) ]
	return statistics.median(values) if values else None


def outcome_matrix() -> None:
	scenarios = [ ('frame_length', 'invalid frame length:\nconnection closed'), ('handshake_flood', 'endless headers:\nclosed with 431'),
		('fd_exhaustion', 'out of descriptors:\naccepts again, no busy loop'), ('large_message', '70 KB and 200 KB\nmessages intact') ]
	rows = builds + [ build for build in data['builds'] if build.startswith('asan:') ]
	grid = [ [ pass_rate(build, scenario) if (build + '/' + scenario) in stats else float('nan') for scenario, _ in scenarios ] for build in rows ]
	figure, axis = pyplot.subplots(figsize = (12, 1.2 + 0.55 * len(rows)))
	axis.imshow(grid, cmap = 'RdYlGn', vmin = 0, vmax = 100, aspect = 'auto')
	for row, values in enumerate(grid):
		for column, value in enumerate(values):
			axis.text(column, row, '—' if value != value else '%d%%' % value, ha = 'center', va = 'center', fontsize = 12, fontweight = 'bold')
	axis.set_xticks(range(len(scenarios)), [ title for _, title in scenarios ])
	axis.set_yticks(range(len(rows)), [ label(build).replace('asan:', 'ASan/UBSan: ') for build in rows ])
	axis.set_title('Runs that behave correctly, per build and mutant (%d runs each)' % runs, loc = 'left', fontweight = 'bold')
	axis.spines[:].set_visible(False)
	save(figure, '1-outcome-matrix.png')


def attacks() -> None:
	figure, axes = pyplot.subplots(1, 2, figsize = (12, 4.6))
	names = [ ('handshake_flood', 'endless headers'), ('frame_length', 'invalid frame length') ]
	for axis, (field, title, unit) in zip(axes, [ ('seconds', 'Connection open (20 s = gave up, still open)', 's'), ('cpu_seconds', 'CPU time of the process during the attack', 's') ]):
		for offset, build in enumerate([ 'master', 'pr' ]):
			heights = [ median(build, scenario, field) or 0 for scenario, _ in names ]
			drawn = axis.bar([ index + (offset - 0.5) * 0.4 for index in range(len(names)) ], heights, 0.4, color = COLORS[build], label = label(build))
			for bar, height in zip(drawn, heights):
				axis.text(bar.get_x() + bar.get_width() / 2, height, '%.2f %s' % (height, unit), ha = 'center', va = 'bottom', fontsize = 10)
		axis.set_xticks(range(len(names)), [ name for _, name in names ])
		axis.set_title(title, loc = 'left', fontweight = 'bold', fontsize = 11)
		axis.legend()
	figure.suptitle('Attacks on a WebSocketServer: 8 MiB of input (median of %d runs)' % runs, x = 0.01, ha = 'left', fontweight = 'bold')
	save(figure, '2-attacks.png')


def descriptors() -> None:
	shown = [ build for build in builds if build in ('master', 'pr') or 'resource' in build or 'wait' in build ]
	figure, axes = pyplot.subplots(1, 2, figsize = (12, 4.6))
	for axis, (field, title, fmt) in zip(axes, [ ('accepted_after', 'New clients accepted after descriptors are free again (of 20)', '%d'), ('cpu_percent_during', 'CPU while out of descriptors (%)', '%d%%') ]):
		heights = [ median(build, 'fd_exhaustion', field) or 0 for build in shown ]
		drawn = axis.bar(range(len(shown)), heights, 0.6, color = [ COLORS.get(build, '#7f8c8d') for build in shown ])
		for bar, height in zip(drawn, heights):
			axis.text(bar.get_x() + bar.get_width() / 2, height, fmt % height, ha = 'center', va = 'bottom', fontsize = 10)
		axis.set_xticks(range(len(shown)), [ label(build).replace('-', '-\n', 1) for build in shown ], fontsize = 9)
		axis.set_title(title, loc = 'left', fontweight = 'bold', fontsize = 11)
	figure.suptitle('WebSocketServer out of file descriptors for 1 s (median of %d runs)' % runs, x = 0.01, ha = 'left', fontweight = 'bold')
	save(figure, '3-descriptors.png')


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


def live_timeline() -> None:
	path = os.path.join(report_dir, 'live', 'ticks.json')
	if not os.path.exists(path):
		return
	ticks = json.load(open(path))
	figure, axes = pyplot.subplots(len(ticks), 1, figsize = (12, 3.2 * len(ticks)), sharex = True)
	for axis, (build, series) in zip(axes, ticks.items()):
		times = [ tick['t'] for tick in series ]
		rates = [ 0 ] + [ (b['pongs'] - a['pongs']) / max(0.01, b['t'] - a['t']) for a, b in zip(series, series[1:]) ]
		phase, began = None, None
		for tick in series + [ { 't': series[-1]['t'], 'phase': None } ]:
			if tick['phase'] != phase:
				if phase and phase != 'normal':
					axis.axvspan(began, tick['t'], color = '#dddddd', alpha = 0.7, lw = 0)
					if tick['t'] - began > 4: # short phases are too narrow for a label
						axis.text((began + tick['t']) / 2, 27, phase.replace('_', ' '), ha = 'center', va = 'top', fontsize = 9)
				phase, began = tick['phase'], tick['t']
		axis.plot(times, [ min(rate, 30) for rate in rates ], color = '#2a6f97', lw = 1.8, label = 'pings answered / s (10 expected; clipped at 30)')
		axis.set_ylim(0, 30)
		axis.set_ylabel('pings / s')
		cpu = axis.twinx()
		cpu.plot(times, [ tick['cpu_percent'] for tick in series ], color = COLORS.get(build, '#555555'), lw = 1.2, alpha = 0.8, label = 'CPU % of the process')
		cpu.set_ylim(0, 110)
		cpu.set_ylabel('CPU %')
		cpu.spines['right'].set_visible(True)
		axis.set_title(label(build), loc = 'left', fontweight = 'bold')
		lines = axis.get_legend_handles_labels()[0] + cpu.get_legend_handles_labels()[0]
		axis.legend(lines, [ line.get_label() for line in lines ], loc = 'upper right', fontsize = 9)
	axes[-1].set_xlabel('seconds (shaded: header flood, frame length, descriptor exhaustion, one after the other)')
	figure.suptitle('Live: a normal client pings through the server every 100 ms while the attacks run', x = 0.01, ha = 'left', fontweight = 'bold')
	save(figure, '6-live-timeline.png')


outcome_matrix()
attacks()
descriptors()
regression = json.load(open(os.path.join(report_dir, 'regression.json')))
rounds = len(regression['pr']['messages'])


def regression_median(build : str, scenario : str, field : str) -> float:
	return statistics.median(result[field] for result in regression[build][scenario])


bars('4-handshakes.png', 'Regression: complete WebSocket handshake, connect to 101 (median of %d alternating rounds of 300)' % rounds, 'ms',
	{ 'p50': { build: regression_median(build, 'handshakes', 'ms_p50') for build in [ 'master', 'pr' ] }, 'p95': { build: regression_median(build, 'handshakes', 'ms_p95') for build in [ 'master', 'pr' ] } }, '%.3f')
bars('5-messages.png', 'Regression: 20000 WebSocket messages of 1 KiB, echoed by the server (median of %d alternating rounds)' % rounds, 'Mbit/s',
	{ 'WebSocket': { build: regression_median(build, 'messages', 'mbit_s') for build in [ 'master', 'pr' ] } }, '%.1f')
live_timeline()
print('graphs written to', report_dir)
