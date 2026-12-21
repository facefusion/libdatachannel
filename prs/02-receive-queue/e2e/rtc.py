import ctypes
import json
import socket
import threading
import time

# ctypes binding for the parts of the libdatachannel C API this harness uses


class Reliability(ctypes.Structure):
	_fields_ = [ ('unordered', ctypes.c_bool), ('unreliable', ctypes.c_bool), ('maxPacketLifeTime', ctypes.c_uint), ('maxRetransmits', ctypes.c_uint) ]


class DataChannelInit(ctypes.Structure):
	_fields_ = [ ('reliability', Reliability), ('protocol', ctypes.c_char_p), ('negotiated', ctypes.c_bool), ('manualStream', ctypes.c_bool), ('stream', ctypes.c_uint16) ]


class Configuration(ctypes.Structure):
	_fields_ =\
	[
		('iceServers', ctypes.POINTER(ctypes.c_char_p)),
		('iceServersCount', ctypes.c_int),
		('proxyServer', ctypes.c_char_p),
		('bindAddress', ctypes.c_char_p),
		('certificateType', ctypes.c_int),
		('certificatePemFile', ctypes.c_char_p),
		('keyPemFile', ctypes.c_char_p),
		('keyPemPass', ctypes.c_char_p),
		('iceTransportPolicy', ctypes.c_int),
		('enableIceTcp', ctypes.c_bool),
		('enableIceUdpMux', ctypes.c_bool),
		('disableAutoNegotiation', ctypes.c_bool),
		('forceMediaTransport', ctypes.c_bool),
		('portRangeBegin', ctypes.c_uint16),
		('portRangeEnd', ctypes.c_uint16),
		('mtu', ctypes.c_int),
		('maxMessageSize', ctypes.c_int),
		('disableFingerprintVerification', ctypes.c_bool)
	]


class WsServerConfiguration(ctypes.Structure):
	_fields_ =\
	[
		('port', ctypes.c_uint16),
		('enableTls', ctypes.c_bool),
		('certificatePemFile', ctypes.c_char_p),
		('keyPemFile', ctypes.c_char_p),
		('keyPemPass', ctypes.c_char_p),
		('bindAddress', ctypes.c_char_p),
		('connectionTimeoutMs', ctypes.c_int),
		('maxMessageSize', ctypes.c_int)
	]


MESSAGE_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p)
GATHERING_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
CLIENT_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
LOG_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p)


def load(so_path : str) -> ctypes.CDLL:
	library = ctypes.CDLL(so_path)
	signatures =\
	{
		'rtcInitLogger': ([ ctypes.c_int, LOG_CALLBACK ], None),
		'rtcCreatePeerConnection': ([ ctypes.POINTER(Configuration) ], ctypes.c_int),
		'rtcClosePeerConnection': ([ ctypes.c_int ], ctypes.c_int),
		'rtcDeletePeerConnection': ([ ctypes.c_int ], ctypes.c_int),
		'rtcSetGatheringStateChangeCallback': ([ ctypes.c_int, GATHERING_CALLBACK ], ctypes.c_int),
		'rtcSetLocalDescription': ([ ctypes.c_int, ctypes.c_char_p ], ctypes.c_int),
		'rtcSetRemoteDescription': ([ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ], ctypes.c_int),
		'rtcGetLocalDescription': ([ ctypes.c_int, ctypes.c_char_p, ctypes.c_int ], ctypes.c_int),
		'rtcCreateDataChannelEx': ([ ctypes.c_int, ctypes.c_char_p, ctypes.POINTER(DataChannelInit) ], ctypes.c_int),
		'rtcSetMessageCallback': ([ ctypes.c_int, MESSAGE_CALLBACK ], ctypes.c_int),
		'rtcSendMessage': ([ ctypes.c_int, ctypes.c_char_p, ctypes.c_int ], ctypes.c_int),
		'rtcReceiveMessage': ([ ctypes.c_int, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int) ], ctypes.c_int),
		'rtcGetAvailableAmount': ([ ctypes.c_int ], ctypes.c_int),
		'rtcGetBufferedAmount': ([ ctypes.c_int ], ctypes.c_int),
		'rtcClose': ([ ctypes.c_int ], ctypes.c_int),
		'rtcDelete': ([ ctypes.c_int ], ctypes.c_int),
		'rtcIsOpen': ([ ctypes.c_int ], ctypes.c_bool),
		'rtcIsClosed': ([ ctypes.c_int ], ctypes.c_bool),
		'rtcCreateWebSocket': ([ ctypes.c_char_p ], ctypes.c_int),
		'rtcCreateWebSocketServer': ([ ctypes.POINTER(WsServerConfiguration), CLIENT_CALLBACK ], ctypes.c_int),
		'rtcDeleteWebSocketServer': ([ ctypes.c_int ], ctypes.c_int),
		'rtcGetWebSocketServerPort': ([ ctypes.c_int ], ctypes.c_int)
	}
	for name, (argtypes, restype) in signatures.items():
		function = getattr(library, name)
		function.argtypes = argtypes
		function.restype = restype
	library.rtcInitLogger(2, LOG_CALLBACK(0)) # RTC_LOG_ERROR to stdout would mix with our protocol
	return library


def create_peer(library : ctypes.CDLL) -> int:
	configuration = Configuration()
	configuration.bindAddress = b'127.0.0.1'
	return library.rtcCreatePeerConnection(ctypes.byref(configuration))


def negotiated_channel(library : ctypes.CDLL, peer : int, label : str, stream : int) -> int:
	init = DataChannelInit()
	init.negotiated = True
	init.manualStream = True
	init.stream = stream
	return library.rtcCreateDataChannelEx(peer, label.encode(), ctypes.byref(init))


def local_description(library : ctypes.CDLL, peer : int, description_type : str, gathered : threading.Event) -> str:
	if description_type == 'offer': # the answer is created automatically with the remote offer
		library.rtcSetLocalDescription(peer, description_type.encode())
	gathered.wait(10)
	buffer = ctypes.create_string_buffer(16384)
	library.rtcGetLocalDescription(peer, buffer, len(buffer))
	return buffer.value.decode()


def gathering_callback(gathered : threading.Event) -> GATHERING_CALLBACK:
	def handle(peer : int, state : int, pointer : int) -> None:
		if state == 2: # RTC_GATHERING_COMPLETE
			gathered.set()
	return GATHERING_CALLBACK(handle)


def wait_until(predicate, timeout : float) -> bool:
	deadline = time.monotonic() + timeout
	while not predicate():
		if time.monotonic() > deadline:
			return False
		time.sleep(0.005)
	return True


class Line:
	# JSON lines over a local TCP socket, used for signaling and control between the two peers

	def __init__(self, connection : socket.socket) -> None:
		self.connection = connection
		self.reader = connection.makefile('r')
		self.lock = threading.Lock()

	def send(self, **message) -> None:
		with self.lock:
			self.connection.sendall((json.dumps(message) + '\n').encode())

	def receive(self) -> dict:
		line = self.reader.readline()
		return json.loads(line) if line else {}
