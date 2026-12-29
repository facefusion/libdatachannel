import ctypes
import os
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import rtc

# sender.py so_path control_port
# The load generator. It connects to the receiver's control port, answers its offer and then
# sends what the receiver asks for: live pings on some channels or sockets, floods on others.

so_path, control_port = sys.argv[1], int(sys.argv[2])
library = rtc.load(so_path)
line = rtc.Line(socket.create_connection(('127.0.0.1', control_port)))
peer = None
channels = {}
sockets = {}
gathered = threading.Event()
gathering_callback = rtc.gathering_callback(gathered)
live_stop = threading.Event()


def ping_payload(sequence : int, size : int) -> bytes:
	payload = struct.pack('<qI', time.time_ns(), sequence)
	return payload + b'p' * max(0, size - len(payload))


def live(targets : list, interval : float, size : int) -> None:
	sequence = 0
	next_time = time.monotonic()
	while not live_stop.is_set():
		for target in targets:
			if library.rtcIsOpen(target):
				payload = ping_payload(sequence, size)
				library.rtcSendMessage(target, payload, len(payload))
		sequence += 1
		next_time += interval
		time.sleep(max(0.0, next_time - time.monotonic()))


def flood(target : int, count : int, size : int) -> None:
	payload = b'x' * size
	for _ in range(count):
		library.rtcSendMessage(target, payload, len(payload))


def bulk(target : int, count : int, size : int, max_buffered : int) -> None:
	# Throughput load: keeps at most max_buffered bytes in flight
	for sequence in range(count):
		while library.rtcGetBufferedAmount(target) > max_buffered:
			time.sleep(0.0005)
		payload = ping_payload(sequence, size)
		library.rtcSendMessage(target, payload, len(payload))
	line.send(event = 'bulk_done')


while True:
	message = line.receive()
	command = message.get('cmd')
	if not command or command == 'quit':
		break
	if command == 'offer':
		peer = rtc.create_peer(library)
		library.rtcSetGatheringStateChangeCallback(peer, gathering_callback)
		for label, stream in message['channels']:
			channels[stream] = rtc.negotiated_channel(library, peer, label, stream)
		library.rtcSetRemoteDescription(peer, message['sdp'].encode(), b'offer')
		line.send(event = 'answer', sdp = rtc.local_description(library, peer, 'answer', gathered))
	if command == 'channel':
		channels[message['stream']] = rtc.negotiated_channel(library, peer, message['label'], message['stream'])
		rtc.wait_until(lambda: library.rtcIsOpen(channels[message['stream']]), 5)
		line.send(event = 'channel_open', stream = message['stream'])
	if command == 'ws_connect':
		sockets[message['name']] = library.rtcCreateWebSocket(message['url'].encode())
		opened = rtc.wait_until(lambda: library.rtcIsOpen(sockets[message['name']]), 5)
		line.send(event = 'ws_open', name = message['name'], open = opened)
	if command == 'live':
		targets = [ channels[stream] for stream in message.get('streams', []) ] + [ sockets[name] for name in message.get('sockets', []) ]
		live_stop.clear()
		threading.Thread(target = live, args = (targets, message['interval'], message.get('size', 64)), daemon = True).start()
	if command == 'live_stop':
		live_stop.set()
	if command == 'flood':
		target = channels[message['stream']] if 'stream' in message else sockets[message['socket']]
		threading.Thread(target = flood, args = (target, message['count'], message.get('size', 1)), daemon = True).start()
	if command == 'bulk':
		target = channels[message['stream']] if 'stream' in message else sockets[message['socket']]
		threading.Thread(target = bulk, args = (target, message['count'], message['size'], message.get('max_buffered', 1 << 20)), daemon = True).start()

live_stop.set()
os._exit(0) # skip library teardown at exit, it is not what this harness measures
