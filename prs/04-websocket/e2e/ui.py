import json
import os
import subprocess
import sys
import threading
import time

import cv2
import numpy
from PySide6.QtCore import QPointF, QRectF, Qt, QTimer
from PySide6.QtGui import QColor, QFont, QImage, QPainter, QPen
from PySide6.QtWidgets import QApplication, QHBoxLayout, QWidget

# ui.py record_path left_name=so_path right_name=so_path
# Runs the live scenario on both builds at the same time, each in its own process: a client pings
# through a WebSocketServer while three attacks run in turn. Shows the ping rate, CPU and memory
# live, records the window to MP4 and saves the ticks next to it as ticks.json.

HERE = os.path.dirname(os.path.abspath(__file__))
record_path = sys.argv[1]
builds = [ argument.split('=', 1) for argument in sys.argv[2:4] ]
PHASES = [ ('handshake_flood', 'Endless HTTP headers (8 MiB)'), ('frame_length', 'Frame with an invalid 64-bit length'), ('fd_exhaustion', 'Out of file descriptors for 2 s') ]
GREEN, RED, GREY, BLUE = QColor('#2e7d32'), QColor('#b00020'), QColor('#777777'), QColor('#2a6f97')
DEADLINE = 150


class Panel(QWidget):

	def __init__(self, name : str, so_path : str) -> None:
		super().__init__()
		self.name = name
		self.ticks = []
		self.final = {}
		self.done = False
		self.setMinimumSize(620, 600)
		command = [ sys.executable, os.path.join(HERE, 'scenario.py'), so_path, 'live', 'stream' ]
		self.process = subprocess.Popen(command, stdout = subprocess.PIPE, stderr = subprocess.DEVNULL, text = True)
		self.started = time.monotonic()
		threading.Thread(target = self.read, daemon = True).start()

	def read(self) -> None:
		for line in self.process.stdout:
			if line.startswith('{'):
				message = json.loads(line)
				if message.get('type') == 'tick':
					self.ticks.append(message)
				if message.get('type') == 'result':
					self.final = { key: value for key, value in message.items() if key in dict(PHASES) }
					self.done = True
		self.done = True

	def outcome(self, phase : str, result : dict):
		if phase in ('handshake_flood', 'frame_length'):
			if result.get('closed'):
				return 'connection closed after %.1f s, %.2f s CPU' % (result['seconds'], result['cpu_seconds']), GREEN
			return 'STILL OPEN after %.0f s, %.1f s CPU, server took %.1f MiB' % (result['seconds'], result['cpu_seconds'], result['sent_mib']), RED
		if result.get('accepted_after') == result.get('of'):
			return 'accepts again: %d of %d clients, %d%% CPU meanwhile' % (result['accepted_after'], result['of'], result['cpu_percent_during']), GREEN
		return 'SERVER DEAD: %d of %d clients accepted' % (result['accepted_after'], result['of']), RED

	def paintEvent(self, event) -> None:
		painter = QPainter(self)
		painter.setRenderHint(QPainter.Antialiasing)
		painter.fillRect(self.rect(), QColor('#ffffff'))
		width = self.width()
		painter.setPen(QColor('#111111'))
		painter.setFont(QFont('Sans', 16, QFont.Bold))
		painter.drawText(QRectF(16, 10, width - 32, 30), Qt.AlignLeft, self.name)
		last = dict(self.ticks[-1]) if self.ticks else { 'phase': 'starting', 'results': {}, 'cpu_percent': 0, 't': 0 }
		last['results'] = { **last['results'], **self.final }
		y = 52
		for phase, title in PHASES:
			painter.setPen(QColor('#333333'))
			painter.setFont(QFont('Sans', 12, QFont.Bold))
			painter.drawText(QRectF(16, y, width - 32, 22), Qt.AlignLeft, title)
			if phase in last['results']:
				text, color = self.outcome(phase, last['results'][phase])
			elif last['phase'] == phase:
				text, color = 'running %.0f s' % (last['t'] - self.phase_started(phase)), BLUE
			else:
				text, color = 'waiting', GREY
			painter.setPen(color)
			painter.setFont(QFont('Sans', 12, QFont.Bold))
			painter.drawText(QRectF(32, y + 24, width - 48, 22), Qt.AlignLeft, text)
			y += 62
		painter.setPen(QColor('#555555'))
		painter.setFont(QFont('Sans', 11))
		painter.drawText(QRectF(16, y, width - 32, 20), Qt.AlignLeft, 'CPU of the process: %d%%' % last['cpu_percent'])
		self.draw_chart(painter, QRectF(60, y + 50, width - 90, 170), 'pings answered per second (normal client, 10 expected)', lambda a, b: (b['pongs'] - a['pongs']) / max(0.01, b['t'] - a['t']), 12)

	def phase_started(self, phase : str) -> float:
		for tick in self.ticks:
			if tick['phase'] == phase:
				return tick['t']
		return 0

	def draw_chart(self, painter : QPainter, area : QRectF, title : str, value, maximum : float) -> None:
		seconds = 60.0
		painter.setPen(QPen(QColor('#cccccc'), 1))
		painter.drawRect(area)
		painter.setFont(QFont('Sans', 10))
		painter.setPen(QColor('#555555'))
		painter.drawText(QRectF(area.left(), area.top() - 18, area.width(), 16), Qt.AlignLeft, title)
		painter.drawText(QRectF(area.left() - 46, area.top() - 6, 42, 14), Qt.AlignRight, '%d' % maximum)
		painter.drawText(QRectF(area.left() - 46, area.bottom() - 8, 42, 14), Qt.AlignRight, '0')
		painter.drawText(QRectF(area.left(), area.bottom() + 4, area.width(), 14), Qt.AlignRight, '%d s' % seconds)
		phase, began = None, 0
		for tick in self.ticks:
			if tick['phase'] != phase:
				if phase not in (None, 'normal'):
					self.shade(painter, area, began, tick['t'], seconds)
				phase, began = tick['phase'], tick['t']
		if phase not in (None, 'normal') and self.ticks:
			self.shade(painter, area, began, self.ticks[-1]['t'], seconds)
		painter.setPen(QPen(BLUE, 2.5))
		previous = None
		for a, b in zip(self.ticks, self.ticks[1:]):
			point = QPointF(area.left() + area.width() * min(b['t'], seconds) / seconds, area.bottom() - area.height() * min(value(a, b), maximum) / maximum)
			if previous:
				painter.drawLine(previous, point)
			previous = point

	def shade(self, painter : QPainter, area : QRectF, began : float, ended : float, seconds : float) -> None:
		left = area.left() + area.width() * min(began, seconds) / seconds
		right = area.left() + area.width() * min(ended, seconds) / seconds
		painter.fillRect(QRectF(left, area.top(), max(1, right - left), area.height()), QColor(0, 0, 0, 25))


class Window(QWidget):

	def __init__(self) -> None:
		super().__init__()
		self.setWindowTitle('libdatachannel WebSocketServer under attack')
		layout = QHBoxLayout(self)
		self.panels = [ Panel(name, so_path) for name, so_path in builds ]
		for panel in self.panels:
			layout.addWidget(panel)
		self.resize(1280, 640)
		self.writer = None
		self.after = 0
		self.started = time.monotonic()
		self.timer = QTimer(self)
		self.timer.timeout.connect(self.tick)
		self.timer.start(100)

	def tick(self) -> None:
		for panel in self.panels:
			panel.update()
		image = self.grab().toImage().convertToFormat(QImage.Format.Format_RGB32)
		width, height = image.width(), image.height()
		frame = numpy.frombuffer(image.constBits(), numpy.uint8).reshape(height, image.bytesPerLine() // 4, 4)[:, :width, :3]
		if self.writer is None:
			self.writer = cv2.VideoWriter(record_path, cv2.VideoWriter_fourcc(*'mp4v'), 10, (width, height))
		self.writer.write(numpy.ascontiguousarray(frame))
		if all(panel.done for panel in self.panels) or time.monotonic() - self.started > DEADLINE:
			self.after += 1
			if self.after > 25: # keep the outcome on screen for 2.5 s
				self.writer.release()
				self.grab().save(os.path.splitext(record_path)[0] + '.png')
				with open(os.path.join(os.path.dirname(record_path), 'ticks.json'), 'w') as file:
					json.dump({ panel.name: panel.ticks for panel in self.panels }, file)
				for panel in self.panels:
					panel.process.kill()
				QApplication.quit()


application = QApplication(sys.argv)
window = Window()
window.show()
application.exec()
