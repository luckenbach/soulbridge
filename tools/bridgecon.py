#!/usr/bin/env python3
"""Serial logger + command FIFO for SoulBridge on /dev/ttyUSB0.
Usage: sudo python3 bridgecon.py [--reset] LOG FIFO
Lines written to FIFO are sent to the Feather; all serial output is appended to LOG."""
import os, sys, time, threading, serial
args = [a for a in sys.argv[1:] if not a.startswith('--')]
log_path, fifo_path = args
s = serial.Serial()
s.port = '/dev/ttyUSB0'; s.baudrate = 115200; s.timeout = 0.2
s.dtr = False; s.rts = False
s.open()
if '--reset' in sys.argv:
    s.rts = True; time.sleep(0.15); s.rts = False
if not os.path.exists(fifo_path):
    os.mkfifo(fifo_path); os.chmod(fifo_path, 0o666)
log = open(log_path, 'a', buffering=1)
def writer():
    while True:
        with open(fifo_path) as f:
            for line in f:
                line = line.rstrip('\n')
                log.write('%s >>> %s\n' % (time.strftime('%H:%M:%S'), line))
                s.write((line + '\n').encode())
threading.Thread(target=writer, daemon=True).start()
buf = b''
while True:
    buf += s.read(512)
    while b'\n' in buf:
        line, buf = buf.split(b'\n', 1)
        log.write('%s %s\n' % (time.strftime('%H:%M:%S'), line.decode('utf-8', 'replace').rstrip('\r')))
