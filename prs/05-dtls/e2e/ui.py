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
# Runs the live scenario on both builds at the same time, each in its own process: five DTLS
# handshakes through a relay that drops every other DTLS packet, one after the other. Shows each
# handshake, the retransmission timer re-arms and the process CPU live, records the window to MP4 and saves the
# ticks next to it as <name>-ticks.json.

HERE = os.path.dirname(os.path.abspath(__file__))
record_path = sys.argv[1]
builds = [ argument.split('=', 1) for argument in sys.argv[2:4] ]
GREEN, RED, GREY, BLUE = QColor('#2e7d32'), QColor('#b00020'), QColor('#777777'), QColor('#2a6f97')
DEADLINE = 150
HANDSHAKES = 5


class Panel(QWidget):

	def __init__(self, name : str, so_path : str) -> None:
		super().__init__()
		self.name = name
		self.ticks = []
		self.final = None
		self.done = False
		self.setMinimumSize(620, 760)
		command = [ sys.executable, os.path.join(HERE, 'scenario.py'), so_path, 'live', 'stream' ]
		self.process = subprocess.Popen(command, stdout = subprocess.PIPE, stderr = subprocess.DEVNULL, text = True)
		threading.Thread(target = self.read, daemon = True).start()

	def read(self) -> None:
		for line in self.process.stdout:
			if line.startswith('{'):
				message = json.loads(line)
				if message.get('type') == 'tick':
					self.ticks.append(message)
				if message.get('type') == 'result':
					self.final = message.get('handshakes')
					self.done = True
		self.done = True

	def paintEvent(self, event) -> None:
		painter = QPainter(self)
		painter.setRenderHint(QPainter.Antialiasing)
		painter.fillRect(self.rect(), QColor('#ffffff'))
		width = self.width()
		painter.setPen(QColor('#111111'))
		painter.setFont(QFont('Sans', 16, QFont.Bold))
		painter.drawText(QRectF(16, 10, width - 32, 30), Qt.AlignLeft, self.name)
		handshakes = self.final if self.final is not None else (self.ticks[-1]['handshakes'] if self.ticks else [])
		painter.setFont(QFont('Sans', 11, QFont.Bold))
		painter.setPen(QColor('#333333'))
		painter.drawText(QRectF(16, 48, width - 32, 22), Qt.AlignLeft, 'DTLS handshakes, every other DTLS packet dropped (4 per direction)')
		y = 76
		previous_arms = 0
		for index in range(HANDSHAKES):
			if index < len(handshakes):
				result = handshakes[index]
				if result['opened']:
					text, color = 'handshake %d: opened after %.2f s, timer armed %d times' % (index + 1, result['seconds'], result['timer_armed']), GREEN
				else:
					text, color = 'handshake %d: FAILED after %.1f s' % (index + 1, result['seconds']), RED
			elif index == len(handshakes):
				text, color = 'handshake %d: running' % (index + 1), BLUE
			else:
				text, color = 'handshake %d: waiting' % (index + 1), GREY
			painter.setPen(color)
			painter.setFont(QFont('Sans', 12, QFont.Bold))
			painter.drawText(QRectF(32, y, width - 48, 22), Qt.AlignLeft, text)
			y += 30
		last = self.ticks[-1] if self.ticks else { 'timer_armed': 0, 'cpu_percent': 0 }
		painter.setPen(QColor('#555555'))
		painter.setFont(QFont('Sans', 11))
		painter.drawText(QRectF(16, y + 8, width - 32, 20), Qt.AlignLeft, 'timer re-arms so far: %d   CPU of the process: %d%%' % (last['timer_armed'], last['cpu_percent']))
		self.draw_chart(painter, QRectF(60, y + 64, width - 90, 150), 'timer_armed', 100.0, 'retransmission timer re-arms, cumulative')
		self.draw_chart(painter, QRectF(60, y + 264, width - 90, 150), 'cpu_percent', 200.0, 'CPU of the process, % of one core')

	def draw_chart(self, painter : QPainter, area : QRectF, field : str, maximum : float, title : str) -> None:
		seconds = 30.0
		painter.setPen(QPen(QColor('#cccccc'), 1))
		painter.drawRect(area)
		painter.setFont(QFont('Sans', 10))
		painter.setPen(QColor('#555555'))
		painter.drawText(QRectF(area.left(), area.top() - 18, area.width(), 16), Qt.AlignLeft, title)
		painter.drawText(QRectF(area.left() - 46, area.top() - 6, 42, 14), Qt.AlignRight, '%d' % maximum)
		painter.drawText(QRectF(area.left() - 46, area.bottom() - 8, 42, 14), Qt.AlignRight, '0')
		painter.drawText(QRectF(area.left(), area.bottom() + 4, area.width(), 14), Qt.AlignRight, '%d s' % seconds)
		painter.setPen(QPen(BLUE, 2.5))
		previous = None
		for tick in self.ticks:
			point = QPointF(area.left() + area.width() * min(tick['t'], seconds) / seconds, area.bottom() - area.height() * min(tick[field], maximum) / maximum)
			if previous:
				painter.drawLine(previous, point)
			previous = point


class Window(QWidget):

	def __init__(self) -> None:
		super().__init__()
		self.setWindowTitle('libdatachannel DTLS handshakes under packet loss')
		layout = QHBoxLayout(self)
		self.panels = [ Panel(name, so_path) for name, so_path in builds ]
		for panel in self.panels:
			layout.addWidget(panel)
		self.resize(1280, 800)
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
				with open(os.path.splitext(record_path)[0] + '-ticks.json', 'w') as file:
					json.dump({ panel.name: panel.ticks for panel in self.panels }, file)
				for panel in self.panels:
					panel.process.kill()
				QApplication.quit()


application = QApplication(sys.argv)
window = Window()
window.show()
application.exec()
