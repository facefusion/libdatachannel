import json
import os
import subprocess
import sys
import threading

import cv2
import numpy
from PySide6.QtCore import QRectF, Qt, QTimer
from PySide6.QtGui import QColor, QFont, QImage, QPainter, QPen
from PySide6.QtWidgets import QApplication, QHBoxLayout, QWidget

# ui.py scenario record_path left_name=so_path right_name=so_path
# Runs the scenario on both builds at the same time and draws, per build, the live messages per
# second on the other channels and the fill level of the unread queue. Records the window to MP4.

HERE = os.path.dirname(os.path.abspath(__file__))
scenario, record_path = sys.argv[1], sys.argv[2]
builds = [ argument.split('=', 1) for argument in sys.argv[3:5] ]
TITLES = { 'dc_close_full': 'DataChannel: unread channel flooded, then closed', 'ws_close_full': 'WebSocket: unread socket flooded, then closed' }
PHASE_COLORS = { 'live': QColor('#2a6f97'), 'flooding': QColor('#c9a227'), 'closed': QColor('#6a4c93'), 'teardown': QColor('#777777') }


class Panel(QWidget):

	def __init__(self, name : str, so_path : str) -> None:
		super().__init__()
		self.name = name
		self.ticks = []
		self.result = None
		self.setMinimumSize(620, 520)
		command = [ sys.executable, os.path.join(HERE, 'receiver.py'), so_path, scenario, 'stream' ]
		self.process = subprocess.Popen(command, stdout = subprocess.PIPE, text = True)
		threading.Thread(target = self.read, daemon = True).start()

	def read(self) -> None:
		for line in self.process.stdout:
			if line.startswith('{'):
				message = json.loads(line)
				if message.get('type') == 'tick':
					self.ticks.append(message)
				if message.get('type') == 'result':
					self.result = message

	def status(self) -> (str, QColor):
		if self.result:
			if self.result.get('error'):
				return 'error: ' + self.result['error'], QColor('#b00020')
			if self.result.get('recovered'):
				return 'recovered %.0f ms after close' % self.result['recovery_ms'], QColor('#2e7d32')
			return 'STALLED: no live message after close', QColor('#b00020')
		if not self.ticks:
			return 'connecting', QColor('#777777')
		tick = self.ticks[-1]
		if tick['phase'] == 'closed' and tick['rate'] == 0:
			return 'closed, live traffic stalled', QColor('#b00020')
		if tick['phase'] == 'flooding' and tick['rate'] == 0:
			return 'queue full, live traffic waits (expected)', QColor('#c9a227')
		return tick['phase'], QColor('#2a6f97')

	def paintEvent(self, event) -> None:
		painter = QPainter(self)
		painter.setRenderHint(QPainter.Antialiasing)
		painter.fillRect(self.rect(), QColor('#ffffff'))
		width, height = self.width(), self.height()
		painter.setPen(QColor('#111111'))
		painter.setFont(QFont('Sans', 16, QFont.Bold))
		painter.drawText(QRectF(16, 10, width - 32, 30), Qt.AlignLeft, self.name)
		text, color = self.status()
		painter.setFont(QFont('Sans', 13, QFont.Bold))
		painter.setPen(color)
		painter.drawText(QRectF(16, 42, width - 32, 26), Qt.AlignLeft, text)
		self.draw_chart(painter, QRectF(56, 90, width - 80, (height - 150) * 0.62), 'rate', 'live messages / s (other channels)', 250)
		self.draw_chart(painter, QRectF(56, 90 + (height - 150) * 0.62 + 40, width - 80, (height - 150) * 0.38 - 10), 'queued', 'bytes in the unread queue', 1100)

	def draw_chart(self, painter : QPainter, area : QRectF, field : str, label : str, maximum : float) -> None:
		seconds = 14.0
		painter.setPen(QPen(QColor('#cccccc'), 1))
		painter.drawRect(area)
		painter.setFont(QFont('Sans', 10))
		painter.setPen(QColor('#555555'))
		painter.drawText(QRectF(area.left(), area.top() - 20, area.width(), 18), Qt.AlignLeft, label)
		painter.drawText(QRectF(area.left() - 50, area.top() - 6, 46, 14), Qt.AlignRight, str(int(maximum)))
		painter.drawText(QRectF(area.left() - 50, area.bottom() - 8, 46, 14), Qt.AlignRight, '0')
		for second in range(0, int(seconds) + 1, 2):
			x = area.left() + area.width() * second / seconds
			painter.drawText(QRectF(x - 20, area.bottom() + 2, 40, 14), Qt.AlignCenter, '%ds' % second)
		previous = None
		for tick in self.ticks:
			x = area.left() + area.width() * min(tick['t'], seconds) / seconds
			y = area.bottom() - area.height() * min(tick[field], maximum) / maximum
			if previous:
				painter.setPen(QPen(PHASE_COLORS.get(tick['phase'], QColor('#333333')), 2.5))
				painter.drawLine(previous[0], previous[1], x, y)
			previous = (x, y)


class Window(QWidget):

	def __init__(self) -> None:
		super().__init__()
		self.setWindowTitle('libdatachannel receive queue: ' + TITLES[scenario])
		layout = QHBoxLayout(self)
		self.panels = [ Panel(name, so_path) for name, so_path in builds ]
		for panel in self.panels:
			layout.addWidget(panel)
		self.resize(1280, 600)
		self.writer = None
		self.frames = 0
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
		self.frames += 1
		if all(panel.result for panel in self.panels) or self.frames > 400:
			self.frames_after = getattr(self, 'frames_after', 0) + 1
			if self.frames_after > 20: # keep the outcome on screen for 2 s
				self.writer.release()
				self.grab().save(os.path.splitext(record_path)[0] + '.png')
				QApplication.quit()


application = QApplication(sys.argv)
window = Window()
window.show()
application.exec()
for panel in window.panels:
	panel.process.kill()
