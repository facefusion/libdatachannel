#!/usr/bin/env python3
"""
Integration harness that drives libdatachannel the way facefusion does.

facefusion (https://github.com/facefusion/facefusion, branch v4) loads libdatachannel
through ctypes (facefusion/libraries/datachannel.py) and runs a WebRTC stream server
(facefusion/rtc.py, facefusion/apis/stream_manager.py, stream_event.py): it receives
a browser SDP offer, answers it with recvonly + sendonly VP8/VP9/AV1 and Opus tracks,
receives frames through rtcSetFrameCallback and sends frames back with rtcSendMessage.

This harness mirrors that binding and call sequence verbatim (the "server"), and plays
the browser with a second libdatachannel peer (the "browser"), then runs normal and
unusual scenarios against the pair while watching memory, threads and file descriptors.

  facefusion_client.py <path to libdatachannel.so> [scenario ...]

Run it against an AddressSanitizer build with
  LD_PRELOAD=$(gcc -print-file-name=libasan.so) ASAN_OPTIONS=detect_leaks=0 ...
"""

import ctypes
import gc
import os
import random
import sys
import threading
import time
import traceback
from functools import partial

# --- facefusion binding (facefusion/libraries/datachannel.py, v4), kept verbatim --------

FRAME_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
CLOSED_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p)
REMB_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_uint, ctypes.c_void_p)


def init_ctypes(library):
	library.rtcInitLogger.argtypes = [ ctypes.c_int, ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p) ]
	library.rtcInitLogger.restype = None
	library.rtcInitLogger(2, ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p)(0))
	library.rtcCreatePeerConnection.restype = ctypes.c_int
	library.rtcDeletePeerConnection.argtypes = [ ctypes.c_int ]
	library.rtcDeletePeerConnection.restype = ctypes.c_int
	library.rtcSetLocalDescription.argtypes = [ ctypes.c_int, ctypes.c_char_p ]
	library.rtcSetLocalDescription.restype = ctypes.c_int
	library.rtcSetRemoteDescription.argtypes = [ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ]
	library.rtcSetRemoteDescription.restype = ctypes.c_int
	library.rtcAddTrackEx.restype = ctypes.c_int
	library.rtcSendMessage.argtypes = [ ctypes.c_int, ctypes.c_void_p, ctypes.c_int ]
	library.rtcSendMessage.restype = ctypes.c_int
	library.rtcSetAV1Packetizer.restype = ctypes.c_int
	library.rtcSetVP8Packetizer.restype = ctypes.c_int
	library.rtcSetVP9Packetizer.restype = ctypes.c_int
	library.rtcChainRtcpSrReporter.argtypes = [ ctypes.c_int ]
	library.rtcChainRtcpSrReporter.restype = ctypes.c_int
	library.rtcSetTrackRtpTimestamp.argtypes = [ ctypes.c_int, ctypes.c_uint32 ]
	library.rtcSetTrackRtpTimestamp.restype = ctypes.c_int
	library.rtcIsOpen.argtypes = [ ctypes.c_int ]
	library.rtcIsOpen.restype = ctypes.c_bool
	library.rtcChainRtcpNackResponder.argtypes = [ ctypes.c_int, ctypes.c_uint ]
	library.rtcChainRtcpNackResponder.restype = ctypes.c_int
	library.rtcGetLocalDescription.argtypes = [ ctypes.c_int, ctypes.c_char_p, ctypes.c_int ]
	library.rtcGetLocalDescription.restype = ctypes.c_int
	library.rtcSetOpusPacketizer.restype = ctypes.c_int
	library.rtcGetPayloadTypesForCodec.argtypes = [ ctypes.c_char_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int), ctypes.c_int ]
	library.rtcGetPayloadTypesForCodec.restype = ctypes.c_int
	library.rtcSetAV1Depacketizer.argtypes = [ ctypes.c_int, ctypes.c_int ]
	library.rtcSetAV1Depacketizer.restype = ctypes.c_int
	library.rtcSetVP8Depacketizer.restype = ctypes.c_int
	library.rtcSetVP9Depacketizer.restype = ctypes.c_int
	library.rtcSetOpusDepacketizer.restype = ctypes.c_int
	library.rtcChainRtcpReceivingSession.argtypes = [ ctypes.c_int ]
	library.rtcChainRtcpReceivingSession.restype = ctypes.c_int
	library.rtcSetFrameCallback.argtypes = [ ctypes.c_int, FRAME_CALLBACK ]
	library.rtcSetFrameCallback.restype = ctypes.c_int
	library.rtcSetUserPointer.argtypes = [ ctypes.c_int, ctypes.c_void_p ]
	library.rtcSetUserPointer.restype = None
	library.rtcChainRembHandler.argtypes = [ ctypes.c_int, REMB_CALLBACK ]
	library.rtcChainRembHandler.restype = ctypes.c_int
	library.rtcRequestBitrate.argtypes = [ ctypes.c_int, ctypes.c_uint ]
	library.rtcRequestBitrate.restype = ctypes.c_int
	library.rtcSetClosedCallback.argtypes = [ ctypes.c_int, CLOSED_CALLBACK ]
	library.rtcSetClosedCallback.restype = ctypes.c_int
	return library


class RtcConfiguration(ctypes.Structure):
	_fields_ = [
		('iceServers', ctypes.POINTER(ctypes.c_char_p)), ('iceServersCount', ctypes.c_int),
		('proxyServer', ctypes.c_char_p), ('bindAddress', ctypes.c_char_p),
		('certificateType', ctypes.c_int), ('certificatePemFile', ctypes.c_char_p),
		('keyPemFile', ctypes.c_char_p), ('keyPemPass', ctypes.c_char_p),
		('iceTransportPolicy', ctypes.c_int), ('enableIceTcp', ctypes.c_bool),
		('enableIceUdpMux', ctypes.c_bool), ('disableAutoNegotiation', ctypes.c_bool),
		('forceMediaTransport', ctypes.c_bool), ('portRangeBegin', ctypes.c_ushort),
		('portRangeEnd', ctypes.c_ushort), ('mtu', ctypes.c_int), ('maxMessageSize', ctypes.c_int),
		('disableFingerprintVerification', ctypes.c_bool)
	]


class RtcTrackInit(ctypes.Structure):
	_fields_ = [
		('direction', ctypes.c_int), ('codec', ctypes.c_int), ('payloadType', ctypes.c_int),
		('ssrc', ctypes.c_uint32), ('mid', ctypes.c_char_p), ('name', ctypes.c_char_p),
		('msid', ctypes.c_char_p), ('trackId', ctypes.c_char_p), ('profile', ctypes.c_char_p)
	]


class RtcPacketizerInit(ctypes.Structure):
	_fields_ = [
		('ssrc', ctypes.c_uint32), ('cname', ctypes.c_char_p), ('payloadType', ctypes.c_uint8),
		('clockRate', ctypes.c_uint32), ('sequenceNumber', ctypes.c_uint16), ('timestamp', ctypes.c_uint32),
		('maxFragmentSize', ctypes.c_uint16), ('nalSeparator', ctypes.c_int), ('obuPacketization', ctypes.c_int),
		('playoutDelayId', ctypes.c_uint8), ('playoutDelayMin', ctypes.c_uint16), ('playoutDelayMax', ctypes.c_uint16),
		('colorSpaceId', ctypes.c_uint8), ('colorChromaSitingHorz', ctypes.c_uint8),
		('colorChromaSitingVert', ctypes.c_uint8), ('colorRange', ctypes.c_uint8),
		('colorPrimaries', ctypes.c_uint8), ('colorTransfer', ctypes.c_uint8), ('colorMatrix', ctypes.c_uint8)
	]


class RtcFrameInfo(ctypes.Structure):
	_fields_ = [ ('timestamp', ctypes.c_uint32), ('payloadType', ctypes.c_uint8), ('timestampSeconds', ctypes.c_double) ]


# Extra functions the browser side needs (not used by facefusion)
DESCRIPTION_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)
CANDIDATE_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)
STATE_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
INTERCEPTOR_CALLBACK = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p)
OPEN_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_void_p)


def init_browser_ctypes(library):
	library.rtcSetLocalCandidateCallback.argtypes = [ ctypes.c_int, CANDIDATE_CALLBACK ]
	library.rtcSetStateChangeCallback.argtypes = [ ctypes.c_int, STATE_CALLBACK ]
	library.rtcSetGatheringStateChangeCallback.argtypes = [ ctypes.c_int, STATE_CALLBACK ]
	library.rtcSetMediaInterceptorCallback.argtypes = [ ctypes.c_int, INTERCEPTOR_CALLBACK ]
	library.rtcSetOpenCallback.argtypes = [ ctypes.c_int, OPEN_CALLBACK ]
	library.rtcAddRemoteCandidate.argtypes = [ ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p ]
	library.rtcCreateOpaqueMessage.argtypes = [ ctypes.c_void_p, ctypes.c_int ]
	library.rtcCreateOpaqueMessage.restype = ctypes.c_void_p
	library.rtcGetRemoteDescription.argtypes = [ ctypes.c_int, ctypes.c_char_p, ctypes.c_int ]
	library.rtcRequestKeyframe.argtypes = [ ctypes.c_int ]
	library.rtcChainPliHandler.argtypes = [ ctypes.c_int, OPEN_CALLBACK ]
	library.rtcSetThreadPoolSize.argtypes = [ ctypes.c_uint ]
	library.rtcCleanup.restype = None


# --- facefusion server logic (facefusion/rtc.py, stream_manager.negotiate_video, v4) -----

CODEC = { 'vp8': 1, 'vp9': 2, 'av1': 4, 'opus': 128 }


class Server:
	"""facefusion's side, same calls in the same order."""

	def __init__(self, lib):
		self.lib = lib
		self.keep = []

	def create_peer_connection(self):
		configuration = RtcConfiguration()
		configuration.enableIceUdpMux = True
		configuration.forceMediaTransport = True
		configuration.disableAutoNegotiation = True
		return self.lib.rtcCreatePeerConnection(ctypes.byref(configuration))

	def get_payload_type(self, sdp_offer, codec):
		buffer = (ctypes.c_int * 16)()
		total = self.lib.rtcGetPayloadTypesForCodec(sdp_offer.encode(), codec.lower().encode(), buffer, 16)
		if total:
			return buffer[0]
		return 0

	def track_init(self, kind, direction, codec, payload_type):
		init = RtcTrackInit()
		init.name = kind.encode()
		init.payloadType = payload_type
		mids = { ('video', 'sendonly'): (b'1', 42, 1), ('video', 'recvonly'): (b'0', 44, 2),
		         ('audio', 'sendonly'): (b'3', 43, 1), ('audio', 'recvonly'): (b'2', 45, 2) }
		init.mid, init.ssrc, init.direction = mids[(kind, direction)]
		init.codec = CODEC[codec]
		self.keep.append(init)
		return ctypes.byref(init)

	def add_video_track(self, pc, direction, codec, payload_type):
		track = self.lib.rtcAddTrackEx(pc, self.track_init('video', direction, codec, payload_type))
		if direction == 'sendonly':
			packetizer = RtcPacketizerInit(ssrc = 42, cname = b'video', payloadType = payload_type, clockRate = 90000, maxFragmentSize = 1200)
			self.keep.append(packetizer)
			if codec == 'av1':
				packetizer.obuPacketization = 1
				self.lib.rtcSetAV1Packetizer(track, ctypes.byref(packetizer))
			if codec == 'vp8':
				self.lib.rtcSetVP8Packetizer(track, ctypes.byref(packetizer))
			if codec == 'vp9':
				self.lib.rtcSetVP9Packetizer(track, ctypes.byref(packetizer))
			self.lib.rtcChainRtcpSrReporter(track)
			self.lib.rtcChainRtcpNackResponder(track, 512)
		else:
			depacketizer = RtcPacketizerInit(ssrc = 0, cname = b'video', payloadType = payload_type, clockRate = 90000)
			self.keep.append(depacketizer)
			if codec == 'av1':
				self.lib.rtcSetAV1Depacketizer(track, 1)
			if codec == 'vp8':
				self.lib.rtcSetVP8Depacketizer(track, ctypes.byref(depacketizer))
			if codec == 'vp9':
				self.lib.rtcSetVP9Depacketizer(track, ctypes.byref(depacketizer))
			self.lib.rtcChainRtcpReceivingSession(track)
		return track

	def add_audio_track(self, pc, direction, codec, payload_type):
		track = self.lib.rtcAddTrackEx(pc, self.track_init('audio', direction, codec, payload_type))
		packetizer = RtcPacketizerInit(ssrc = 43 if direction == 'sendonly' else 0, cname = b'audio', payloadType = payload_type, clockRate = 48000)
		self.keep.append(packetizer)
		if direction == 'sendonly':
			self.lib.rtcSetOpusPacketizer(track, ctypes.byref(packetizer))
			self.lib.rtcChainRtcpSrReporter(track)
		else:
			self.lib.rtcSetOpusDepacketizer(track, ctypes.byref(packetizer))
			self.lib.rtcChainRtcpReceivingSession(track)
		return track

	def create_sdp_answer(self, pc, size = 8192):
		self.lib.rtcSetLocalDescription(pc, b'answer')
		buffer = ctypes.create_string_buffer(size)
		if self.lib.rtcGetLocalDescription(pc, buffer, size) > 0:
			return buffer.value.decode()
		return None

	def negotiate_video(self, sdp_offer):
		codec = 'vp8'
		if self.get_payload_type(sdp_offer, 'vp9'):
			codec = 'vp9'
		if self.get_payload_type(sdp_offer, 'av1'):
			codec = 'av1'
		payload_type = self.get_payload_type(sdp_offer, codec)
		if not payload_type:
			return None
		pc = self.create_peer_connection()
		peer = { 'peer_connection': pc, 'codec': codec }
		peer['video_receiver'] = self.add_video_track(pc, 'recvonly', codec, payload_type)
		peer['video_sender'] = self.add_video_track(pc, 'sendonly', codec, payload_type)
		peer['sender_bitrate'] = ctypes.c_uint(0)
		self.wire_sender_bitrate(peer['video_sender'], peer['sender_bitrate'])
		audio_payload_type = self.get_payload_type(sdp_offer, 'opus')
		if audio_payload_type:
			peer['audio_receiver'] = self.add_audio_track(pc, 'recvonly', 'opus', audio_payload_type)
			peer['audio_sender'] = self.add_audio_track(pc, 'sendonly', 'opus', audio_payload_type)
		self.lib.rtcSetRemoteDescription(pc, sdp_offer.encode(), b'offer')
		peer['answer'] = self.create_sdp_answer(pc)
		if peer['answer']:
			return peer
		self.lib.rtcDeletePeerConnection(pc)
		return None

	def wire_sender_bitrate(self, track, bitrate):
		@REMB_CALLBACK
		def handle_sender_bitrate(_, value, pointer):
			ctypes.cast(pointer, ctypes.POINTER(ctypes.c_uint)).contents.value = value // 1000
		self.keep.append(handle_sender_bitrate)
		self.lib.rtcSetUserPointer(track, ctypes.cast(ctypes.byref(bitrate), ctypes.c_void_p))
		self.lib.rtcChainRembHandler(track, handle_sender_bitrate)

	def create_receive_event(self, track, frame_handler):
		event = threading.Event()

		def dispatch_frame(handler, tr, data, size, info, pointer):
			handler(ctypes.string_at(data, size), ctypes.cast(info, ctypes.POINTER(ctypes.c_uint32)).contents.value)

		def dispatch_event(e, tr, pointer):
			e.set()

		frame_callback = FRAME_CALLBACK(partial(dispatch_frame, frame_handler))
		close_callback = CLOSED_CALLBACK(partial(dispatch_event, event))
		self.lib.rtcSetFrameCallback(track, frame_callback)
		self.lib.rtcSetClosedCallback(track, close_callback)
		event.frame_callback = frame_callback
		event.close_callback = close_callback
		return event

	def destroy_receive_event(self, track):
		self.lib.rtcSetFrameCallback(track, FRAME_CALLBACK(0))
		self.lib.rtcSetClosedCallback(track, CLOSED_CALLBACK(0))

	def send(self, track, buffer, timestamp):
		if self.lib.rtcIsOpen(track):
			self.lib.rtcSetTrackRtpTimestamp(track, timestamp)
			return self.lib.rtcSendMessage(track, buffer, len(buffer))
		return None

	def delete_peer(self, peer):
		if peer.get('peer_connection'):
			self.lib.rtcDeletePeerConnection(peer['peer_connection'])


# --- the browser side -------------------------------------------------------------------

class Browser:
	"""A libdatachannel peer that offers what a browser would, with mids matching facefusion."""

	def __init__(self, lib, codec = 'vp8', audio = True, video_pt = 96, audio_pt = 111, mids = (b'0', b'1', b'2', b'3')):
		self.lib = lib
		self.keep = []
		self.candidates = []
		self.gathered = threading.Event()
		self.connected = threading.Event()
		self.frames = { 'video': [], 'audio': [] }
		self.frame_lock = threading.Lock()
		self.pc = lib.rtcCreatePeerConnection(ctypes.byref(RtcConfiguration()))

		@STATE_CALLBACK
		def on_gathering(pc, state, ptr):
			if state == 2:
				self.gathered.set()

		@STATE_CALLBACK
		def on_state(pc, state, ptr):
			if state == 2:
				self.connected.set()

		self.keep += [ on_gathering, on_state ]
		lib.rtcSetGatheringStateChangeCallback(self.pc, on_gathering)
		lib.rtcSetStateChangeCallback(self.pc, on_state)

		self.video_send = self._track(b'video', 1, CODEC[codec], video_pt, 1001, mids[0])
		self.video_recv = self._track(b'video', 2, CODEC[codec], video_pt, 1002, mids[1])
		self._packetizer(self.video_send, codec, video_pt, 1001, 90000)
		self._depacketizer(self.video_recv, codec, 'video')
		if audio:
			self.audio_send = self._track(b'audio', 1, CODEC['opus'], audio_pt, 1003, mids[2])
			self.audio_recv = self._track(b'audio', 2, CODEC['opus'], audio_pt, 1004, mids[3])
			self._packetizer(self.audio_send, 'opus', audio_pt, 1003, 48000)
			self._depacketizer(self.audio_recv, 'opus', 'audio')
		else:
			self.audio_send = self.audio_recv = None

	def _track(self, name, direction, codec, pt, ssrc, mid):
		init = RtcTrackInit(direction = direction, codec = codec, payloadType = pt, ssrc = ssrc, mid = mid, name = name)
		self.keep.append(init)
		return self.lib.rtcAddTrackEx(self.pc, ctypes.byref(init))

	def _packetizer(self, track, codec, pt, ssrc, clock):
		init = RtcPacketizerInit(ssrc = ssrc, cname = b'browser', payloadType = pt, clockRate = clock, maxFragmentSize = 1200)
		self.keep.append(init)
		setter = { 'vp8': self.lib.rtcSetVP8Packetizer, 'vp9': self.lib.rtcSetVP9Packetizer,
		           'av1': self.lib.rtcSetAV1Packetizer, 'opus': self.lib.rtcSetOpusPacketizer }[codec]
		if codec == 'av1':
			init.obuPacketization = 1
		setter(track, ctypes.byref(init))
		self.lib.rtcChainRtcpSrReporter(track)

	def _depacketizer(self, track, codec, kind):
		if codec == 'av1':
			self.lib.rtcSetAV1Depacketizer(track, 1)
		else:
			{ 'vp8': self.lib.rtcSetVP8Depacketizer, 'vp9': self.lib.rtcSetVP9Depacketizer,
			  'opus': self.lib.rtcSetOpusDepacketizer }[codec](track)
		self.lib.rtcChainRtcpReceivingSession(track)

		def on_frame(tr, data, size, info, ptr):
			frame_info = ctypes.cast(info, ctypes.POINTER(RtcFrameInfo)).contents
			with self.frame_lock:
				self.frames[kind].append((ctypes.string_at(data, size), frame_info.timestamp))

		callback = FRAME_CALLBACK(on_frame)
		self.keep.append(callback)
		self.lib.rtcSetFrameCallback(track, callback)

	def offer(self, timeout = 5):
		self.lib.rtcSetLocalDescription(self.pc, b'offer')
		self.gathered.wait(timeout)
		buffer = ctypes.create_string_buffer(65536)
		size = self.lib.rtcGetLocalDescription(self.pc, buffer, 65536)
		return buffer.value.decode() if size > 0 else None

	def answer(self, sdp):
		return self.lib.rtcSetRemoteDescription(self.pc, sdp.encode(), b'answer')

	def send(self, track, data, timestamp):
		self.lib.rtcSetTrackRtpTimestamp(track, timestamp)
		return self.lib.rtcSendMessage(track, data, len(data))

	def close(self):
		if self.pc:
			self.lib.rtcDeletePeerConnection(self.pc)
			self.pc = 0


# --- resource probes --------------------------------------------------------------------

def rss_kib():
	with open('/proc/self/status') as f:
		for line in f:
			if line.startswith('VmRSS:'):
				return int(line.split()[1])
	return 0


def thread_count():
	return len(os.listdir('/proc/self/task'))


def fd_count():
	return len(os.listdir('/proc/self/fd'))


def wait_for(predicate, timeout = 5.0, interval = 0.01):
	deadline = time.monotonic() + timeout
	while time.monotonic() < deadline:
		if predicate():
			return True
		time.sleep(interval)
	return predicate()


# --- scenarios ---------------------------------------------------------------------------

class Session:
	"""A connected facefusion server peer + browser peer."""

	def __init__(self, lib, codec = 'vp8', audio = True, mids = (b'0', b'1', b'2', b'3'), offer_filter = None):
		self.lib = lib
		self.codec = codec
		self.server = Server(lib)
		self.browser = Browser(lib, codec = codec, audio = audio, mids = mids)
		self.received = { 'video': [], 'audio': [] }
		self.lock = threading.Lock()
		offer = self.browser.offer()
		if offer_filter:
			offer = offer_filter(offer)
		self.offer = offer
		self.peer = self.server.negotiate_video(offer) if offer else None
		self.events = []
		if self.peer:
			self.browser.answer(self.peer['answer'])
			self.events.append(self.server.create_receive_event(self.peer['video_receiver'], partial(self._on_frame, 'video')))
			if 'audio_receiver' in self.peer:
				self.events.append(self.server.create_receive_event(self.peer['audio_receiver'], partial(self._on_frame, 'audio')))

	def _on_frame(self, kind, data, timestamp):
		with self.lock:
			self.received[kind].append((data, timestamp))

	def wait_open(self, timeout = 10):
		if not self.peer:
			return False
		tracks = [ self.peer['video_sender'], self.peer['video_receiver'], self.browser.video_send, self.browser.video_recv ]
		return wait_for(lambda: all(self.lib.rtcIsOpen(t) for t in tracks), timeout)

	def close(self):
		if self.peer:
			for key in ('video_receiver', 'audio_receiver'):
				if key in self.peer:
					self.server.destroy_receive_event(self.peer[key])
			self.server.delete_peer(self.peer)
			self.peer = None
		self.browser.close()


def frame_payload(index, size, codec = 'vp8'):
	rng = random.Random(index)
	header = index.to_bytes(4, 'big')
	data = header + bytes(rng.getrandbits(8) for _ in range(max(0, size - 4)))
	if codec != 'av1':
		return data
	# AV1 in temporal unit mode is parsed into OBUs: wrap the bytes in one OBU_FRAME with a size field
	length = len(data)
	leb128 = bytearray()
	while True:
		byte = length & 0x7F
		length >>= 7
		leb128.append(byte | (0x80 if length else 0))
		if not length:
			break
	return bytes([0x32]) + bytes(leb128) + data


def stream(session, count = 60, size = 3000, interval = 1 / 120, audio = True, base_timestamp = 0, step = 3000):
	sent = []
	for i in range(count):
		data = frame_payload(i, size, session.codec)
		timestamp = (base_timestamp + i * step) & 0xFFFFFFFF
		session.browser.send(session.browser.video_send, data, timestamp)
		if audio and session.browser.audio_send:
			session.browser.send(session.browser.audio_send, frame_payload(10000 + i, 120), (i * 960) & 0xFFFFFFFF)
		sent.append((data, timestamp))
		time.sleep(interval)
	return sent


class ScenarioFailure(Exception):
	pass


PROCESS_WEDGED = False


def expect(condition, message):
	if not condition:
		raise ScenarioFailure(message)


def scenario_happy_path(lib, codec):
	session = Session(lib, codec = codec)
	try:
		expect(session.peer, 'negotiate_video returned no answer')
		expect(session.wait_open(), 'tracks did not open')
		sent = stream(session)
		expect(wait_for(lambda: len(session.received['video']) >= len(sent) - 2, 5), f"server got {len(session.received['video'])}/{len(sent)} video frames")
		sent_map = dict(sent)
		for data, timestamp in session.received['video']:
			expect(data in sent_map, 'server received a frame that was never sent (corrupted or merged)')
			expect(sent_map[data] == timestamp, f'timestamp mismatch: got {timestamp}, sent {sent_map[data]}')
		timestamps = [ t for _, t in session.received['video'] ]
		expect(timestamps == sorted(timestamps), 'video frames delivered out of order')
		expect(len(session.received['audio']) > 0, 'server got no audio frames')

		# echo back like facefusion's send_video_frames
		for i, (data, timestamp) in enumerate(session.received['video'][:30]):
			session.server.send(session.peer['video_sender'], data, timestamp)
			time.sleep(1 / 120)
		expect(wait_for(lambda: len(session.browser.frames['video']) >= 28, 5), f"browser got {len(session.browser.frames['video'])}/30 echoed frames")
		return f"video {len(session.received['video'])}/{len(sent)}, audio {len(session.received['audio'])}, echoed {len(session.browser.frames['video'])}, answer {len(session.peer['answer'])} bytes"
	finally:
		session.close()


def scenario_answer_buffer(lib):
	"""facefusion reads the answer into a fixed 8192-byte buffer. How close are we, and are candidates in it?"""
	session = Session(lib)
	try:
		expect(session.peer, 'negotiate_video returned no answer')
		answer = session.peer['answer']
		candidates = answer.count('a=candidate')
		buffer = ctypes.create_string_buffer(65536)
		full = lib.rtcGetLocalDescription(session.peer['peer_connection'], buffer, 65536)
		size_for_null = lib.rtcGetLocalDescription(session.peer['peer_connection'], None, 0)
		small = lib.rtcGetLocalDescription(session.peer['peer_connection'], ctypes.create_string_buffer(16), 16)
		return f'answer {len(answer)} bytes with {candidates} candidates at creation; later {full} bytes; size query {size_for_null}; 16-byte buffer -> {small}'
	finally:
		session.close()


def scenario_no_audio(lib):
	session = Session(lib, audio = False)
	try:
		expect(session.peer, 'no answer without audio')
		expect('audio_receiver' not in session.peer, 'audio track added although offer had no opus')
		expect(session.wait_open(), 'tracks did not open')
		stream(session, count = 20, audio = False)
		expect(wait_for(lambda: len(session.received['video']) >= 18, 5), f"server got {len(session.received['video'])}/20 frames")
		return 'ok'
	finally:
		session.close()


def scenario_mid_mismatch(lib):
	"""A browser that numbers its transceivers differently from facefusion's hardcoded mids."""
	results = []
	for mids in [ (b'1', b'0', b'3', b'2'), (b'video0', b'video1', b'audio0', b'audio1'), (b'0', b'1', b'2', b'2') ]:
		session = Session(lib, mids = mids)
		try:
			opened = session.wait_open(4)
			if opened:
				stream(session, count = 10, audio = False)
				wait_for(lambda: len(session.received['video']) >= 8, 2)
			results.append(f"mids {[m.decode() for m in mids]}: answer={'yes' if session.peer else 'no'} open={opened} frames={len(session.received['video'])}")
		finally:
			session.close()
	return '; '.join(results)


def scenario_garbage_offers(lib, iterations = 1500):
	"""Mutated browser offers through negotiate_video: must never crash or hang."""
	base = Browser(lib)
	offer = base.offer()
	base.close()
	server = Server(lib)
	rng = random.Random(1234)
	lines = offer.split('\r\n')
	answered = 0
	for i in range(iterations):
		mutated = list(lines)
		for _ in range(rng.randint(1, 4)):
			op = rng.randint(0, 6)
			j = rng.randrange(len(mutated))
			if op == 0:
				del mutated[j]
			elif op == 1:
				mutated.insert(j, mutated[rng.randrange(len(mutated))])
			elif op == 2:
				line = mutated[j]
				if line:
					k = rng.randrange(len(line))
					mutated[j] = line[:k] + rng.choice(['', ' ', ':', '/', '-1', '99999999999', '\x00', 'a' * 5000, '%']) + line[k + 1:]
			elif op == 3:
				mutated[j] = mutated[j][:rng.randrange(len(mutated[j]) + 1)]
			elif op == 4:
				mutated[j] = rng.choice(['m=video 9 UDP/TLS/RTP/SAVPF', 'a=rtpmap:96', 'a=rtpmap:x VP8/90000', 'a=fmtp:', 'a=ssrc:', 'a=mid:', 'a=extmap:999 x', 'a=rtcp-fb:* nack', 'a=fingerprint:sha-256 ZZ', 'm=', 'a=candidate:1 1 udp 1 1.2.3.4 99999 typ host', 'a=group:BUNDLE'])
			elif op == 5:
				mutated[j] = mutated[j].replace('96', str(rng.choice([0, 127, 128, 255, 256, -1, 2**31])))
			else:
				mutated[j] = mutated[j] * rng.randint(2, 20)
		peer = server.negotiate_video('\r\n'.join(mutated))
		if peer:
			answered += 1
			server.delete_peer(peer)
	return f'{iterations} mutated offers, {answered} answered, no crash'


def scenario_teardown_mid_stream(lib):
	"""Delete facefusion's peer while both sides are streaming, then keep using the dead ids."""
	session = Session(lib)
	expect(session.wait_open(), 'tracks did not open')
	stop = threading.Event()
	errors = []

	def pump(side):
		i = 0
		while not stop.is_set():
			try:
				if side == 'browser':
					session.browser.send(session.browser.video_send, frame_payload(i, 5000), i * 3000)
				else:
					peer = session.peer
					if peer:
						session.server.send(peer['video_sender'], frame_payload(i, 5000), i * 3000)
			except Exception as e:
				errors.append(repr(e))
			i += 1
			time.sleep(0.002)

	threads = [ threading.Thread(target = pump, args = (s,)) for s in ('browser', 'server') ]
	for t in threads:
		t.start()
	time.sleep(0.5)
	peer = session.peer
	session.server.delete_peer(peer)
	time.sleep(0.3)
	# facefusion may still call these with stale ids from other threads
	stale = [ lib.rtcIsOpen(peer['video_sender']), lib.rtcSendMessage(peer['video_sender'], b'x', 1),
	          lib.rtcSetTrackRtpTimestamp(peer['video_sender'], 1), lib.rtcDeletePeerConnection(peer['peer_connection']) ]
	stop.set()
	for t in threads:
		t.join()
	session.peer = None
	session.browser.close()
	expect(not errors, f'exceptions: {errors[:3]}')
	return f'stale calls returned {stale}'


def scenario_destroy_receive_event_race(lib, rounds = 30):
	"""Swap frame callbacks (facefusion destroy/create_receive_event) while frames arrive."""
	session = Session(lib)
	try:
		expect(session.wait_open(), 'tracks did not open')
		stop = threading.Event()

		def pump():
			i = 0
			while not stop.is_set():
				session.browser.send(session.browser.video_send, frame_payload(i, 2000), i * 3000)
				i += 1
				time.sleep(0.001)

		t = threading.Thread(target = pump)
		t.start()
		track = session.peer['video_receiver']
		for _ in range(rounds):
			session.server.destroy_receive_event(track)
			gc.collect()
			session.events.append(session.server.create_receive_event(track, partial(session._on_frame, 'video')))
			time.sleep(0.01)
		stop.set()
		t.join()
		return f"{rounds} callback swaps, {len(session.received['video'])} frames, no crash"
	finally:
		session.close()


def scenario_delete_from_callback(lib):
	"""Delete the peer connection from inside its own frame callback (on the library thread)."""
	session = Session(lib)
	expect(session.wait_open(), 'tracks did not open')
	done = threading.Event()
	result = {}
	pc = session.peer['peer_connection']

	def on_frame(tr, data, size, info, ptr):
		if not done.is_set():
			result['delete'] = lib.rtcDeletePeerConnection(pc)
			done.set()

	callback = FRAME_CALLBACK(on_frame)
	lib.rtcSetFrameCallback(session.peer['video_receiver'], callback)
	session.browser.send(session.browser.video_send, frame_payload(1, 1000), 0)
	finished = done.wait(5)
	session.peer = None
	session.browser.close()
	expect(finished, 'deleting the peer connection from its frame callback deadlocked or never ran')
	return f"rtcDeletePeerConnection inside callback returned {result.get('delete')}"


def scenario_tracks_after_delete(lib):
	"""facefusion deletes only the peer connection, never its tracks: are the track ids still alive?"""
	session = Session(lib)
	expect(session.wait_open(), 'tracks did not open')
	stream(session, count = 10, audio = False)
	peer = session.peer
	tracks = [ peer[k] for k in ('video_receiver', 'video_sender', 'audio_receiver', 'audio_sender') if k in peer ]
	session.close()
	buffer = ctypes.create_string_buffer(64)
	alive = [ t for t in tracks if lib.rtcGetTrackMid(t, buffer, 64) > 0 ]
	deleted = [ lib.rtcDeleteTrack(t) for t in tracks ]
	expect(not alive, f'{len(alive)}/{len(tracks)} tracks of the deleted peer connection are still registered (rtcDeleteTrack -> {deleted})')
	return 'tracks released with the peer connection'


def scenario_churn(lib, cycles = 60, delete_tracks = False):
	"""Connect, stream a little, disconnect, many times: resources must return to baseline."""
	def one():
		session = Session(lib)
		try:
			if session.wait_open(5):
				stream(session, count = 5, interval = 0.002)
		finally:
			peer = session.peer
			session.close()
			if delete_tracks and peer:
				for key in ('video_receiver', 'video_sender', 'audio_receiver', 'audio_sender'):
					if key in peer:
						lib.rtcDeleteTrack(peer[key])
				for track in (session.browser.video_send, session.browser.video_recv, session.browser.audio_send, session.browser.audio_recv):
					if track:
						lib.rtcDeleteTrack(track)

	for _ in range(3):
		one()
	gc.collect()
	time.sleep(0.5)
	base = (rss_kib(), thread_count(), fd_count())
	for _ in range(cycles):
		one()
	gc.collect()
	time.sleep(1.0)
	after = (rss_kib(), thread_count(), fd_count())
	growth_kib = after[0] - base[0]
	expect(after[1] <= base[1] + 2, f'threads grew {base[1]} -> {after[1]}')
	expect(after[2] <= base[2] + 2, f'file descriptors grew {base[2]} -> {after[2]}')
	return f'{cycles} cycles: rss {base[0]} -> {after[0]} KiB ({growth_kib / cycles:.1f} KiB/cycle), threads {base[1]} -> {after[1]}, fds {base[2]} -> {after[2]}'


def install_interceptor(session, decide):
	"""Run a callback on every packet the facefusion peer receives; decide() returns 'pass', 'drop' or 'swap'."""
	state = { 'held': None, 'seen': 0 }
	lib = session.lib

	def intercept(pc, data, size, ptr):
		state['seen'] += 1
		if size < 12 or (ctypes.string_at(data, 2)[1] & 0x7F) in range(72, 77):
			return data  # RTCP passes untouched
		action = decide(state['seen'])
		if action == 'drop':
			return None
		if action == 'swap':
			current = ctypes.string_at(data, size)
			held, state['held'] = state['held'], current
			if held is None:
				return None
			message = lib.rtcCreateOpaqueMessage(held, len(held))
			return message
		return data

	callback = INTERCEPTOR_CALLBACK(intercept)
	session.keep_interceptor = callback
	lib.rtcSetMediaInterceptorCallback(session.peer['peer_connection'], callback)
	return state


def scenario_lossy_network(lib, codec, mode):
	"""Drop or reorder packets before facefusion's depacketizer: frames must arrive intact or not at all."""
	session = Session(lib, codec = codec)
	try:
		expect(session.wait_open(), 'tracks did not open')
		rng = random.Random(7)
		if mode == 'drop':
			install_interceptor(session, lambda n: 'drop' if rng.random() < 0.05 else 'pass')
		else:
			install_interceptor(session, lambda n: 'swap' if rng.random() < 0.05 else 'pass')
		sent = stream(session, count = 120, size = 6000, interval = 1 / 240, audio = False)
		wait_for(lambda: len(session.received['video']) >= 60, 3)
		time.sleep(0.5)
		sent_map = dict(sent)
		corrupted = sum(1 for data, _ in session.received['video'] if data not in sent_map)
		expect(corrupted == 0, f"{corrupted}/{len(session.received['video'])} delivered frames are corrupted (not equal to any sent frame)")
		return f"{len(session.received['video'])}/{len(sent)} frames delivered intact"
	finally:
		session.close()


def scenario_frame_sizes(lib, codec):
	"""Empty, tiny, MTU-boundary and very large frames."""
	session = Session(lib, codec = codec)
	try:
		expect(session.wait_open(), 'tracks did not open')
		sizes = [ 1, 2, 1199, 1200, 1201, 2400, 2401, 65535, 65536, 1_000_000, 4_000_000 ]
		results = []
		for n, size in enumerate(sizes):
			data = frame_payload(n, size, codec)
			before = len(session.received['video'])
			ret = session.browser.send(session.browser.video_send, data, n * 3000)
			ok = wait_for(lambda: len(session.received['video']) > before, 5 if size > 100000 else 2)
			got = session.received['video'][-1][0] if ok else None
			results.append(f"{size}:{'ok' if got == data else ('mismatch' if ok else 'lost')}(send={ret})")
		empty = session.browser.send(session.browser.video_send, b'', 999)
		results.append(f'0:send={empty}')
		return ' '.join(results)
	finally:
		session.close()


def scenario_timestamp_wrap(lib):
	session = Session(lib)
	try:
		expect(session.wait_open(), 'tracks did not open')
		sent = stream(session, count = 40, audio = False, base_timestamp = 0xFFFFFFFF - 20 * 3000)
		expect(wait_for(lambda: len(session.received['video']) >= 38, 5), f"got {len(session.received['video'])}/40")
		sent_map = dict(sent)
		bad = [ (t, sent_map.get(d)) for d, t in session.received['video'] if sent_map.get(d) != t ]
		expect(not bad, f'timestamps changed across the wrap: {bad[:3]}')
		return 'ok across 2^32 wrap'
	finally:
		session.close()


def scenario_remb_after_delete(lib):
	"""facefusion's REMB handler writes into a ctypes c_uint through the user pointer."""
	session = Session(lib)
	expect(session.wait_open(), 'tracks did not open')
	# the browser's receiving session learns facefusion's SSRC from the first packets
	for i in range(10):
		session.server.send(session.peer['video_sender'], frame_payload(i, 1000), i * 3000)
		time.sleep(0.01)
	wait_for(lambda: len(session.browser.frames['video']) > 0, 3)
	lib.rtcRequestBitrate(session.browser.video_recv, 1_500_000)
	got = wait_for(lambda: session.peer['sender_bitrate'].value != 0, 5)
	value = session.peer['sender_bitrate'].value
	sender_bitrate = session.peer['sender_bitrate']
	session.server.delete_peer(session.peer)
	session.peer = None
	sender_bitrate.value = 0
	for _ in range(5):
		lib.rtcRequestBitrate(session.browser.video_recv, 2_000_000)
		time.sleep(0.1)
	late = sender_bitrate.value
	session.browser.close()
	expect(got, 'REMB never reached facefusion handler')
	expect(late == 0, f'REMB handler still fired after rtcDeletePeerConnection (wrote {late})')
	return f'bitrate {value} kbit/s received, nothing after delete'


def scenario_parallel_peers(lib, count = 8):
	sessions = [ Session(lib) for _ in range(count) ]
	try:
		opened = sum(1 for s in sessions if s.wait_open(10))
		threads = [ threading.Thread(target = stream, args = (s,), kwargs = { 'count': 30, 'audio': True }) for s in sessions ]
		for t in threads:
			t.start()
		for t in threads:
			t.join()
		wait_for(lambda: all(len(s.received['video']) >= 28 for s in sessions), 5)
		counts = [ len(s.received['video']) for s in sessions ]
		expect(opened == count, f'only {opened}/{count} sessions opened')
		expect(min(counts) >= 28, f'frame counts {counts}')
		return f'{count} parallel sessions, frames {counts}'
	finally:
		for s in sessions:
			s.close()


def scenario_cleanup_with_live_peers(lib):
	"""rtcCleanup while sessions are alive, then the API is used again (facefusion restarts streams)."""
	sessions = [ Session(lib) for _ in range(2) ]
	for s in sessions:
		s.wait_open(5)
	cleaner = threading.Thread(target = lib.rtcCleanup, daemon = True)
	cleaner.start()
	cleaner.join(20)
	if cleaner.is_alive():
		global PROCESS_WEDGED
		PROCESS_WEDGED = True
		raise ScenarioFailure('rtcCleanup() with live peer connections never returned (deadlock); the process cannot continue')
	for s in sessions:
		s.peer = None
		s.browser.pc = 0
	session = Session(lib)
	try:
		expect(session.wait_open(), 'API unusable after rtcCleanup')
		stream(session, count = 10, audio = False)
		expect(wait_for(lambda: len(session.received['video']) >= 8, 3), 'no frames after rtcCleanup')
		return 'ok'
	finally:
		session.close()


SCENARIOS = {
	'happy_vp8': lambda lib: scenario_happy_path(lib, 'vp8'),
	'happy_vp9': lambda lib: scenario_happy_path(lib, 'vp9'),
	'happy_av1': lambda lib: scenario_happy_path(lib, 'av1'),
	'answer_buffer': scenario_answer_buffer,
	'no_audio': scenario_no_audio,
	'mid_mismatch': scenario_mid_mismatch,
	'garbage_offers': scenario_garbage_offers,
	'teardown_mid_stream': scenario_teardown_mid_stream,
	'receive_event_race': scenario_destroy_receive_event_race,
	'delete_from_callback': scenario_delete_from_callback,
	'frame_sizes_vp8': lambda lib: scenario_frame_sizes(lib, 'vp8'),
	'frame_sizes_av1': lambda lib: scenario_frame_sizes(lib, 'av1'),
	'timestamp_wrap': scenario_timestamp_wrap,
	'loss_vp8': lambda lib: scenario_lossy_network(lib, 'vp8', 'drop'),
	'loss_vp9': lambda lib: scenario_lossy_network(lib, 'vp9', 'drop'),
	'loss_av1': lambda lib: scenario_lossy_network(lib, 'av1', 'drop'),
	'reorder_vp8': lambda lib: scenario_lossy_network(lib, 'vp8', 'swap'),
	'reorder_vp9': lambda lib: scenario_lossy_network(lib, 'vp9', 'swap'),
	'reorder_av1': lambda lib: scenario_lossy_network(lib, 'av1', 'swap'),
	'remb_after_delete': scenario_remb_after_delete,
	'parallel_peers': scenario_parallel_peers,
	'tracks_after_delete': scenario_tracks_after_delete,
	'churn': scenario_churn,
	'churn_delete_tracks': lambda lib: scenario_churn(lib, delete_tracks = True),
	'churn_long': lambda lib: scenario_churn(lib, cycles = 300),
	'churn_long_delete_tracks': lambda lib: scenario_churn(lib, cycles = 300, delete_tracks = True),
	'cleanup_with_live_peers': scenario_cleanup_with_live_peers,
}


def main(argv):
	if not argv:
		print(__doc__)
		return 2
	lib = init_ctypes(ctypes.CDLL(argv[0]))
	init_browser_ctypes(lib)
	names = argv[1:] or list(SCENARIOS)
	failed = 0
	for name in names:
		start = time.monotonic()
		try:
			detail = SCENARIOS[name](lib)
			status = 'PASS'
		except ScenarioFailure as e:
			detail, status = str(e), 'FAIL'
		except Exception:
			detail, status = traceback.format_exc(limit = 3), 'ERROR'
		failed += status != 'PASS'
		print(f'[{status:5}] {name} ({time.monotonic() - start:.1f} s): {detail}', flush = True)
		if PROCESS_WEDGED:
			print('library is deadlocked, stopping', flush = True)
			os._exit(1)
	print(f'rss {rss_kib()} KiB, threads {thread_count()}, fds {fd_count()}')
	return 1 if failed else 0


if __name__ == '__main__':
	sys.exit(main(sys.argv[1:]))
