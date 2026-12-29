"""Interactive manual D3 bench control. Requires pyserial."""
import re
import select
import sys
import time
import serial

def duty(line):
    if b'"fanManual":true' in line:
        match = re.search(rb'"fanDuty":(\d+)\b', line)
        if match:
            return int(match[1])
    return None

def confirm(port, target=None):
    end = time.monotonic() + 5
    last = None
    while time.monotonic() < end:
        line = port.readline().strip()
        value = duty(line)
        if value is not None:
            last = value
            if target is None or value == target:
                return True, value
        if target is not None and line == b"FAN %d" % target:
            return True, target
    return False, last

def run(port):
    print("Fan only | 140 Hz | 91 baseline | automatic pump control active")
    while True:
        ready, value = confirm(port)
        if ready:
            print("Nano reports D3 %d%%" % value)
            break
        print("Waiting for manual fan firmware. Ctrl-C to quit.")
    while True:
        try:
            print("Duty 10-91 or q > ", end="", flush=True)
            while True:
                readable, _, _ = select.select([sys.stdin, port], [], [])
                if port in readable:
                    port.readline()
                if sys.stdin in readable:
                    break
            entry = sys.stdin.readline().strip().lower()
        except KeyboardInterrupt:
            entry = "q"
        if not entry and not sys.stdin.isatty():
            entry = "q"
        if entry == "q":
            target = 91
        elif re.fullmatch(r"[1-9][0-9]%?", entry) and int(entry.rstrip("%")) <= 91:
            target = int(entry.rstrip("%"))
        else:
            print("Enter 10 through 91.")
            continue
        port.write(b"\n%d\n" % target)
        ok, last = confirm(port, target)
        if ok:
            print("Confirmed D3 %d%%" % target)
            if entry == "q":
                return
        else:
            print("Unconfirmed. Last reported D3:", last if last is not None else "unknown",
                  "| Check connection or enter another duty. No automatic reset.")

if __name__ == "__main__":
    try:
        with serial.Serial("/dev/cu.usbserial-110", 115200, timeout=.25,
                           write_timeout=1, exclusive=True) as port:
            run(port)
    except (OSError, serial.SerialException) as exc:
        print("Serial connection lost. Fan setting unknown.", exc)
