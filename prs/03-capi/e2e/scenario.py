import ctypes
import json
import os
import sys
import threading
import time

# scenario.py so_path scenario [stream]
# Runs one C API scenario in this process and prints one JSON result line. A crash or a hang is
# observed by the parent from the exit status and the deadline, so every scenario runs in its own
# process. With "stream", prints {"type": "tick"} lines every 100 ms as well.
#
# Scenarios:
#   interceptor_1  one received track, media interceptor forwards, drops and replaces packets
#   interceptor_2  the same with two tracks on the peer connection
#   cleanup        rtcCleanup() while peer connections, channels, tracks and WebSockets with
#                  callbacks are alive
#   exit           the same objects alive, then a normal interpreter exit without cleanup
#   churn          regression: 30 connected peer connection pairs created and deleted in turn
#   messages       regression: 20000 DataChannel messages through the C API callbacks

so_path, scenario = sys.argv[1], sys.argv[2]
streaming = len(sys.argv) > 3 and sys.argv[3] == 'stream'
output_lock = threading.Lock()
start = time.monotonic()


def emit(**message) -> None:
	with output_lock:
		sys.stdout.write(json.dumps(message) + '\n')
		sys.stdout.flush()


class TrackInit(ctypes.Structure):
	_fields_ = [ ('direction', ctypes.c_int), ('codec', ctypes.c_int), ('payloadType', ctypes.c_int), ('ssrc', ctypes.c_uint32), ('mid', ctypes.c_char_p),
		('name', ctypes.c_char_p), ('msid', ctypes.c_char_p), ('trackId', ctypes.c_char_p), ('profile', ctypes.c_char_p) ]


class Configuration(ctypes.Structure):
	_fields_ = [ ('iceServers', ctypes.POINTER(ctypes.c_char_p)), ('iceServersCount', ctypes.c_int), ('proxyServer', ctypes.c_char_p), ('bindAddress', ctypes.c_char_p),
		('certificateType', ctypes.c_int), ('certificatePemFile', ctypes.c_char_p), ('keyPemFile', ctypes.c_char_p), ('keyPemPass', ctypes.c_char_p),
		('iceTransportPolicy', ctypes.c_int), ('enableIceTcp', ctypes.c_bool), ('enableIceUdpMux', ctypes.c_bool), ('disableAutoNegotiation', ctypes.c_bool),
		('forceMediaTransport', ctypes.c_bool), ('portRangeBegin', ctypes.c_uint16), ('portRangeEnd', ctypes.c_uint16), ('mtu', ctypes.c_int),
		('maxMessageSize', ctypes.c_int), ('disableFingerprintVerification', ctypes.c_bool) ]


class WsServerConfiguration(ctypes.Structure):
	_fields_ = [ ('port', ctypes.c_uint16), ('enableTls', ctypes.c_bool), ('certificatePemFile', ctypes.c_char_p), ('keyPemFile', ctypes.c_char_p),
		('keyPemPass', ctypes.c_char_p), ('bindAddress', ctypes.c_char_p), ('connectionTimeoutMs', ctypes.c_int), ('maxMessageSize', ctypes.c_int) ]


DESCRIPTION = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)
CANDIDATE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)
STATE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
ID = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p)
PAIR = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
MESSAGE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p)
INTERCEPTOR = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p)
LOG = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p)

library = ctypes.CDLL(so_path)
for name, argtypes, restype in [
	('rtcInitLogger', [ ctypes.c_int, LOG ], None),
	('rtcCreatePeerConnection', [ ctypes.POINTER(Configuration) ], ctypes.c_int),
	('rtcDeletePeerConnection', [ ctypes.c_int ], ctypes.c_int),
	('rtcSetUserPointer', [ ctypes.c_int, ctypes.c_void_p ], None),
	('rtcSetLocalDescriptionCallback', [ ctypes.c_int, DESCRIPTION ], ctypes.c_int),
	('rtcSetLocalCandidateCallback', [ ctypes.c_int, CANDIDATE ], ctypes.c_int),
	('rtcSetStateChangeCallback', [ ctypes.c_int, STATE ], ctypes.c_int),
	('rtcSetRemoteDescription', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ], ctypes.c_int),
	('rtcAddRemoteCandidate', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ], ctypes.c_int),
	('rtcSetLocalDescription', [ ctypes.c_int, ctypes.c_char_p ], ctypes.c_int),
	('rtcAddTrackEx', [ ctypes.c_int, ctypes.POINTER(TrackInit) ], ctypes.c_int),
	('rtcSetTrackCallback', [ ctypes.c_int, PAIR ], ctypes.c_int),
	('rtcSetDataChannelCallback', [ ctypes.c_int, PAIR ], ctypes.c_int),
	('rtcCreateDataChannel', [ ctypes.c_int, ctypes.c_char_p ], ctypes.c_int),
	('rtcSetMessageCallback', [ ctypes.c_int, MESSAGE ], ctypes.c_int),
	('rtcSetOpenCallback', [ ctypes.c_int, ID ], ctypes.c_int),
	('rtcSetClosedCallback', [ ctypes.c_int, ID ], ctypes.c_int),
	('rtcSendMessage', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_int ], ctypes.c_int),
	('rtcGetBufferedAmount', [ ctypes.c_int ], ctypes.c_int),
	('rtcIsOpen', [ ctypes.c_int ], ctypes.c_bool),
	('rtcSetMediaInterceptorCallback', [ ctypes.c_int, INTERCEPTOR ], ctypes.c_int),
	('rtcCreateOpaqueMessage', [ ctypes.c_void_p, ctypes.c_int ], ctypes.c_void_p),
	('rtcCreateWebSocket', [ ctypes.c_char_p ], ctypes.c_int),
	('rtcCreateWebSocketServer', [ ctypes.POINTER(WsServerConfiguration), PAIR ], ctypes.c_int),
	('rtcGetWebSocketServerPort', [ ctypes.c_int ], ctypes.c_int),
	('rtcCleanup', [], None),
]:
	function = getattr(library, name)
	function.argtypes = argtypes
	function.restype = restype
library.rtcInitLogger(1, LOG(0)) # fatal only: the protocol is on stdout

keep = [] # ctypes callbacks must outlive the library's use of them
counters = { 'state_closed': 0, 'closed': 0, 'messages': 0 }
received = {} # track id -> { sequence: last byte }
received_lock = threading.Lock()
PAYLOAD_TYPE = 96


def callback(kind, function):
	wrapped = kind(function)
	keep.append(wrapped)
	return wrapped


def connected_pair(tracks : int = 0, channels : int = 0):
	peers = {}

	def on_description(pc, sdp, kind, pointer):
		library.rtcSetRemoteDescription(peers[pc], sdp, kind)

	def on_candidate(pc, candidate, mid, pointer):
		library.rtcAddRemoteCandidate(peers[pc], candidate, mid)

	configuration = Configuration()
	configuration.bindAddress = b'127.0.0.1'
	sender = library.rtcCreatePeerConnection(ctypes.byref(configuration))
	receiver = library.rtcCreatePeerConnection(ctypes.byref(configuration))
	peers[sender], peers[receiver] = receiver, sender
	for pc in (sender, receiver):
		library.rtcSetLocalDescriptionCallback(pc, callback(DESCRIPTION, on_description))
		library.rtcSetLocalCandidateCallback(pc, callback(CANDIDATE, on_candidate))
	sent_tracks = []
	for index in range(tracks):
		init = TrackInit(1, 1, PAYLOAD_TYPE, 1000 + index, ('video%d' % index).encode()) # sendonly VP8
		sent_tracks.append(library.rtcAddTrackEx(sender, ctypes.byref(init)))
	sent_channels = [ library.rtcCreateDataChannel(sender, ('dc%d' % index).encode()) for index in range(channels) ]
	return sender, receiver, sent_tracks, sent_channels


def wait_until(predicate, timeout : float) -> bool:
	deadline = time.monotonic() + timeout
	while not predicate():
		if time.monotonic() > deadline:
			return False
		time.sleep(0.01)
	return True


def rtp(sequence : int, ssrc : int) -> bytes:
	return bytes([ 0x80, PAYLOAD_TYPE, sequence >> 8, sequence & 0xFF ]) + (sequence * 3000).to_bytes(4, 'big') + ssrc.to_bytes(4, 'big') + bytes([ sequence & 0xFF ]) * 20


def interceptor(tracks : int) -> dict:
	replaced = {}

	def intercept(pc, message, size, pointer):
		data = ctypes.string_at(message, size)
		if size < 12 or data[0] >> 6 != 2 or data[1] & 0x7F != PAYLOAD_TYPE:
			return message
		sequence = data[2] << 8 | data[3]
		if sequence % 4 == 1:
			return None
		if sequence % 4 == 3:
			copy = ctypes.create_string_buffer(data[:-1] + b'\xee', size)
			return library.rtcCreateOpaqueMessage(copy, size)
		return message

	def on_message(track, message, size, pointer):
		if size > 12:
			data = ctypes.string_at(message, size)
			with received_lock:
				received.setdefault(track, {})[data[2] << 8 | data[3]] = data[-1]

	def on_track(pc, track, pointer):
		library.rtcSetMessageCallback(track, callback(MESSAGE, on_message))

	sender, receiver, sent_tracks, _ = connected_pair(tracks = tracks)
	library.rtcSetTrackCallback(receiver, callback(PAIR, on_track))
	library.rtcSetMediaInterceptorCallback(receiver, callback(INTERCEPTOR, intercept))
	library.rtcSetLocalDescription(sender, b'offer')
	if not wait_until(lambda: all(library.rtcIsOpen(track) for track in sent_tracks), 10):
		return { 'error': 'tracks did not open' }
	count = 200
	for sequence in range(count):
		for index, track in enumerate(sent_tracks):
			packet = rtp(sequence, 1000 + index)
			library.rtcSendMessage(track, packet, len(packet))
		time.sleep(0.01)
		if streaming and sequence % 10 == 0:
			with received_lock:
				emit(type = 'tick', t = round(time.monotonic() - start, 2), received = sum(len(v) for v in received.values()))
	time.sleep(0.5)
	expected = { sequence for sequence in range(count) if sequence % 4 != 1 }
	with received_lock:
		per_track = list(received.values())
	correct = sum(1 for track in per_track for sequence, last in track.items()
		if sequence in expected and last == (0xEE if sequence % 4 == 3 else sequence & 0xFF))
	wrong = sum(1 for track in per_track for sequence, last in track.items()
		if sequence not in expected or last != (0xEE if sequence % 4 == 3 else sequence & 0xFF))
	result = { 'tracks': tracks, 'expected': len(expected) * tracks, 'correct': correct, 'wrong': wrong }
	library.rtcDeletePeerConnection(sender)
	library.rtcDeletePeerConnection(receiver)
	return result


def live_objects() -> None:
	# Connected peer connections with a DataChannel and a track, and a WebSocket pair, all with
	# callbacks and user pointers set, as an application leaves them when it stops
	def on_state(pc, state, pointer):
		if state == 5 and pointer == 0x1234: # RTC_CLOSED with the user pointer intact
			counters['state_closed'] += 1

	def on_closed(identifier, pointer):
		counters['closed'] += 1

	sender, receiver, tracks, channels = connected_pair(tracks = 1, channels = 1)
	for pc in (sender, receiver):
		library.rtcSetUserPointer(pc, 0x1234)
		library.rtcSetStateChangeCallback(pc, callback(STATE, on_state))
	for channel in channels + tracks:
		library.rtcSetClosedCallback(channel, callback(ID, on_closed))
	library.rtcSetLocalDescription(sender, b'offer')
	wait_until(lambda: all(library.rtcIsOpen(channel) for channel in channels), 10)
	configuration = WsServerConfiguration()
	configuration.bindAddress = b'127.0.0.1'
	server = library.rtcCreateWebSocketServer(ctypes.byref(configuration), callback(PAIR, lambda s, w, p: library.rtcSetClosedCallback(w, callback(ID, on_closed))))
	socket = library.rtcCreateWebSocket(('ws://127.0.0.1:%d/' % library.rtcGetWebSocketServerPort(server)).encode())
	library.rtcSetClosedCallback(socket, callback(ID, on_closed))
	wait_until(lambda: library.rtcIsOpen(socket), 5)


def cleanup() -> dict:
	live_objects()
	done = threading.Event()
	began = time.monotonic()
	threading.Thread(target = lambda: (library.rtcCleanup(), done.set()), daemon = True).start()
	returned = done.wait(20)
	return { 'returned': returned, 'seconds': round(time.monotonic() - began, 3), 'state_closed_with_pointer': counters['state_closed'], 'closed_callbacks': counters['closed'] }


def churn() -> dict:
	times = []
	for _ in range(30):
		began = time.monotonic()
		sender, receiver, _, channels = connected_pair(channels = 1)
		library.rtcSetLocalDescription(sender, b'offer')
		opened = wait_until(lambda: library.rtcIsOpen(channels[0]), 10)
		library.rtcDeletePeerConnection(sender)
		library.rtcDeletePeerConnection(receiver)
		if not opened:
			return { 'error': 'channel did not open' }
		times.append((time.monotonic() - began) * 1000)
	times.sort()
	return { 'pairs': len(times), 'pair_ms_p50': round(times[len(times) // 2], 1), 'pair_ms_p95': round(times[int(len(times) * 0.95)], 1) }


def messages() -> dict:
	received_count = [ 0 ]

	def on_message(identifier, message, size, pointer):
		received_count[0] += 1

	def on_channel(pc, channel, pointer):
		library.rtcSetMessageCallback(channel, callback(MESSAGE, on_message))

	sender, receiver, _, channels = connected_pair(channels = 1)
	library.rtcSetDataChannelCallback(receiver, callback(PAIR, on_channel))
	library.rtcSetLocalDescription(sender, b'offer')
	if not wait_until(lambda: library.rtcIsOpen(channels[0]), 10):
		return { 'error': 'channel did not open' }
	payload = b'm' * 1024
	began = time.monotonic()
	for _ in range(20000):
		while library.rtcGetBufferedAmount(channels[0]) > 1 << 20:
			time.sleep(0.0005)
		library.rtcSendMessage(channels[0], payload, len(payload))
	complete = wait_until(lambda: received_count[0] >= 20000, 60)
	seconds = time.monotonic() - began
	library.rtcDeletePeerConnection(sender)
	library.rtcDeletePeerConnection(receiver)
	return { 'received': received_count[0], 'complete': complete, 'mbit_s': round(received_count[0] * 1024 * 8 / seconds / 1e6, 1) }


if scenario == 'exit':
	live_objects()
	emit(type = 'result', scenario = scenario, objects_alive = True)
	sys.exit(0) # a normal exit: static destructors and atexit handlers run with the objects alive

result = { 'interceptor_1': lambda: interceptor(1), 'interceptor_2': lambda: interceptor(2), 'cleanup': cleanup, 'churn': churn, 'messages': messages }[scenario]()
emit(type = 'result', scenario = scenario, **result)
os._exit(0) # the scenario is measured; a stuck library thread must not keep the process alive
