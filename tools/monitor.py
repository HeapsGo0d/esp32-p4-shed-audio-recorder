"""Capture serial logs from the board. Run with Windows Python (needs pyserial).

usage: python.exe tools/monitor.py [--port COM10] [--seconds 20] [--reset]
"""
import argparse
import sys
import time

import serial

ap = argparse.ArgumentParser()
ap.add_argument("--port", default="COM10")
ap.add_argument("--seconds", type=float, default=20)
ap.add_argument("--reset", action="store_true", help="reset the chip before reading")
args = ap.parse_args()


def open_port():
    s = serial.Serial()
    s.port = args.port
    s.baudrate = 115200
    s.timeout = 0.2
    s.dtr = False
    s.rts = False
    s.open()
    return s


ser = open_port()
if args.reset:
    # Windows only sends the RTS change to the device when DTR is written too.
    ser.rts = True
    ser.dtr = ser.dtr
    time.sleep(0.2)
    ser.rts = False
    ser.dtr = ser.dtr

end = time.time() + args.seconds
while time.time() < end:
    try:
        data = ser.read(4096)
    except serial.SerialException:
        # The USB port can drop briefly across a reset; reopen and carry on.
        try:
            ser.close()
        except Exception:
            pass
        time.sleep(0.5)
        try:
            ser = open_port()
        except serial.SerialException:
            pass
        continue
    if data:
        sys.stdout.write(data.decode("utf-8", errors="replace"))
        sys.stdout.flush()
ser.close()
