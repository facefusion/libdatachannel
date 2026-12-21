import json
import os
import signal
import subprocess
import sys
import threading
import time

import cv2
import numpy
from PySide6.QtCore import QRectF, Qt, QTimer
from PySide6.QtGui import QColor, QFont, QImage, QPainter, QPen
from PySide6.QtWidgets import QApplication, QHBoxLayout, QWidget

# ui.py record_path left_name=so_path right_name=so_path
# Runs the three C API scenarios one after the other on both builds at the same time, each in its
# own process, and shows the outcome of each live. Records the window to MP4.

HERE = os.path.dirname(os.path.abspath(__file__))
record_path = sys.argv[1]
builds = [ argument.split('=', 1) for argument in sys.argv[2:4] ]
STEPS = [ ('interceptor_2', 'Media interceptor, 2 tracks: forward, drop, replace', 30), ('cleanup', 'rtcCleanup() with live callbacks', 25), ('exit', 'Process exit with live objects', 30) ]
GREEN, RED, GREY, BLUE = QColor('#2e7d32'), QColor('#b00020'), QColor('#777777'), QColor('#2a6f97')


class Panel(QWidget):

	def __init__(self, name : str, so_path : str) -> None:
		super().__init__()
		self.name = name
		self.so_path = so_path
		self.ticks = []
		self.outcomes = {}
		self.current = None
		self.step_started = None
		self.setMinimumSize(620, 560)
		threading.Thread(target = self.run, daemon = True).start()

	def run(self) -> None:
		for scenario, _, deadline in STEPS:
			self.current = scenario
			self.step_started = time.monotonic()
			command = [ sys.executable, os.path.join(HERE, 'scenario.py'), self.so_path, scenario, 'stream' ]
			process = subprocess.Popen(command, stdout = subprocess.PIPE, stderr = subprocess.DEVNULL, text = True)
			result = {}
			reader = threading.Thread(target = self.read, args = (process, result), daemon = True)
			reader.start()
			try:
				status = process.wait(deadline)
			except subprocess.TimeoutExpired:
				process.kill()
				status = None
			reader.join(1)
			self.outcomes[scenario] = self.describe(scenario, status, result, time.monotonic() - self.step_started)
		self.current = 'done'

	def read(self, process, result : dict) -> None:
		for line in process.stdout:
			if line.startswith('{'):
				message = json.loads(line)
				if message.get('type') == 'tick':
					self.ticks.append(message)
				if message.get('type') == 'result':
					result.update(message)

	def describe(self, scenario : str, status, result : dict, seconds : float):
		if status is not None and status < 0:
			return 'CRASHED: %s' % signal.Signals(-status).name, RED
		if scenario == 'interceptor_2':
			if result.get('expected') and result.get('correct') == result['expected'] and result.get('wrong') == 0:
				return 'every packet as the callback returned it (%d)' % result['correct'], GREEN
			return 'wrong: %s correct, %s wrong' % (result.get('correct'), result.get('wrong')), RED
		if scenario == 'cleanup':
			if result.get('returned') and result.get('state_closed_with_pointer'):
				return 'returned in %.2f s, callbacks got their user pointer' % result['seconds'], GREEN
			if result.get('returned'):
				return 'returned, but callbacks lost their user pointer', RED
			return 'DEADLOCKED: no return after %.0f s' % result.get('seconds', seconds), RED
		if scenario == 'exit':
			if status == 0:
				return 'clean exit', GREEN
			return 'exit status %s' % status, RED
		return str(result), GREY

	def paintEvent(self, event) -> None:
		painter = QPainter(self)
		painter.setRenderHint(QPainter.Antialiasing)
		painter.fillRect(self.rect(), QColor('#ffffff'))
		width = self.width()
		painter.setPen(QColor('#111111'))
		painter.setFont(QFont('Sans', 16, QFont.Bold))
		painter.drawText(QRectF(16, 10, width - 32, 30), Qt.AlignLeft, self.name)
		y = 56
		for scenario, title, deadline in STEPS:
			painter.setPen(QColor('#333333'))
			painter.setFont(QFont('Sans', 12, QFont.Bold))
			painter.drawText(QRectF(16, y, width - 32, 22), Qt.AlignLeft, title)
			if scenario in self.outcomes:
				text, color = self.outcomes[scenario]
			elif scenario == self.current:
				text, color = 'running %.1f s' % (time.monotonic() - self.step_started), BLUE
			else:
				text, color = 'waiting', GREY
			painter.setPen(color)
			painter.setFont(QFont('Sans', 13, QFont.Bold))
			painter.drawText(QRectF(32, y + 26, width - 48, 24), Qt.AlignLeft, text)
			if scenario == 'interceptor_2':
				self.draw_chart(painter, QRectF(60, y + 64, width - 90, 150))
				y += 240
			else:
				y += 80

	def draw_chart(self, painter : QPainter, area : QRectF) -> None:
		maximum, seconds = 320.0, 8.0
		painter.setPen(QPen(QColor('#cccccc'), 1))
		painter.drawRect(area)
		painter.setFont(QFont('Sans', 10))
		painter.setPen(QColor('#555555'))
		painter.drawText(QRectF(area.left(), area.top() - 18, area.width(), 16), Qt.AlignLeft, 'packets received through the interceptor (300 expected)')
		painter.drawText(QRectF(area.left() - 46, area.top() - 6, 42, 14), Qt.AlignRight, str(int(maximum)))
		painter.drawText(QRectF(area.left() - 46, area.bottom() - 8, 42, 14), Qt.AlignRight, '0')
		if not self.ticks:
			return
		origin = self.ticks[0]['t']
		painter.setPen(QPen(BLUE, 2.5))
		previous = None
		for tick in self.ticks:
			x = area.left() + area.width() * min(tick['t'] - origin, seconds) / seconds
			y = area.bottom() - area.height() * min(tick['received'], maximum) / maximum
			if previous:
				painter.drawLine(previous[0], previous[1], x, y)
			previous = (x, y)


class Window(QWidget):

	def __init__(self) -> None:
		super().__init__()
		self.setWindowTitle('libdatachannel C API: interceptor, cleanup and exit')
		layout = QHBoxLayout(self)
		self.panels = [ Panel(name, so_path) for name, so_path in builds ]
		for panel in self.panels:
			layout.addWidget(panel)
		self.resize(1280, 600)
		self.writer = None
		self.after = 0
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
		if all(panel.current == 'done' for panel in self.panels):
			self.after += 1
			if self.after > 25: # keep the outcome on screen for 2.5 s
				self.writer.release()
				self.grab().save(os.path.splitext(record_path)[0] + '.png')
				QApplication.quit()


application = QApplication(sys.argv)
window = Window()
window.show()
application.exec()
