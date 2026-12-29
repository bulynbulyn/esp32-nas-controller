#!/usr/bin/env python3
"""Reset the ESP32-C3 via USB Serial/JTAG so it boots from flash normally."""
import sys
import time

import serial


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyACM0"
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 0.2
    ser.rtscts = False
    ser.dsrdtr = False
    ser.dtr = False
    ser.rts = False
    ser.open()
    ser.dtr = False
    ser.rts = False  # idle
    time.sleep(0.1)
    ser.dtr = True   # IO0
    ser.rts = False
    time.sleep(0.1)
    ser.rts = True   # reset
    ser.dtr = False
    ser.rts = True
    time.sleep(0.1)
    ser.dtr = False
    ser.rts = False  # out of reset, IO0 high -> normal boot
    time.sleep(0.2)
    ser.close()
    print("reset sequence sent")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
