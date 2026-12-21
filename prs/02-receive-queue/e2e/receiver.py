import ctypes
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import rtc

# receiver.py so_path scenario [stream]
# Runs one scenario against one build. The sender runs in its own process with the same build.
# Prints JSON lines: {"type": "tick", ...} every 100 ms when "stream" is given, and one
# {"type": "result", ...} at the end.
#
# Scenarios:
#   dc_close_full  a DataChannel is flooded and never read, then closed; four other channels of
#                  the same peer connection carry pings at 50 Hz the whole time
#   dc_cycles      the same on one peer connection, 20 times in a row with fresh channels
#   ws_close_full  a server-side WebSocket is flooded and never read, then closed; a second
#                  WebSocket of the same server carries pings at 50 Hz
#   dc_bulk        regression: 20000 messages of 1 KiB on a DataChannel read by callback
#   ws_bulk        regression: the same on a WebSocket
#   dc_latency     regression: 1000 pings at 100 Hz on an idle DataChannel

HERE = os.path.dirname(os.path.abspath(__file__))
QUEUE_LIMIT = 1024
FLOOD = 3000
LIVE_STREAMS = [ 10, 11, 12, 13 ]
FLOOD_STREAM = 1

so_path, scenario = sys.argv[1], sys.argv[2]
streaming = len(sys.argv) > 3 and sys.argv[3] == 'stream'
library = rtc.load(so_path)
output_lock = threading.Lock()
start = time.monotonic()
arrivals = [] # (monotonic seconds since start, one-way latency ms) of live messages
arrivals_lock = threading.Lock()
phase = 'connecting'


def emit(**message) -> None:
	with output_lock:
		sys.stdout.write(json.dumps(message) + '\n')
		sys.stdout.flush()


def now() -> float:
	return time.monotonic() - start


def on_live(identifier : int, data : int, size : int, pointer : int) -> None:
	if size >= 12:
		sent_ns = struct.unpack('<q', ctypes.string_at(data, 8))[0]
		with arrivals_lock:
			arrivals.append((now(), (time.time_ns() - sent_ns) / 1e6))


live_callback = rtc.MESSAGE_CALLBACK(on_live)


def live_count(since : float) -> int:
	with arrivals_lock:
		return sum(1 for arrival, _ in arrivals if arrival >= since)


def ticker(queued) -> None:
	while streaming:
		time.sleep(0.1)
		emit(type = 'tick', t = round(now(), 2), phase = phase, rate = live_count(now() - 0.1) * 10, queued = queued())


def start_sender() -> rtc.Line:
	server = socket.socket()
	server.bind(('127.0.0.1', 0))
	server.listen(1)
	process = subprocess.Popen([ sys.executable, os.path.join(HERE, 'sender.py'), so_path, str(server.getsockname()[1]) ])
	connection, _ = server.accept()
	return rtc.Line(connection), process


def connect_peer(line : rtc.Line, streams : list):
	peer = rtc.create_peer(library)
	gathered = threading.Event()
	callback = rtc.gathering_callback(gathered)
	library.rtcSetGatheringStateChangeCallback(peer, callback)
	channels = { stream: rtc.negotiated_channel(library, peer, label, stream) for label, stream in streams }
	sdp = rtc.local_description(library, peer, 'offer', gathered)
	line.send(cmd = 'offer', sdp = sdp, channels = streams)
	answer = line.receive()
	library.rtcSetRemoteDescription(peer, answer['sdp'].encode(), b'answer')
	opened = rtc.wait_until(lambda: all(library.rtcIsOpen(channel) for channel in channels.values()), 10)
	return peer, channels, opened, callback


def drain(identifier : int) -> int:
	buffer = ctypes.create_string_buffer(65536)
	count = 0
	deadline = time.monotonic() + 5
	while time.monotonic() < deadline:
		size = ctypes.c_int(len(buffer))
		if library.rtcReceiveMessage(identifier, buffer, ctypes.byref(size)) >= 0:
			count += 1
		elif library.rtcGetAvailableAmount(identifier) <= 0:
			time.sleep(0.05)
			if library.rtcGetAvailableAmount(identifier) <= 0:
				break
	return count


def timed(function, timeout : float):
	# Runs a call that may block on a stuck library thread; returns (finished, seconds)
	done = threading.Event()
	began = time.monotonic()
	threading.Thread(target = lambda: (function(), done.set()), daemon = True).start()
	finished = done.wait(timeout)
	return finished, round(time.monotonic() - began, 3)


def recovery(closed_at : float, window : float = 5) -> dict:
	# How live traffic behaved after the close
	time.sleep(window)
	with arrivals_lock:
		after = [ arrival for arrival, _ in arrivals if arrival >= closed_at ]
	return { 'recovered': len(after) > 0, 'recovery_ms': round((after[0] - closed_at) * 1000, 1) if after else None, 'live_after_close': len(after) }


def latency_stats(since : float, until : float) -> dict:
	with arrivals_lock:
		values = sorted(latency for arrival, latency in arrivals if since <= arrival < until)
	if not values:
		return { 'latency_p50_ms': None, 'latency_p95_ms': None, 'count': 0 }
	return { 'latency_p50_ms': round(values[len(values) // 2], 3), 'latency_p95_ms': round(values[int(len(values) * 0.95)], 3), 'count': len(values) }


def max_gap(since : float, until : float) -> float:
	with arrivals_lock:
		times = [ since ] + [ arrival for arrival, _ in arrivals if since <= arrival < until ] + [ until ]
	return round(max(b - a for a, b in zip(times, times[1:])) * 1000, 1)


def scenario_dc_close_full(line : rtc.Line) -> dict:
	global phase
	streams = [ ('flood', FLOOD_STREAM) ] + [ ('live%d' % stream, stream) for stream in LIVE_STREAMS ]
	peer, channels, opened, _ = connect_peer(line, streams)
	if not opened:
		return { 'error': 'channels did not open' }
	for stream in LIVE_STREAMS:
		library.rtcSetMessageCallback(channels[stream], live_callback)
	flood = channels[FLOOD_STREAM]
	threading.Thread(target = ticker, args = (lambda: max(0, library.rtcGetAvailableAmount(flood)),), daemon = True).start()
	phase = 'live'
	line.send(cmd = 'live', streams = LIVE_STREAMS, interval = 0.02)
	time.sleep(2)
	baseline = latency_stats(0.5, now())
	phase = 'flooding'
	line.send(cmd = 'flood', stream = FLOOD_STREAM, count = FLOOD)
	filled = rtc.wait_until(lambda: library.rtcGetAvailableAmount(flood) >= QUEUE_LIMIT, 10)
	time.sleep(2)
	stalled_while_full = live_count(now() - 1) == 0
	phase = 'closed'
	closed_at = now()
	close_finished, close_seconds = timed(lambda: library.rtcClose(flood), 5)
	result = recovery(closed_at)
	queued_after_close = drain(flood) if close_finished else None
	after = latency_stats(closed_at + 1, now())
	phase = 'teardown'
	line.send(cmd = 'live_stop')
	teardown_finished, teardown_seconds = timed(lambda: library.rtcDeletePeerConnection(peer), 10)
	return dict(result, filled = filled, stalled_while_full = stalled_while_full, close_returned = close_finished, close_s = close_seconds,
		queued_readable_after_close = queued_after_close, baseline = baseline, after_close = after,
		max_gap_after_close_ms = max_gap(closed_at, closed_at + 5), teardown_returned = teardown_finished, teardown_s = teardown_seconds)


def scenario_dc_cycles(line : rtc.Line) -> dict:
	global phase
	streams = [ ('live%d' % stream, stream) for stream in LIVE_STREAMS ]
	peer, channels, opened, _ = connect_peer(line, streams)
	if not opened:
		return { 'error': 'channels did not open' }
	for stream in LIVE_STREAMS:
		library.rtcSetMessageCallback(channels[stream], live_callback)
	line.send(cmd = 'live', streams = LIVE_STREAMS, interval = 0.02)
	cycles = []
	for cycle in range(20):
		stream = 100 + cycle
		phase = 'cycle %d' % cycle
		channel = rtc.negotiated_channel(library, peer, 'flood%d' % cycle, stream)
		line.send(cmd = 'channel', label = 'flood%d' % cycle, stream = stream)
		answer = line.receive()
		if not rtc.wait_until(lambda: library.rtcIsOpen(channel), 5):
			cycles.append({ 'cycle': cycle, 'opened': False })
			break
		line.send(cmd = 'flood', stream = stream, count = QUEUE_LIMIT + 200)
		rtc.wait_until(lambda: library.rtcGetAvailableAmount(channel) >= QUEUE_LIMIT, 5)
		time.sleep(0.3)
		closed_at = now()
		close_finished, _ = timed(lambda: library.rtcClose(channel), 5)
		recovered = rtc.wait_until(lambda: live_count(closed_at) > 0, 2)
		cycles.append({ 'cycle': cycle, 'opened': True, 'recovered': recovered, 'close_returned': close_finished,
			'recovery_ms': round((min(a for a, _ in arrivals if a >= closed_at) - closed_at) * 1000, 1) if recovered else None })
		if not recovered:
			break
	line.send(cmd = 'live_stop')
	teardown_finished, teardown_seconds = timed(lambda: library.rtcDeletePeerConnection(peer), 10)
	survived = sum(1 for cycle in cycles if cycle.get('recovered'))
	return { 'cycles_survived': survived, 'cycles_total': 20, 'cycles': cycles, 'teardown_returned': teardown_finished, 'teardown_s': teardown_seconds }


def scenario_ws_close_full(line : rtc.Line) -> dict:
	global phase
	clients = []
	clients_lock = threading.Lock()

	def on_client(server : int, websocket : int, pointer : int) -> None:
		with clients_lock:
			if clients: # the first socket floods and is never read, the second carries pings
				library.rtcSetMessageCallback(websocket, live_callback)
			clients.append(websocket)

	client_callback = rtc.CLIENT_CALLBACK(on_client)
	configuration = rtc.WsServerConfiguration()
	configuration.bindAddress = b'127.0.0.1'
	server = library.rtcCreateWebSocketServer(ctypes.byref(configuration), client_callback)
	url = 'ws://127.0.0.1:%d/' % library.rtcGetWebSocketServerPort(server)
	for name in [ 'flood', 'live' ]:
		line.send(cmd = 'ws_connect', name = name, url = url)
		if not line.receive().get('open'):
			return { 'error': 'websocket %s did not open' % name }
	rtc.wait_until(lambda: len(clients) == 2, 5)
	flood = clients[0]
	threading.Thread(target = ticker, args = (lambda: max(0, library.rtcGetAvailableAmount(flood)),), daemon = True).start()
	phase = 'live'
	line.send(cmd = 'live', sockets = [ 'live' ], interval = 0.02)
	time.sleep(2)
	baseline = latency_stats(0.5, now())
	phase = 'flooding'
	line.send(cmd = 'flood', socket = 'flood', count = FLOOD)
	filled = rtc.wait_until(lambda: library.rtcGetAvailableAmount(flood) >= QUEUE_LIMIT, 10)
	time.sleep(2)
	stalled_while_full = live_count(now() - 1) == 0
	phase = 'closed'
	closed_at = now()
	close_finished, close_seconds = timed(lambda: library.rtcClose(flood), 5)
	result = recovery(closed_at)
	queued_after_close = drain(flood) if close_finished else None
	after = latency_stats(closed_at + 1, now())
	phase = 'teardown'
	line.send(cmd = 'live_stop')
	teardown_finished, teardown_seconds = timed(lambda: library.rtcDeleteWebSocketServer(server), 10)
	return dict(result, filled = filled, stalled_while_full = stalled_while_full, close_returned = close_finished, close_s = close_seconds,
		queued_readable_after_close = queued_after_close, baseline = baseline, after_close = after,
		max_gap_after_close_ms = max_gap(closed_at, closed_at + 5), teardown_returned = teardown_finished, teardown_s = teardown_seconds)


def bulk_result(line : rtc.Line, count : int, began : float) -> dict:
	done = rtc.wait_until(lambda: live_count(began) >= count, 60)
	seconds = now() - began
	received = live_count(began)
	return { 'received': received, 'complete': done, 'seconds': round(seconds, 3), 'mbit_s': round(received * 1024 * 8 / seconds / 1e6, 1), **latency_stats(began, now()) }


def scenario_dc_bulk(line : rtc.Line) -> dict:
	peer, channels, opened, _ = connect_peer(line, [ ('bulk', 5) ])
	if not opened:
		return { 'error': 'channel did not open' }
	library.rtcSetMessageCallback(channels[5], live_callback)
	began = now()
	line.send(cmd = 'bulk', stream = 5, count = 20000, size = 1024)
	result = bulk_result(line, 20000, began)
	teardown_finished, teardown_seconds = timed(lambda: library.rtcDeletePeerConnection(peer), 10)
	return dict(result, teardown_returned = teardown_finished, teardown_s = teardown_seconds)


def scenario_ws_bulk(line : rtc.Line) -> dict:
	sockets = []

	def on_client(server : int, websocket : int, pointer : int) -> None:
		library.rtcSetMessageCallback(websocket, live_callback)
		sockets.append(websocket)

	client_callback = rtc.CLIENT_CALLBACK(on_client)
	configuration = rtc.WsServerConfiguration()
	configuration.bindAddress = b'127.0.0.1'
	server = library.rtcCreateWebSocketServer(ctypes.byref(configuration), client_callback)
	line.send(cmd = 'ws_connect', name = 'bulk', url = 'ws://127.0.0.1:%d/' % library.rtcGetWebSocketServerPort(server))
	if not line.receive().get('open'):
		return { 'error': 'websocket did not open' }
	began = now()
	line.send(cmd = 'bulk', socket = 'bulk', count = 20000, size = 1024)
	result = bulk_result(line, 20000, began)
	teardown_finished, teardown_seconds = timed(lambda: library.rtcDeleteWebSocketServer(server), 10)
	return dict(result, teardown_returned = teardown_finished, teardown_s = teardown_seconds)


def scenario_dc_latency(line : rtc.Line) -> dict:
	peer, channels, opened, _ = connect_peer(line, [ ('ping', 6) ])
	if not opened:
		return { 'error': 'channel did not open' }
	library.rtcSetMessageCallback(channels[6], live_callback)
	began = now()
	line.send(cmd = 'live', streams = [ 6 ], interval = 0.01)
	rtc.wait_until(lambda: live_count(began) >= 1000, 30)
	line.send(cmd = 'live_stop')
	result = latency_stats(began + 0.5, now())
	teardown_finished, teardown_seconds = timed(lambda: library.rtcDeletePeerConnection(peer), 10)
	return dict(result, teardown_returned = teardown_finished, teardown_s = teardown_seconds)


line, sender = start_sender()
try:
	result = globals()['scenario_' + scenario](line)
except Exception as exception:
	result = { 'error': repr(exception) }
emit(type = 'result', scenario = scenario, **result)
try:
	line.send(cmd = 'quit')
except OSError:
	pass
try:
	sender.wait(3)
except subprocess.TimeoutExpired:
	sender.kill()
os._exit(0) # a stuck library thread must not keep the process alive
