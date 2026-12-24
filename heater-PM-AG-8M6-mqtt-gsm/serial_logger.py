#!/usr/bin/env python3
import serial, time

s = serial.Serial()
s.port = "/dev/ttyACM0"
s.baudrate = 115200
s.timeout = 0
s.dtr = False
s.rts = True
s.open()
time.sleep(0.2)
s.dtr = True
s.rts = False
t = time.time()
print("LOGGER_START", flush=True)
while True:
    d = s.read(4096)
    if d:
        for line in d.decode("utf-8", errors="replace").splitlines():
            if line.strip():
                print(f"{time.time()-t:9.2f} {line}", flush=True)
    time.sleep(0.01)
