"""Interactive manual D3 bench control. Requires pyserial."""
import re
import select
import sys
import time
import serial

def duty(line):
    if b'"fanHzManual":true' in line:
        match = re.search(rb'"fanTargetHz":(\d+)\b', line)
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
        if target is not None and line == b"HZ %d" % target:
            return True, target
    return False, last

def run(port):
    print("Fan only | D3 91% | 140 Hz baseline | automatic pump control active")
    while True:
        ready, value = confirm(port)
        if ready:
            print("Nano reports %d Hz requested" % value)
            break
        print("Waiting for manual fan firmware. Ctrl-C to quit.")
    while True:
        try:
            print("Hz 50-500 or q > ", end="", flush=True)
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
            target = 140
        elif re.fullmatch(r"[1-9][0-9]{1,2}", entry) and 50 <= int(entry) <= 500:
            target = int(entry.rstrip("%"))
        else:
            print("Enter 50 through 500.")
            continue
        port.write(b"\n%d\n" % target)
        ok, last = confirm(port, target)
        if ok:
            scale = 64 if target >= 490 else 128 if target >= 245 else 256 if target >= 123 else 1024
            top = int(8000000/(scale*target)+0.5)
            print("Confirmed %d Hz | calculated %.2f Hz, %.2f%% D3" % (target,8000000/(scale*top),100*((top*91+50)//100)/top))
            if entry == "q":
                return
        else:
            print("Unconfirmed. Last reported Hz:", last if last is not None else "unknown",
                  "| Check connection or enter another frequency. No automatic reset.")

if __name__ == "__main__":
    try:
        with serial.Serial("/dev/cu.usbserial-110", 115200, timeout=.25,
                           write_timeout=1, exclusive=True) as port:
            run(port)
    except (OSError, serial.SerialException) as exc:
        print("Serial connection lost. Fan setting unknown.", exc)
