"""Interactive manual D3 bench control. Requires pyserial."""
import re
import select
import sys
import time
import serial

def duty(line):
    if b'"fanPairManual":true' in line:
        hz = re.search(rb'"fanTargetHz":(\d+)', line)
        pct = re.search(rb'"fanDuty":(\d+)', line)
        if hz and pct:
            return int(hz[1]), int(pct[1])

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
        if target is not None and line == b"PAIR %d %d" % target:
            return True, target
    return False, last

def run(port):
    print("Fan only | Baseline 140 91 | automatic pump control active")
    while True:
        ready, value = confirm(port)
        if ready:
            print("Nano reports %d Hz, D3 %d%%" % value)
            break
        print("Waiting for manual fan firmware. Ctrl-C to quit.")
    while True:
        try:
            print("Hz 50-500, duty 1-99 (example 140 25) or q > ", end="", flush=True)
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
            target = (140, 91)
        else:
            match = re.fullmatch(r"([0-9]{2,3})\s+([0-9]{1,2})%?", entry)
            if not match or not 50 <= int(match[1]) <= 500 or not 1 <= int(match[2]) <= 99:
                print("Enter both Hz and duty, e.g. 140 25")
                continue
            target = int(match[1]), int(match[2])
        port.write(b"\n%d %d\n" % target)
        ok, last = confirm(port, target)
        if ok:
            target, pct = target
            scale = 64 if target >= 490 else 128 if target >= 245 else 256 if target >= 123 else 1024
            top = int(8000000/(scale*target)+0.5)
            print("Confirmed %d Hz | calculated %.2f Hz, %.2f%% D3" % (target,8000000/(scale*top),100*((top*pct+50)//100)/top))
            if entry == "q":
                return
        else:
            print("Unconfirmed. Last reported Hz and duty:", last if last is not None else "unknown",
                  "| Check connection or enter another pair. No automatic reset.")

if __name__ == "__main__":
    try:
        with serial.Serial("/dev/cu.usbserial-110", 115200, timeout=.25,
                           write_timeout=1, exclusive=True) as port:
            run(port)
    except (OSError, serial.SerialException) as exc:
        print("Serial connection lost. Fan setting unknown.", exc)
