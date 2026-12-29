import ctypes
import json
import os
import random
import resource
import select
import socket
import sys
import threading
import time

# scenario.py so_path scenario [stream]
# Two peer connections of the given build, created through the C API, reach each other only
# through a UDP relay in this process, which can drop DTLS packets (first byte 20 to 63). Prints
# one JSON result line; with "stream", the live scenario also prints {"type": "tick"} lines.
#
# Scenarios:
#   lossy_handshake   every other DTLS packet dropped, 4 per direction, until the DataChannel opens
#   random_handshake  30% of the DTLS packets dropped at random (SEED), until the DataChannel opens
#   silent_peer       every DTLS packet from the answerer dropped: retransmission times until failure
#   flood_after_loss  the lossy handshake, then 20000 messages of 1 KiB
#   connect           regression: a lossless handshake, time until the DataChannel opens
#   messages          regression: 20000 messages of 1 KiB after a lossless handshake
#   live              lossy handshakes one after the other, with timer and CPU ticks

so_path, scenario = sys.argv[1], sys.argv[2]
streaming = len(sys.argv) > 3 and sys.argv[3] == 'stream'
output_lock = threading.Lock()
start = time.monotonic()


def emit(**message) -> None:
	with output_lock:
		sys.stdout.write(json.dumps(message) + '\n')
		sys.stdout.flush()


class Configuration(ctypes.Structure):
	_fields_ = [ ('iceServers', ctypes.POINTER(ctypes.c_char_p)), ('iceServersCount', ctypes.c_int), ('proxyServer', ctypes.c_char_p), ('bindAddress', ctypes.c_char_p),
		('certificateType', ctypes.c_int), ('certificatePemFile', ctypes.c_char_p), ('keyPemFile', ctypes.c_char_p), ('keyPemPass', ctypes.c_char_p),
		('iceTransportPolicy', ctypes.c_int), ('enableIceTcp', ctypes.c_bool), ('enableIceUdpMux', ctypes.c_bool), ('disableAutoNegotiation', ctypes.c_bool),
		('forceMediaTransport', ctypes.c_bool), ('portRangeBegin', ctypes.c_uint16), ('portRangeEnd', ctypes.c_uint16), ('mtu', ctypes.c_int),
		('maxMessageSize', ctypes.c_int), ('disableFingerprintVerification', ctypes.c_bool) ]


DESCRIPTION = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)
CANDIDATE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)
STATE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
ID = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p)
PAIR = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
MESSAGE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p)
LOG = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p)

library = ctypes.CDLL(so_path)
for name, argtypes, restype in [
	('rtcInitLogger', [ ctypes.c_int, LOG ], None),
	('rtcCreatePeerConnection', [ ctypes.POINTER(Configuration) ], ctypes.c_int),
	('rtcDeletePeerConnection', [ ctypes.c_int ], ctypes.c_int),
	('rtcSetLocalDescriptionCallback', [ ctypes.c_int, DESCRIPTION ], ctypes.c_int),
	('rtcSetLocalCandidateCallback', [ ctypes.c_int, CANDIDATE ], ctypes.c_int),
	('rtcSetStateChangeCallback', [ ctypes.c_int, STATE ], ctypes.c_int),
	('rtcSetRemoteDescription', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ], ctypes.c_int),
	('rtcAddRemoteCandidate', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ], ctypes.c_int),
	('rtcSetDataChannelCallback', [ ctypes.c_int, PAIR ], ctypes.c_int),
	('rtcCreateDataChannel', [ ctypes.c_int, ctypes.c_char_p ], ctypes.c_int),
	('rtcSetMessageCallback', [ ctypes.c_int, MESSAGE ], ctypes.c_int),
	('rtcSendMessage', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_int ], ctypes.c_int),
	('rtcGetBufferedAmount', [ ctypes.c_int ], ctypes.c_int),
	('rtcIsOpen', [ ctypes.c_int ], ctypes.c_bool),
]:
	function = getattr(library, name)
	function.argtypes = argtypes
	function.restype = restype

keep = [] # ctypes callbacks must outlive the library's use of them
log = { 'timer_armed': 0, 'retransmitted': [], 'handshake_finished': 0 }


def callback(kind, function):
	wrapped = kind(function)
	keep.append(wrapped)
	return wrapped


def on_log(level, message):
	# OpenSSL backend messages; the other backends log nothing comparable
	if b'DTLS retransmit timeout is' in message:
		log['timer_armed'] += 1
	elif b'DTLS retransmit done' in message:
		log['retransmitted'].append(round(time.monotonic() - start, 3))
	elif b'DTLS handshake finished' in message:
		log['handshake_finished'] += 1


library.rtcInitLogger(6, callback(LOG, on_log)) # verbose: the timer messages are verbose


class Relay:
	# frontA is A's address as B sees it, frontB is B's address as A sees it
	def __init__(self, drop) -> None:
		self.drop = drop # (direction, packet) -> bool; direction 0 = B to A, 1 = A to B
		self.front_a, self.front_b = self.bind(), self.bind()
		self.port_a = self.port_b = None
		self.dropped = [ 0, 0 ]
		self.sent = [ 0, 0 ]
		self.running = True
		threading.Thread(target = self.run, daemon = True).start()

	@staticmethod
	def bind() -> socket.socket:
		udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
		udp.bind(('127.0.0.1', 0))
		return udp

	def run(self) -> None:
		while self.running:
			readable, _, _ = select.select([ self.front_a, self.front_b ], [], [], 0.05)
			for sock in readable:
				packet = sock.recv(65536)
				direction = 0 if sock is self.front_a else 1
				port = self.port_a if direction == 0 else self.port_b
				if port is None or not packet:
					continue
				if 20 <= packet[0] <= 63:
					self.sent[direction] += 1
				dropping = 20 <= packet[0] <= 63 and self.drop(direction, packet)
				if os.environ.get('RELAY_TRACE') and 20 <= packet[0] <= 63:
					sys.stderr.write('RELAY %.3f %s %d len=%d%s\n' % (time.monotonic() - start, 'B>A' if direction == 0 else 'A>B', packet[0], len(packet), ' DROP' if dropping else ''))
				if dropping:
					self.dropped[direction] += 1
					continue
				(self.front_b if direction == 0 else self.front_a).sendto(packet, ('127.0.0.1', port))


def strip_candidates(sdp : bytes) -> bytes:
	return b'\r\n'.join(line for line in sdp.split(b'\r\n') if not line.startswith(b'a=candidate') and not line.startswith(b'a=end-of-candidates'))


def connect(drop) -> dict:
	relay = Relay(drop)
	peers = {}
	state = { 'opened_at': None, 'failed_at': None, 'channel': None, 'received': 0 }
	began = time.monotonic()

	def on_description(pc, sdp, kind, pointer):
		library.rtcSetRemoteDescription(peers[pc], strip_candidates(sdp), kind)

	def on_candidate(pc, candidate, mid, pointer):
		fields = candidate.split(b' ')
		if len(fields) < 8 or fields[2].lower() != b'udp' or fields[4] != b'127.0.0.1':
			return
		port = int(fields[5])
		if pc == offerer:
			relay.port_a = port
			fields[5] = str(relay.front_a.getsockname()[1]).encode()
		else:
			relay.port_b = port
			fields[5] = str(relay.front_b.getsockname()[1]).encode()
		library.rtcAddRemoteCandidate(peers[pc], b' '.join(fields), mid)

	def on_state(pc, value, pointer):
		if value in (4, 5) and state['failed_at'] is None and state['opened_at'] is None: # failed, closed
			state['failed_at'] = time.monotonic() - began

	def on_open(channel, pointer):
		state['opened_at'] = time.monotonic() - began

	def on_message(channel, message, size, pointer):
		state['received'] += 1

	def on_channel(pc, channel, pointer):
		library.rtcSetMessageCallback(channel, callback(MESSAGE, on_message))

	configuration = Configuration()
	configuration.bindAddress = b'127.0.0.1'
	offerer = library.rtcCreatePeerConnection(ctypes.byref(configuration))
	answerer = library.rtcCreatePeerConnection(ctypes.byref(configuration))
	peers[offerer], peers[answerer] = answerer, offerer
	for pc in (offerer, answerer):
		library.rtcSetLocalDescriptionCallback(pc, callback(DESCRIPTION, on_description))
		library.rtcSetLocalCandidateCallback(pc, callback(CANDIDATE, on_candidate))
		library.rtcSetStateChangeCallback(pc, callback(STATE, on_state))
	library.rtcSetDataChannelCallback(answerer, callback(PAIR, on_channel))
	channel = library.rtcCreateDataChannel(offerer, b'dtls')
	library.rtcSetOpenCallback(channel, callback(ID, on_open))
	state.update(channel = channel, offerer = offerer, answerer = answerer, relay = relay, began = began)
	return state


def wait_until(predicate, timeout : float) -> bool:
	deadline = time.monotonic() + timeout
	while not predicate():
		if time.monotonic() > deadline:
			return False
		time.sleep(0.01)
	return True


def cpu_seconds() -> float:
	usage = resource.getrusage(resource.RUSAGE_SELF)
	return usage.ru_utime + usage.ru_stime


def alternate_drop(limit : int):
	# Every other DTLS packet in each direction, until limit have been dropped per direction
	seen, dropped = [ 0, 0 ], [ 0, 0 ]

	def drop(direction, packet):
		seen[direction] += 1
		if dropped[direction] < limit and seen[direction] % 2 == 1:
			dropped[direction] += 1
			return True
		return False
	return drop


def random_drop(rate : float, seed : int):
	# Each DTLS packet dropped with the given probability, the same sequence for the same seed. One
	# generator per direction, so the order in which the two peers' packets reach the relay does
	# not change which ones are dropped.
	generators = [ random.Random(seed * 2), random.Random(seed * 2 + 1) ]
	return lambda direction, packet: generators[direction].random() < rate


def handshake(limit : int, timeout : float = 60, drop = None) -> dict:
	armed_before, cpu_before = log['timer_armed'], cpu_seconds()
	state = connect(drop or alternate_drop(limit))
	wait_until(lambda: state['opened_at'] is not None or state['failed_at'] is not None, timeout)
	result = { 'opened': state['opened_at'] is not None, 'seconds': round(state['opened_at'] or state['failed_at'] or timeout, 3),
		'timer_armed': log['timer_armed'] - armed_before, 'dropped': sum(state['relay'].dropped), 'dtls_packets': state['relay'].sent, 'cpu_seconds_handshake': round(cpu_seconds() - cpu_before, 3) }
	return result, state


def flood(state : dict) -> dict:
	payload = b'm' * 1024
	cpu_before, began = cpu_seconds(), time.monotonic()
	for _ in range(20000):
		while library.rtcGetBufferedAmount(state['channel']) > 1 << 20:
			time.sleep(0.0005)
		library.rtcSendMessage(state['channel'], payload, len(payload))
	complete = wait_until(lambda: state['received'] >= 20000, 60)
	seconds = time.monotonic() - began
	return { 'received': state['received'], 'complete': complete, 'mbit_s': round(state['received'] * 1024 * 8 / seconds / 1e6, 1),
		'cpu_ms_per_mib': round(1000 * (cpu_seconds() - cpu_before) / (state['received'] / 1024), 2) }


if scenario == 'random_handshake':
	result, _ = handshake(0, 90, random_drop(0.3, int(os.environ.get('SEED', '1'))))
elif scenario == 'lossy_handshake':
	result, _ = handshake(4)
elif scenario == 'silent_peer':
	cpu_before = cpu_seconds()
	state = connect(lambda direction, packet: direction == 0) # nothing of the answerer's DTLS reaches the offerer
	wait_until(lambda: state['failed_at'] is not None, 60)
	cpu_used = cpu_seconds() - cpu_before
	began = state['began'] - start
	result = { 'failed_after': state['failed_at'] and round(state['failed_at'], 1), 'retransmissions_at': [ round(at - began, 1) for at in log['retransmitted'] ],
		'timer_armed': log['timer_armed'], 'cpu_seconds': round(cpu_used, 2) }
elif scenario == 'flood_after_loss':
	result, state = handshake(4)
	library.rtcInitLogger(3, callback(LOG, on_log)) # warnings only: per-message verbose logs would dominate
	time.sleep(2.5) # let the handshake timers fire on the connected transport
	if result['opened']:
		result.update(flood(state))
elif scenario == 'connect':
	result, _ = handshake(0)
elif scenario == 'messages':
	result, state = handshake(0)
	library.rtcInitLogger(3, callback(LOG, on_log))
	time.sleep(2.5)
	result.update(flood(state))
elif scenario == 'live':
	results = []
	running = [ True ]

	def ticker():
		cpu_last, time_last = cpu_seconds(), time.monotonic()
		while running[0]:
			time.sleep(0.1)
			cpu_now, time_now = cpu_seconds(), time.monotonic()
			emit(type = 'tick', t = round(time_now - start, 2), timer_armed = log['timer_armed'], cpu_percent = round(100 * (cpu_now - cpu_last) / (time_now - time_last)), handshakes = results)
			cpu_last, time_last = cpu_now, time_now

	threading.Thread(target = ticker, daemon = True).start()
	for index in range(5):
		handshake_result, _ = handshake(4, 40)
		results.append(handshake_result)
	time.sleep(1)
	running[0] = False
	result = { 'handshakes': results }
emit(type = 'result', scenario = scenario, **result)
os._exit(0) # the scenario is measured; a stuck library thread must not keep the process alive
