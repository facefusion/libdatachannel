import json
import os
import statistics
import sys

import matplotlib

matplotlib.use('Agg')
import matplotlib.pyplot as pyplot

# report.py report_dir
# Graphs from instrumented.json (counter measurements of instrumented builds), stats.json (matrix),
# regression.json (alternating regression runs) and live/ticks.json (the live run, if recorded).

report_dir = sys.argv[1]
data = json.load(open(os.path.join(report_dir, 'stats.json')))
stats, runs = data['stats'], data['runs']
builds = list(data['builds'])
COLORS = { 'master': '#c0392b', 'pr': '#2e7d32' }
LABELS = { 'master': 'master', 'pr': 'this PR', 'm1-timer-calls-dorecv': 'M1', 'm2-no-generation': 'M2', 'm3-no-minimum': 'M3', 'gnutls-master': 'GnuTLS master', 'gnutls-pr': 'GnuTLS PR', 'gnutls-m3-no-minimum': 'GnuTLS M3' }
pyplot.rcParams.update({ 'font.size': 11, 'axes.spines.top': False, 'axes.spines.right': False })


def label(build : str) -> str:
	return LABELS.get(build, build)


def color(build : str) -> str:
	return COLORS.get(build, '#7f8c8d')


def save(figure, name : str) -> None:
	figure.tight_layout()
	figure.savefig(os.path.join(report_dir, name), dpi = 100)
	pyplot.close(figure)


def median(build : str, scenario : str, field : str):
	values = [ outcome.get(field) for outcome in stats.get(build + '/' + scenario, []) if isinstance(outcome.get(field), (int, float)) and not isinstance(outcome.get(field), bool) ]
	return statistics.median(values) if values else None


def instrumented() -> None:
	path = os.path.join(report_dir, 'instrumented.json')
	if not os.path.exists(path):
		return
	measured = json.load(open(path))
	shown = list(measured)
	metrics = [ ('min_count', 'Lowest value of the receive counter\n(0 = balanced)'), ('max_waiting', 'Most receive tasks queued at once\n(both transports)'),
		('timers_acted', 'Retransmission timers that ran\na receive') ]
	figure, axes = pyplot.subplots(1, 3, figsize = (12, 4.8))
	for axis, (field, title) in zip(axes, metrics):
		width = 0.38
		for offset, drop in enumerate([ '0', '40' ]):
			heights = [ statistics.median(run[field] for run in measured[build][drop] if field in run) for build in shown ] # a run whose handshake failed has no counters
			drawn = axis.bar([ index + (offset - 0.5) * width for index in range(len(shown)) ], heights, width, color = [ color(build) for build in shown ], alpha = 0.55 if drop == '0' else 1.0,
				label = '%s%% of handshake packets lost' % drop)
			for bar, height in zip(drawn, heights):
				axis.text(bar.get_x() + bar.get_width() / 2, height, '%d' % height, ha = 'center', va = 'bottom' if height >= 0 else 'top', fontsize = 9)
		axis.axhline(0, color = '#555555', lw = 0.8)
		axis.set_xticks(range(len(shown)), [ label(build).replace('-', '-\n', 1) for build in shown ], fontsize = 9)
		axis.set_title(title, loc = 'left', fontweight = 'bold', fontsize = 10)
	axes[0].legend(fontsize = 8, loc = 'lower right')
	figure.suptitle('Instrumented builds (counters added for this measurement only): two peers, then 20000 messages (median of 3)', x = 0.01, ha = 'left', fontweight = 'bold', fontsize = 11)
	save(figure, '1-receive-counter.png')


def timers() -> None:
	shown = [ build for build in builds if not build.startswith('gnutls') ]
	figure, axis = pyplot.subplots(figsize = (12, 4.6))
	heights = [ median(build, 'lossy_handshake', 'timer_armed') or 0 for build in shown ]
	drawn = axis.bar(range(len(shown)), heights, 0.6, color = [ color(build) for build in shown ])
	for bar, height in zip(drawn, heights):
		axis.text(bar.get_x() + bar.get_width() / 2, height, '%d' % height, ha = 'center', va = 'bottom', fontsize = 10)
	axis.set_xticks(range(len(shown)), [ label(build) for build in shown ])
	axis.set_ylabel('timer re-arms (OpenSSL verbose log)')
	axis.set_title('Lossy handshake: how often the retransmission timer is armed (median of %d runs)' % runs, loc = 'left', fontweight = 'bold')
	save(figure, '3-timer-arms.png')


def handshake_outcome() -> None:
	figure, axes = pyplot.subplots(1, 2, figsize = (12, 4.6))
	heights = [ median(build, 'lossy_handshake', 'seconds') or 0 for build in builds ]
	opened = [ sum(1 for outcome in stats.get(build + '/lossy_handshake', []) if outcome.get('opened')) for build in builds ]
	drawn = axes[0].bar(range(len(builds)), heights, 0.6, color = [ color(build) for build in builds ])
	for bar, height, count in zip(drawn, heights, opened):
		axes[0].text(bar.get_x() + bar.get_width() / 2, height, '%.2f s\nopened %d/%d' % (height, count, runs), ha = 'center', va = 'bottom', fontsize = 9)
	axes[0].set_xticks(range(len(builds)), [ label(build).replace(' ', '\n', 1) for build in builds ], fontsize = 9)
	axes[0].set_title('Lossy handshake (8 DTLS packets dropped): time to open', loc = 'left', fontweight = 'bold', fontsize = 10)
	axes[0].set_ylim(0, max(heights) * 1.35 if heights else 1)
	for build in [ 'master', 'pr' ]:
		for index, outcome in enumerate(stats.get(build + '/silent_peer', [])):
			times = outcome.get('retransmissions_at', [])
			axes[1].scatter(times, [ (0 if build == 'master' else 1) + index * 0.08 ] * len(times), color = color(build), s = 28, label = label(build) if index == 0 else None)
			if outcome.get('failed_after'):
				axes[1].scatter([ outcome['failed_after'] ], [ (0 if build == 'master' else 1) + index * 0.08 ], color = color(build), marker = 'x', s = 60)
	axes[1].set_yticks([ 0.15, 1.15 ], [ 'master', 'this PR' ])
	axes[1].set_xlabel('seconds after the peer connections were created (x = failed)')
	axes[1].set_title('Peer that never answers: retransmissions until failure', loc = 'left', fontweight = 'bold', fontsize = 10)
	save(figure, '4-retransmissions.png')


def gnutls_cpu() -> None:
	shown = [ build for build in builds if build.startswith('gnutls') ]
	if not shown:
		return
	figure, axes = pyplot.subplots(1, 2, figsize = (12, 4.6))
	for axis, (scenario, field, title) in zip(axes, [ ('lossy_handshake', 'cpu_seconds_handshake', 'Lossy handshake (about 3 s)'), ('silent_peer', 'cpu_seconds', 'Peer that never answers (fails after 30 s)') ]):
		heights = [ median(build, scenario, field) or 0 for build in shown ]
		drawn = axis.bar(range(len(shown)), heights, 0.6, color = [ color(build.replace('gnutls-', '')) for build in shown ])
		for bar, height in zip(drawn, heights):
			axis.text(bar.get_x() + bar.get_width() / 2, height, '%.2f s' % height, ha = 'center', va = 'bottom', fontsize = 10)
		axis.set_xticks(range(len(shown)), [ label(build.replace('gnutls-', '')).replace('-', '-\n', 1) for build in shown ], fontsize = 9)
		axis.set_ylabel('process CPU seconds')
		axis.set_title(title, loc = 'left', fontweight = 'bold', fontsize = 10)
	figure.suptitle('GnuTLS: CPU used during the DTLS handshake (median of %d runs)' % runs, x = 0.01, ha = 'left', fontweight = 'bold', fontsize = 12)
	save(figure, '2-gnutls-cpu.png')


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
	path = os.path.join(report_dir, 'live', 'dtls-master-vs-pr-ticks.json')
	if not os.path.exists(path):
		return
	ticks = json.load(open(path))
	figure, axis = pyplot.subplots(figsize = (12, 4.6))
	for build, series in ticks.items():
		axis.plot([ tick['t'] for tick in series ], [ tick['timer_armed'] for tick in series ], color = COLORS.get(build, '#555555'), lw = 2, label = label(build))
	axis.set_xlabel('seconds')
	axis.set_ylabel('timer re-arms, cumulative')
	axis.legend()
	axis.set_title('Live: five lossy handshakes one after the other, retransmission timer re-arms', loc = 'left', fontweight = 'bold')
	save(figure, '6-live-timeline.png')


instrumented()
gnutls_cpu()
timers()
handshake_outcome()
regression = json.load(open(os.path.join(report_dir, 'regression.json')))
rounds = len(regression['pr']['messages'])


def regression_median(build : str, scenario : str, field : str) -> float:
	return statistics.median(result[field] for result in regression[build][scenario])


figure, axes = pyplot.subplots(1, 2, figsize = (12, 4.6))
for axis, (scenario, field, title, unit, fmt) in zip(axes, [ ('connect', 'seconds', 'Lossless handshake: created to DataChannel open', 'seconds', '%.3f'), ('messages', 'mbit_s', '20000 DataChannel messages of 1 KiB', 'Mbit/s', '%.1f') ]):
	for offset, build in enumerate([ 'master', 'pr' ]):
		height = regression_median(build, scenario, field)
		bar = axis.bar(offset, height, 0.6, color = COLORS[build])[0]
		axis.text(bar.get_x() + bar.get_width() / 2, height, fmt % height, ha = 'center', va = 'bottom', fontsize = 10)
	axis.set_xticks([ 0, 1 ], [ 'master', 'this PR' ])
	axis.set_ylabel(unit)
	axis.set_title(title, loc = 'left', fontweight = 'bold', fontsize = 10)
figure.suptitle('Regression, OpenSSL, no loss (median of %d alternating rounds)' % rounds, x = 0.01, ha = 'left', fontweight = 'bold', fontsize = 12)
save(figure, '5-regression.png')
live_timeline()
print('graphs written to', report_dir)
