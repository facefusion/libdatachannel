import ctypes
import json
import os
import resource
import struct
import sys
import threading
import time

# scenario.py so_path scenario [stream]
# Two peer connections of the given build over loopback, created through the C API: the sender
# has two send-only video tracks, so the receiver parses incoming RTCP to find the track it
# belongs to. RTP flows on the first track every 10 ms. Prints one JSON result line; with
# "stream", also {"type": "tick"} lines every 100 ms.
#
# Scenarios:
#   sdes_once      one SDES packet of 497 chunks with a 1-byte CNAME each (3980 bytes, the most that
#                  fit in a 4 KB datagram) after 1 s: how long RTP stops arriving
#   sdes_repeated  such a packet every second for 10 s: how much RTP still arrives
#   short_reports  sender and receiver reports 4 bytes shorter than their report count says,
#                  100 a second for 5 s: RTP must keep flowing and nothing may crash
#   valid_rtcp     regression: a compound SR + SDES (one chunk, as browsers send) every 100 ms for 5 s,
#                  forwarded to the track, with RTP flowing
#   rtp            regression: 20000 RTP packets, as fast as the sender takes them

so_path, scenario = sys.argv[1], sys.argv[2]
streaming = len(sys.argv) > 3 and sys.argv[3] == 'stream'
output_lock = threading.Lock()
start = time.monotonic()
PAYLOAD_TYPE = 96
SSRC = 1000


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


DESCRIPTION = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)
CANDIDATE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)
PAIR = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
MESSAGE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p)
LOG = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p)

library = ctypes.CDLL(so_path)
for name, argtypes, restype in [
	('rtcInitLogger', [ ctypes.c_int, LOG ], None),
	('rtcCreatePeerConnection', [ ctypes.POINTER(Configuration) ], ctypes.c_int),
	('rtcSetLocalDescriptionCallback', [ ctypes.c_int, DESCRIPTION ], ctypes.c_int),
	('rtcSetLocalCandidateCallback', [ ctypes.c_int, CANDIDATE ], ctypes.c_int),
	('rtcSetRemoteDescription', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ], ctypes.c_int),
	('rtcAddRemoteCandidate', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ], ctypes.c_int),
	('rtcSetLocalDescription', [ ctypes.c_int, ctypes.c_char_p ], ctypes.c_int),
	('rtcAddTrackEx', [ ctypes.c_int, ctypes.POINTER(TrackInit) ], ctypes.c_int),
	('rtcSetTrackCallback', [ ctypes.c_int, PAIR ], ctypes.c_int),
	('rtcSetMessageCallback', [ ctypes.c_int, MESSAGE ], ctypes.c_int),
	('rtcSendMessage', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_int ], ctypes.c_int),
	('rtcIsOpen', [ ctypes.c_int ], ctypes.c_bool),
]:
	function = getattr(library, name)
	function.argtypes = argtypes
	function.restype = restype
library.rtcInitLogger(1, LOG(0)) # fatal only: the protocol is on stdout

keep = [] # ctypes callbacks must outlive the library's use of them
state = { 'rtp': 0, 'last_rtp': None, 'longest_gap': 0.0, 'sdes': 0, 'rtcp': 0 }
state_lock = threading.Lock()


def callback(kind, function):
	wrapped = kind(function)
	keep.append(wrapped)
	return wrapped


def cpu_seconds() -> float:
	usage = resource.getrusage(resource.RUSAGE_SELF)
	return usage.ru_utime + usage.ru_stime


def rtp(sequence : int) -> bytes:
	return bytes([ 0x80, PAYLOAD_TYPE, (sequence >> 8) & 0xFF, sequence & 0xFF ]) + ((sequence * 3000) & 0xFFFFFFFF).to_bytes(4, 'big') + SSRC.to_bytes(4, 'big') + bytes(100)


def sdes(chunks : int, source_count : int, text : bytes = b'x') -> bytes:
	# Each chunk: SSRC, a CNAME item, then null bytes up to the next 32-bit boundary (at least one)
	body = b''
	for index in range(chunks):
		chunk = struct.pack('!I', SSRC + index) + (bytes([ 1, len(text) ]) + text if text else b'')
		chunk += bytes(4 - len(chunk) % 4)
		body += chunk
	return struct.pack('!BBH', 0x80 | source_count, 202, (4 + len(body)) // 4 - 1) + body


def sender_report(length : int, report_count : int) -> bytes:
	# Sender info is 24 bytes after the header; report blocks follow at offset 28
	packet = struct.pack('!BBHI', 0x80 | report_count, 200, length // 4 - 1, SSRC) + bytes(length - 8)
	return packet


def receiver_report(length : int, report_count : int) -> bytes:
	# Report blocks follow the sender SSRC at offset 8
	return struct.pack('!BBHI', 0x80 | report_count, 201, length // 4 - 1, SSRC) + bytes(length - 8)


def connect():
	peers = {}

	def on_description(pc, sdp, kind, pointer):
		library.rtcSetRemoteDescription(peers[pc], sdp, kind)

	def on_candidate(pc, candidate, mid, pointer):
		library.rtcAddRemoteCandidate(peers[pc], candidate, mid)

	def on_message(track, message, size, pointer):
		data = ctypes.string_at(message, min(size, 2))
		now = time.monotonic()
		with state_lock:
			if size >= 2 and 200 <= data[1] <= 206:
				state['rtcp'] += 1
				if data[1] == 202:
					state['sdes'] += 1
				return
			state['rtp'] += 1
			if state['last_rtp'] is not None:
				state['longest_gap'] = max(state['longest_gap'], now - state['last_rtp'])
			state['last_rtp'] = now

	def on_track(pc, track, pointer):
		library.rtcSetMessageCallback(track, callback(MESSAGE, on_message))

	configuration = Configuration()
	configuration.bindAddress = b'127.0.0.1'
	sender = library.rtcCreatePeerConnection(ctypes.byref(configuration))
	receiver = library.rtcCreatePeerConnection(ctypes.byref(configuration))
	peers[sender], peers[receiver] = receiver, sender
	for pc in (sender, receiver):
		library.rtcSetLocalDescriptionCallback(pc, callback(DESCRIPTION, on_description))
		library.rtcSetLocalCandidateCallback(pc, callback(CANDIDATE, on_candidate))
	library.rtcSetTrackCallback(receiver, callback(PAIR, on_track))
	tracks = [ library.rtcAddTrackEx(sender, ctypes.byref(TrackInit(1, 1, PAYLOAD_TYPE, SSRC + index, ('video%d' % index).encode()))) for index in range(2) ]
	library.rtcSetLocalDescription(sender, b'offer')
	deadline = time.monotonic() + 10
	while not all(library.rtcIsOpen(track) for track in tracks) and time.monotonic() < deadline:
		time.sleep(0.01)
	return tracks[0]


def send(track : int, packet : bytes) -> None:
	library.rtcSendMessage(track, packet, len(packet))


def run_media(track : int, seconds : float, attack, attack_every : float, attack_from : float = 1.0, attack_until : float = None) -> dict:
	# RTP every 10 ms; the attack packet every attack_every seconds between attack_from and
	# attack_until. Returns the RTP sent and received before and during the attack.
	sequence, began, next_attack, attacks = 0, time.monotonic(), attack_from, 0
	received_at_attack = None
	cpu_before = cpu_seconds()
	next_tick = 0.0
	while True:
		elapsed = time.monotonic() - began
		if elapsed > seconds:
			break
		send(track, rtp(sequence))
		sequence += 1
		if attack and elapsed >= next_attack and (attack_until is None or elapsed < attack_until):
			if received_at_attack is None:
				with state_lock:
					received_at_attack = (state['rtp'], sequence)
					state['longest_gap'] = 0.0
			send(track, attack())
			attacks += 1
			next_attack += attack_every
		if streaming and elapsed >= next_tick:
			with state_lock:
				emit(type = 'tick', t = round(elapsed, 2), sent = sequence, received = state['rtp'], attacks = attacks, longest_gap = round(state['longest_gap'], 2))
			next_tick += 0.1
		time.sleep(0.01)
	time.sleep(0.5)
	with state_lock:
		received, gap, sdes_received, rtcp_received = state['rtp'], state['longest_gap'], state['sdes'], state['rtcp']
	result = { 'sent': sequence, 'received': received, 'attacks': attacks, 'longest_gap': round(gap, 3), 'sdes_forwarded': sdes_received, 'rtcp_forwarded': rtcp_received,
		'cpu_seconds': round(cpu_seconds() - cpu_before, 2) }
	if received_at_attack:
		result['received_after_attack'] = received - received_at_attack[0]
		result['sent_after_attack'] = sequence - received_at_attack[1]
	return result


track = connect()
if not library.rtcIsOpen(track):
	result = { 'error': 'tracks did not open' }
elif scenario == 'sdes_once':
	result = run_media(track, 8, lambda: sdes(497, 31), 1000, attack_from = 1.0)
elif scenario == 'sdes_repeated':
	result = run_media(track, 10, lambda: sdes(497, 31), 1.0, attack_from = 1.0)
elif scenario == 'short_reports':
	reports = [ sender_report(28 + 24 - 4, 1), receiver_report(8 + 24 - 4, 1) ]
	counter = [ 0 ]

	def short_report() -> bytes:
		counter[0] += 1
		return reports[counter[0] % 2]
	result = run_media(track, 6, short_report, 0.01, attack_from = 1.0)
elif scenario == 'valid_rtcp':
	compound = sender_report(28, 0) + sdes(1, 1, b'valid-cname')
	result = run_media(track, 6, lambda: compound, 0.1, attack_from = 1.0)
elif scenario == 'rtp':
	cpu_before, began = cpu_seconds(), time.monotonic()
	for sequence in range(20000):
		send(track, rtp(sequence))
		if sequence % 50 == 49:
			time.sleep(0.001) # stay below the socket buffer
	deadline = time.monotonic() + 10
	while state['rtp'] < 20000 and time.monotonic() < deadline:
		time.sleep(0.01)
	seconds = time.monotonic() - began
	result = { 'received': state['rtp'], 'packets_per_second': round(state['rtp'] / seconds), 'cpu_seconds': round(cpu_seconds() - cpu_before, 2) }
emit(type = 'result', scenario = scenario, **result)
os._exit(0) # a receive thread stuck in parsing must not keep the process alive
