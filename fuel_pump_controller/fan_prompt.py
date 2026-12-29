import serial,time
with serial.Serial("/dev/cu.usbserial-110",115200,timeout=.4,exclusive=True) as port:
    def wait_for(prefix):
        end=time.monotonic()+6
        while time.monotonic()<end:
            line=port.readline().strip()
            if prefix in line: return
        raise SystemExit("No confirmation from Nano")
    wait_for(b'"fanManual":true')
    print("Fan only | 140 Hz | 91 baseline | automatic pump control active")
    def send(n):
        port.reset_input_buffer()
        port.write((n+"\n").encode())
        wait_for(b"FAN "+n.encode())
        print("Confirmed D3 "+n+"%")
    send("91")
    try:
        while True:
            n=input("Duty 10-91 or q > ").strip().rstrip("%")
            if n=="q": break
            if n.isascii() and n.isdigit() and len(n)==2 and 10<=int(n)<=91: send(n)
            else: print("Enter 10 through 91")
    finally:
        send("91")
