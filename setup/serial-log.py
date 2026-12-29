#!/usr/bin/env python3
"""Read the ESP32-C3 USB Serial/JTAG console, reconnecting across USB resets."""
import sys
import time

import serial


def open_port(port: str) -> serial.Serial:
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 0.2
    ser.rtscts = False
    ser.dsrdtr = False
    ser.dtr = False
    ser.rts = False
    ser.open()
    # Match esp-idf-monitor: raise RTS first, then DTR, to avoid resetting
    # the ESP32-C3 via the USB Serial/JTAG boot-control lines.
    ser.rts = True
    ser.dtr = True
    return ser


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyACM0"
    duration = float(sys.argv[2]) if len(sys.argv) > 2 else 0.0
    start = time.monotonic()
    ser = None

    while True:
        if duration > 0 and time.monotonic() - start >= duration:
            break
        try:
            if ser is None:
                ser = open_port(port)
            data = ser.read(4096)
            if data:
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
        except (serial.SerialException, OSError) as exc:
            sys.stderr.write(f"[serial reconnect] {exc}\n")
            sys.stderr.flush()
            if ser is not None:
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
            time.sleep(0.3)
        except KeyboardInterrupt:
            break

    if ser is not None:
        try:
            ser.close()
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
