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
# Runs the sdes_repeated scenario on both builds at the same time, each in its own process: RTP
# every 10 ms, and from 1 s on an SDES packet of 497 chunks every second. Shows RTP sent and
# received live, records the window to MP4 and saves the ticks next to it as <name>-ticks.json.

HERE = os.path.dirname(os.path.abspath(__file__))
record_path = sys.argv[1]
builds = [ argument.split('=', 1) for argument in sys.argv[2:4] ]
GREEN, RED, GREY, BLUE = QColor('#2e7d32'), QColor('#b00020'), QColor('#777777'), QColor('#2a6f97')
DEADLINE = 40


class Panel(QWidget):

	def __init__(self, name : str, so_path : str) -> None:
		super().__init__()
		self.name = name
		self.ticks = []
		self.final = None
		self.done = False
		self.setMinimumSize(620, 560)
		command = [ sys.executable, os.path.join(HERE, 'scenario.py'), so_path, 'sdes_repeated', 'stream' ]
		self.process = subprocess.Popen(command, stdout = subprocess.PIPE, stderr = subprocess.DEVNULL, text = True)
		threading.Thread(target = self.read, daemon = True).start()

	def read(self) -> None:
		for line in self.process.stdout:
			if line.startswith('{'):
				message = json.loads(line)
				if message.get('type') == 'tick':
					self.ticks.append(message)
				if message.get('type') == 'result':
					self.final = message
		self.done = True

	def paintEvent(self, event) -> None:
		painter = QPainter(self)
		painter.setRenderHint(QPainter.Antialiasing)
		painter.fillRect(self.rect(), QColor('#ffffff'))
		width = self.width()
		painter.setPen(QColor('#111111'))
		painter.setFont(QFont('Sans', 16, QFont.Bold))
		painter.drawText(QRectF(16, 10, width - 32, 30), Qt.AlignLeft, self.name)
		painter.setFont(QFont('Sans', 11, QFont.Bold))
		painter.setPen(QColor('#333333'))
		painter.drawText(QRectF(16, 48, width - 32, 22), Qt.AlignLeft, 'RTP every 10 ms; from 1 s, a 4 KB SDES packet of 497 chunks every second')
		last = self.ticks[-1] if self.ticks else { 'sent': 0, 'received': 0, 'attacks': 0, 'longest_gap': 0 }
		sent, received = last['sent'], last['received']
		if self.final is not None:
			sent, received = self.final.get('sent', sent), self.final.get('received', received)
		share = 100 * received / sent if sent else 100
		painter.setFont(QFont('Sans', 22, QFont.Bold))
		painter.setPen(GREEN if share > 90 else RED)
		painter.drawText(QRectF(16, 84, width - 32, 40), Qt.AlignLeft, 'RTP received: %d of %d (%d%%)' % (received, sent, share))
		painter.setFont(QFont('Sans', 12))
		painter.setPen(QColor('#555555'))
		painter.drawText(QRectF(16, 134, width - 32, 22), Qt.AlignLeft, 'SDES packets sent: %d   longest time without RTP: %.1f s' % (last['attacks'], last['longest_gap']))
		if self.done and self.final is not None:
			painter.setFont(QFont('Sans', 12, QFont.Bold))
			painter.setPen(GREEN if share > 90 else RED)
			text = 'done: media kept flowing' if share > 90 else 'done: the receive thread was stuck parsing RTCP'
			painter.drawText(QRectF(16, 162, width - 32, 22), Qt.AlignLeft, text)
		self.draw_chart(painter, QRectF(60, 230, width - 90, 260))

	def draw_chart(self, painter : QPainter, area : QRectF) -> None:
		seconds, maximum = 11.0, 1100.0
		painter.setPen(QPen(QColor('#cccccc'), 1))
		painter.drawRect(area)
		for second in range(1, 10):
			x = area.left() + area.width() * second / seconds
			painter.setPen(QPen(QColor('#dddddd'), 1, Qt.DotLine))
			painter.drawLine(QPointF(x, area.top()), QPointF(x, area.bottom()))
		painter.setFont(QFont('Sans', 10))
		painter.setPen(QColor('#555555'))
		painter.drawText(QRectF(area.left(), area.top() - 18, area.width(), 16), Qt.AlignLeft, 'RTP packets, cumulative: sent (grey), received (blue); dotted: SDES packet')
		painter.drawText(QRectF(area.left() - 46, area.top() - 6, 42, 14), Qt.AlignRight, '%d' % maximum)
		painter.drawText(QRectF(area.left() - 46, area.bottom() - 8, 42, 14), Qt.AlignRight, '0')
		painter.drawText(QRectF(area.left(), area.bottom() + 4, area.width(), 14), Qt.AlignRight, '%d s' % seconds)
		for field, pen in (('sent', QPen(GREY, 1.5, Qt.DashLine)), ('received', QPen(BLUE, 2.5))):
			painter.setPen(pen)
			previous = None
			for tick in self.ticks:
				point = QPointF(area.left() + area.width() * min(tick['t'], seconds) / seconds, area.bottom() - area.height() * min(tick[field], maximum) / maximum)
				if previous:
					painter.drawLine(previous, point)
				previous = point


class Window(QWidget):

	def __init__(self) -> None:
		super().__init__()
		self.setWindowTitle('libdatachannel RTCP SDES parsing')
		layout = QHBoxLayout(self)
		self.panels = [ Panel(name, so_path) for name, so_path in builds ]
		for panel in self.panels:
			layout.addWidget(panel)
		self.resize(1280, 600)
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
