import ctypes
import json
import os
import resource
import socket
import sys
import threading
import time

# scenario.py so_path scenario [stream]
# Runs one WebSocket scenario in this process against a WebSocketServer of the given build, created
# through the C API, and prints one JSON result line. With "stream", the live scenario prints
# {"type": "tick"} lines every 100 ms.
#
# Scenarios:
#   frame_length       a frame whose 64-bit length has its top bit set, then 8 MiB of payload
#   handshake_flood    HTTP headers that never end, 8 MiB of them
#   fd_exhaustion      the server runs out of file descriptors for 1 s, then 20 new clients connect
#   large_message      messages of 70000 and 200000 bytes, echoed back, checked byte for byte
#   handshakes         regression: 300 complete handshakes one after the other
#   messages           regression: 20000 messages of 1 KiB from a C API client, echoed back
#   live               a client pinging through the server while the three attacks run in turn

so_path, scenario = sys.argv[1], sys.argv[2]
streaming = len(sys.argv) > 3 and sys.argv[3] == 'stream'
output_lock = threading.Lock()


def emit(**message) -> None:
	with output_lock:
		sys.stdout.write(json.dumps(message) + '\n')
		sys.stdout.flush()


class WsServerConfiguration(ctypes.Structure):
	_fields_ = [ ('port', ctypes.c_uint16), ('enableTls', ctypes.c_bool), ('certificatePemFile', ctypes.c_char_p), ('keyPemFile', ctypes.c_char_p),
		('keyPemPass', ctypes.c_char_p), ('bindAddress', ctypes.c_char_p), ('connectionTimeoutMs', ctypes.c_int), ('maxMessageSize', ctypes.c_int) ]


ID = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p)
PAIR = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
MESSAGE = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p)
LOG = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p)

library = ctypes.CDLL(so_path)
for name, argtypes, restype in [
	('rtcInitLogger', [ ctypes.c_int, LOG ], None),
	('rtcCreateWebSocketServer', [ ctypes.POINTER(WsServerConfiguration), PAIR ], ctypes.c_int),
	('rtcGetWebSocketServerPort', [ ctypes.c_int ], ctypes.c_int),
	('rtcCreateWebSocket', [ ctypes.c_char_p ], ctypes.c_int),
	('rtcSetOpenCallback', [ ctypes.c_int, ID ], ctypes.c_int),
	('rtcSetClosedCallback', [ ctypes.c_int, ID ], ctypes.c_int),
	('rtcSetMessageCallback', [ ctypes.c_int, MESSAGE ], ctypes.c_int),
	('rtcSendMessage', [ ctypes.c_int, ctypes.c_char_p, ctypes.c_int ], ctypes.c_int),
	('rtcGetBufferedAmount', [ ctypes.c_int ], ctypes.c_int),
	('rtcIsOpen', [ ctypes.c_int ], ctypes.c_bool),
]:
	function = getattr(library, name)
	function.argtypes = argtypes
	function.restype = restype
library.rtcInitLogger(1, LOG(0)) # fatal only: the protocol is on stdout

keep = [] # ctypes callbacks must outlive the library's use of them
server_sockets = []


def callback(kind, function):
	wrapped = kind(function)
	keep.append(wrapped)
	return wrapped


def on_echo(socket_id, message, size, pointer):
	data = ctypes.string_at(message, size if size >= 0 else -size - 1)
	library.rtcSendMessage(socket_id, data, size)


def on_client(server, socket_id, pointer):
	server_sockets.append(socket_id) # keep them alive; the server decides when they close
	library.rtcSetMessageCallback(socket_id, callback(MESSAGE, on_echo))


def start_server() -> int:
	configuration = WsServerConfiguration()
	configuration.bindAddress = b'127.0.0.1'
	server = library.rtcCreateWebSocketServer(ctypes.byref(configuration), callback(PAIR, on_client))
	return library.rtcGetWebSocketServerPort(server)


def wait_until(predicate, timeout : float) -> bool:
	deadline = time.monotonic() + timeout
	while not predicate():
		if time.monotonic() > deadline:
			return False
		time.sleep(0.01)
	return True


def rss_mib() -> float:
	with open('/proc/self/status') as file:
		for line in file:
			if line.startswith('VmRSS:'):
				return int(line.split()[1]) / 1024
	return 0.0


def cpu_seconds() -> float:
	usage = resource.getrusage(resource.RUSAGE_SELF)
	return usage.ru_utime + usage.ru_stime


HANDSHAKE = (b'GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
	b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n')


def raw_handshake(port : int, timeout : float = 3) -> socket.socket:
	connection = socket.create_connection(('127.0.0.1', port), timeout = timeout)
	connection.sendall(HANDSHAKE)
	response = b''
	while b'\r\n\r\n' not in response:
		chunk = connection.recv(4096)
		if not chunk:
			break
		response += chunk
	if not response.startswith(b'HTTP/1.1 101'):
		connection.close()
		raise ConnectionError('handshake failed: %r' % response[:40])
	return connection


def send_until_closed(connection : socket.socket, chunks, timeout : float) -> dict:
	# Sends chunk after chunk; returns how much the server took before closing the connection
	connection.settimeout(0.2)
	sent, closed, response = 0, False, b''
	deadline = time.monotonic() + timeout
	for chunk in chunks:
		if time.monotonic() > deadline:
			break
		try:
			connection.sendall(chunk)
			sent += len(chunk)
		except (BrokenPipeError, ConnectionResetError, socket.timeout):
			pass
		try:
			data = connection.recv(65536, socket.MSG_DONTWAIT)
			if data == b'':
				closed = True
				break
			response += data
		except (BlockingIOError, socket.timeout):
			pass
		except ConnectionResetError:
			closed = True
			break
	if not closed:
		# Give the server a moment to react to what it has received
		connection.settimeout(1.0)
		try:
			while True:
				data = connection.recv(65536)
				if not data:
					closed = True
					break
				response += data
		except socket.timeout:
			pass
		except ConnectionResetError:
			closed = True
	connection.close()
	return { 'closed': closed, 'sent_mib': round(sent / 2**20, 2), 'response': response[:32].decode('latin-1') }


def attack(port : int, kind : str) -> dict:
	rss_before, cpu_before, began = rss_mib(), cpu_seconds(), time.monotonic()
	if kind == 'frame_length':
		connection = raw_handshake(port)
		header = bytes([ 0x82, 0xFF ]) + (0xFFFFFFFFFFFFFFF2).to_bytes(8, 'big') + bytes(4)
		chunks = [ header ] + [ b'A' * 65536 ] * 128
	else:
		connection = socket.create_connection(('127.0.0.1', port), timeout = 3)
		chunks = [ b'GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n' ] + [ b''.join(b'X-Filler-%05d: %s\r\n' % (index * 1000 + line, b'f' * 48) for line in range(1000)) for index in range(128) ]
	result = send_until_closed(connection, chunks, 20)
	time.sleep(0.3) # let the server finish with what it buffered
	result.update(rss_growth_mib = round(rss_mib() - rss_before, 1), cpu_seconds = round(cpu_seconds() - cpu_before, 2), seconds = round(time.monotonic() - began, 2))
	return result


def fd_exhaustion(port : int, window : float = 1.0) -> dict:
	soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
	pending = socket.socket()
	lowest_free = os.dup(0)
	os.close(lowest_free)
	resource.setrlimit(resource.RLIMIT_NOFILE, (lowest_free, hard))
	cpu_before = cpu_seconds()
	pending.connect_ex(('127.0.0.1', port))
	time.sleep(window)
	cpu_during = cpu_seconds() - cpu_before
	resource.setrlimit(resource.RLIMIT_NOFILE, (soft, hard))
	pending.close()
	accepted = 0
	for _ in range(20):
		try:
			raw_handshake(port, timeout = 1).close()
			accepted += 1
		except (OSError, ConnectionError):
			pass
	return { 'accepted_after': accepted, 'of': 20, 'cpu_percent_during': round(100 * cpu_during / window) }


def large_message(port : int) -> dict:
	received = {}
	opened = threading.Event()

	def on_open(socket_id, pointer):
		opened.set()

	def on_message(socket_id, message, size, pointer):
		received[size] = ctypes.string_at(message, size)

	client = library.rtcCreateWebSocket(('ws://127.0.0.1:%d/' % port).encode())
	library.rtcSetOpenCallback(client, callback(ID, on_open))
	library.rtcSetMessageCallback(client, callback(MESSAGE, on_message))
	if not opened.wait(5):
		return { 'error': 'client did not open' }
	intact = 0
	for size in (70000, 200000):
		payload = bytes((index * 7) & 0xFF for index in range(size))
		library.rtcSendMessage(client, payload, size)
		wait_until(lambda: size in received, 5)
		intact += received.get(size) == payload
	return { 'intact': intact, 'of': 2 }


def handshakes(port : int) -> dict:
	times = []
	for _ in range(300):
		began = time.monotonic()
		raw_handshake(port).close()
		times.append((time.monotonic() - began) * 1000)
	times.sort()
	return { 'count': len(times), 'ms_p50': round(times[len(times) // 2], 3), 'ms_p95': round(times[int(len(times) * 0.95)], 3) }


def messages(port : int) -> dict:
	count = [ 0 ]
	opened = threading.Event()

	def on_open(socket_id, pointer):
		opened.set()

	def on_message(socket_id, message, size, pointer):
		count[0] += 1

	client = library.rtcCreateWebSocket(('ws://127.0.0.1:%d/' % port).encode())
	library.rtcSetOpenCallback(client, callback(ID, on_open))
	library.rtcSetMessageCallback(client, callback(MESSAGE, on_message))
	if not opened.wait(5):
		return { 'error': 'client did not open' }
	payload = b'm' * 1024
	began = time.monotonic()
	for _ in range(20000):
		while library.rtcGetBufferedAmount(client) > 1 << 20:
			time.sleep(0.0005)
		library.rtcSendMessage(client, payload, len(payload))
	complete = wait_until(lambda: count[0] >= 20000, 60)
	seconds = time.monotonic() - began
	return { 'received': count[0], 'complete': complete, 'mbit_s': round(count[0] * 1024 * 8 / seconds / 1e6, 1) }


def live(port : int) -> dict:
	# A client pings through the server every 100 ms while the attacks run one after the other.
	# The ticker opens no files: during fd_exhaustion there is no descriptor to open them with.
	state = { 'phase': 'normal', 'pongs': 0, 'last_pong': time.monotonic(), 'results': {} }
	opened = threading.Event()
	start = time.monotonic()

	def on_open(socket_id, pointer):
		opened.set()

	def on_message(socket_id, message, size, pointer):
		state['pongs'] += 1
		state['last_pong'] = time.monotonic()

	client = library.rtcCreateWebSocket(('ws://127.0.0.1:%d/' % port).encode())
	library.rtcSetOpenCallback(client, callback(ID, on_open))
	library.rtcSetMessageCallback(client, callback(MESSAGE, on_message))
	opened.wait(5)
	running = [ True ]

	def ticker():
		cpu_last, time_last = cpu_seconds(), time.monotonic()
		while running[0]:
			library.rtcSendMessage(client, b'ping', 4)
			time.sleep(0.1)
			cpu_now, time_now = cpu_seconds(), time.monotonic()
			emit(type = 'tick', t = round(time_now - start, 2), phase = state['phase'], cpu_percent = round(100 * (cpu_now - cpu_last) / (time_now - time_last)),
				pongs = state['pongs'], results = state['results'])
			cpu_last, time_last = cpu_now, time_now

	threading.Thread(target = ticker, daemon = True).start()
	time.sleep(1.5)
	for phase in ('handshake_flood', 'frame_length', 'fd_exhaustion'):
		state['phase'] = phase
		state['results'][phase] = fd_exhaustion(port, 2.0) if phase == 'fd_exhaustion' else attack(port, phase)
		state['phase'] = 'normal'
		time.sleep(1.5)
	running[0] = False
	time.sleep(0.2)
	return state['results']


port = start_server()
result = {
	'frame_length': lambda: attack(port, 'frame_length'),
	'handshake_flood': lambda: attack(port, 'handshake_flood'),
	'fd_exhaustion': lambda: fd_exhaustion(port),
	'large_message': lambda: large_message(port),
	'handshakes': lambda: handshakes(port),
	'messages': lambda: messages(port),
	'live': lambda: live(port),
}[scenario]()
emit(type = 'result', scenario = scenario, **result)
os._exit(0) # the scenario is measured; a stuck library thread must not keep the process alive
