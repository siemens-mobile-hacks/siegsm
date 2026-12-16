# SPDX-License-Identifier: MIT
"""Independent gated inputs for the web fork's MIC model and analysis of the far-end WAV."""
import math
import struct
from array import array
from sys import byteorder

TONES = {"el71": 691, "s75": 1237}
RATE = 48000
HEADER = 44


def microphone(path, board):
	"""Loop 1.5 seconds of tone then 1.5 seconds of silence, mono S16LE at 8 kHz."""
	frequency = TONES[board]
	with path.open("wb") as stream:
		for i in range(12000):
			stream.write(struct.pack("<h", round(9000 * math.sin(2 * math.pi * frequency * i / 8000))))
		stream.write(bytes(24000))


def amplitude(samples, frequency):
	# Goertzel over a 250 ms Hann window. Allow a small sample-rate offset.
	peak = 0
	for delta in range(-12, 13, 4):
		scale = 2 * math.cos(2 * math.pi * (frequency + delta) / RATE)
		prev = older = 0
		for sample in samples:
			prev, older = sample + scale * prev - older, prev
		peak = max(peak, prev * prev + older * older - scale * prev * older)
	return 4 * math.sqrt(peak) / len(samples)


def left_channel(path, start, end):
	# QEMU may leave lengths at zero until exit. Read only data written while connected.
	with path.open("rb") as stream:
		header = stream.read(HEADER)
		if (header[:4] != b"RIFF" or header[8:16] != b"WAVEfmt " or header[36:40] != b"data" or
		        struct.unpack_from("<HHIIHH", header, 20) != (1, 2, RATE, RATE * 4, 4, 16)):
			raise ValueError(f"{path}: expected stereo S16LE 48 kHz")
		start = max(HEADER, start)
		stream.seek(start)
		data = array("h", stream.read(end - start))
	if byteorder == "big":
		data.byteswap()
	return data[::2]


def levels(path, start, end, source):
	left = left_channel(path, start, end)
	if len(left) < 5 * RATE:
		raise ValueError(f"{path}: need five seconds of connected audio")
	n = RATE // 4
	window = [0.5 - 0.5 * math.cos(2 * math.pi * i / n) for i in range(n)]
	values = []
	for pos in range(0, len(left) - n + 1, n):
		chunk = left[pos:pos + n]
		mean = sum(chunk) / n
		samples = [(sample - mean) * weight for sample, weight in zip(chunk, window)]
		values.append(amplitude(samples, TONES[source]))
	values.sort()
	return values[len(values) // 4], values[3 * len(values) // 4]


def dtmf(path, start, end):
	"""Recognize the two test keys in 40 ms windows with 20 ms overlap."""
	left = left_channel(path, start, end)
	n = RATE // 25
	window = [0.5 - 0.5 * math.cos(2 * math.pi * i / n) for i in range(n)]
	# The handset route can attenuate the row much more than the
	# column. Require each to dominate all competing keys for two
	# adjacent windows (60 ms total), independent of output gain.
	digits = previous = ''
	for pos in range(0, len(left) - n + 1, n // 2):
		chunk = left[pos:pos + n]
		if max(chunk) - min(chunk) < 48:
			previous = ''
			continue
		samples = [sample * weight for sample, weight in zip(chunk, window)]
		row, r2, r3, r4, c1, c2, c3, c4 = [
		        amplitude(samples, f) for f in (697, 770, 852, 941, 1209, 1336, 1477, 1633)]
		col = max(c1, c2)
		digit = ''
		if (row > max(8, 4 * max(r2, r3, r4)) and col > max(8, 4 * max(min(c1, c2), c3, c4))
		        and 0.2 < row / col < 5):
			digit = '1' if c1 > c2 else '2'
			if digit == previous and not digits.endswith(digit):
				digits += digit
		previous = digit
	return digits
