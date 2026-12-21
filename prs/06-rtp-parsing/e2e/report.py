import json
import os
import statistics
import sys

import matplotlib

matplotlib.use('Agg')
import matplotlib.pyplot as pyplot

# report.py report_dir
# Graphs from stats.json (matrix), regression.json (alternating regression runs) and the live
# recording's ticks in live/, if recorded.

report_dir = sys.argv[1]
data = json.load(open(os.path.join(report_dir, 'stats.json')))
stats, runs = data['stats'], data['runs']
builds = list(data['builds'])
COLORS = { 'master': '#c0392b', 'pr': '#2e7d32' }
LABELS = { 'master': 'master', 'pr': 'this PR', 'm1-no-source-count': 'M1', 'm2-count-checked-last': 'M2', 'm3-sr-offset-24': 'M3', 'm4-rr-offset-4': 'M4' }
pyplot.rcParams.update({ 'font.size': 11, 'axes.spines.top': False, 'axes.spines.right': False })


def label(build : str) -> str:
	return LABELS.get(build, build)


def color(build : str) -> str:
	return COLORS.get(build, '#7f8c8d')


def save(figure, name : str) -> None:
	figure.tight_layout()
	figure.savefig(os.path.join(report_dir, name), dpi = 100)
	pyplot.close(figure)


def values(build : str, scenario : str, field):
	outcomes = stats.get(build + '/' + scenario, [])
	return [ field(outcome) if callable(field) else outcome.get(field) for outcome in outcomes if outcome.get('sent') ]


def median(build : str, scenario : str, field):
	found = [ value for value in values(build, scenario, field) if value is not None ]
	return statistics.median(found) if found else 0


def bar_panel(axis, scenario : str, field, title : str, unit : str, fmt : str) -> None:
	heights = [ median(build, scenario, field) for build in builds ]
	drawn = axis.bar(range(len(builds)), heights, 0.6, color = [ color(build) for build in builds ])
	for bar, height in zip(drawn, heights):
		axis.text(bar.get_x() + bar.get_width() / 2, height, fmt % height, ha = 'center', va = 'bottom', fontsize = 10)
	axis.set_xticks(range(len(builds)), [ label(build) for build in builds ])
	axis.set_ylabel(unit)
	axis.set_title(title, loc = 'left', fontweight = 'bold', fontsize = 10)


def delivered(outcome : dict):
	if not outcome.get('sent_after_attack'):
		return None
	return 100 * min(outcome['received_after_attack'], outcome['sent_after_attack']) / outcome['sent_after_attack']


figure, axes = pyplot.subplots(1, 2, figsize = (12, 4.6))
bar_panel(axes[0], 'sdes_once', 'longest_gap', 'Longest time without RTP', 'seconds', '%.2f s')
bar_panel(axes[1], 'sdes_once', 'cpu_seconds', 'Process CPU in the 8 s run', 'CPU seconds', '%.2f s')
figure.suptitle('One 4 KB SDES packet of 497 chunks, received while RTP flows (median of %d runs)' % runs, x = 0.01, ha = 'left', fontweight = 'bold', fontsize = 12)
save(figure, '1-sdes-once.png')

figure, axis = pyplot.subplots(figsize = (12, 4.6))
bar_panel(axis, 'sdes_repeated', delivered, 'RTP delivered while one such SDES packet arrives every second for 9 s (median of %d runs)' % runs, '% of RTP sent', '%.0f %%')
axis.set_ylim(0, 115)
save(figure, '2-sdes-repeated.png')

figure, axes = pyplot.subplots(1, 2, figsize = (12, 4.6))
bar_panel(axes[0], 'short_reports', delivered, 'RTP delivered', '% of RTP sent', '%.0f %%')
axes[0].set_ylim(0, 115)
crashed = [ sum(1 for outcome in stats.get(build + '/short_reports', []) if outcome.get('signal') or not outcome.get('finished')) for build in builds ]
drawn = axes[1].bar(range(len(builds)), crashed, 0.6, color = [ color(build) for build in builds ])
for bar, height in zip(drawn, crashed):
	axes[1].text(bar.get_x() + bar.get_width() / 2, height, '%d of %d' % (height, runs), ha = 'center', va = 'bottom', fontsize = 10)
axes[1].set_xticks(range(len(builds)), [ label(build) for build in builds ])
axes[1].set_ylim(0, runs + 1)
axes[1].set_title('Runs that crashed or hung', loc = 'left', fontweight = 'bold', fontsize = 10)
figure.suptitle('Sender and receiver reports 4 bytes shorter than their report count, 100 a second for 5 s', x = 0.01, ha = 'left', fontweight = 'bold', fontsize = 12)
save(figure, '3-short-reports.png')

regression = json.load(open(os.path.join(report_dir, 'regression.json')))
rounds = len(regression['pr']['rtp'])
figure, axes = pyplot.subplots(1, 2, figsize = (12, 4.6))
panels = [ ('valid_rtcp', lambda result: result['rtcp_forwarded'], 'Valid SR + SDES compounds forwarded to the track (50 sent)', 'packets', '%.0f'),
	('rtp', lambda result: result['packets_per_second'], '20000 RTP packets of 112 bytes', 'packets per second', '%.0f') ]
for axis, (scenario, field, title, unit, fmt) in zip(axes, panels):
	for offset, build in enumerate([ 'master', 'pr' ]):
		height = statistics.median(field(result) for result in regression[build][scenario])
		bar = axis.bar(offset, height, 0.6, color = COLORS[build])[0]
		axis.text(bar.get_x() + bar.get_width() / 2, height, fmt % height, ha = 'center', va = 'bottom', fontsize = 10)
	axis.set_xticks([ 0, 1 ], [ 'master', 'this PR' ])
	axis.set_ylabel(unit)
	axis.set_title(title, loc = 'left', fontweight = 'bold', fontsize = 10)
figure.suptitle('Regression (median of %d alternating rounds)' % rounds, x = 0.01, ha = 'left', fontweight = 'bold', fontsize = 12)
save(figure, '4-regression.png')

path = os.path.join(report_dir, 'live', 'rtcp-master-vs-pr-ticks.json')
if os.path.exists(path):
	ticks = json.load(open(path))
	figure, axis = pyplot.subplots(figsize = (12, 4.6))
	for build, series in ticks.items():
		axis.plot([ tick['t'] for tick in series ], [ tick['received'] for tick in series ], color = COLORS.get(build, '#555555'), lw = 2, label = label(build) + ': received')
	if ticks:
		series = list(ticks.values())[0]
		axis.plot([ tick['t'] for tick in series ], [ tick['sent'] for tick in series ], color = '#555555', lw = 1, ls = '--', label = 'sent')
	for second in range(1, 10):
		axis.axvline(second, color = '#999999', lw = 0.6, ls = ':')
	axis.set_xlabel('seconds (dotted: an SDES packet of 497 chunks arrives)')
	axis.set_ylabel('RTP packets, cumulative')
	axis.legend()
	axis.set_title('Live: RTP received while an oversized SDES packet arrives every second', loc = 'left', fontweight = 'bold')
	save(figure, '5-live-timeline.png')
print('graphs written to', report_dir)
