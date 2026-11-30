#!/usr/bin/env python3
"""
[Bubbsy] Serial Exfil & Hardware Bridge Host Client
Transfers files, logs, or diagnostic dumps over USB CDC or GPIO UART to Flipper Zero.
Works with the '[Bubbsy] Serial Exfil & Bridge' FAP.
"""
import sys
import os
import time
import argparse
import serial
import serial.tools.list_ports

FLIPPER_VID = 0x0483
FLIPPER_PID = 0x5740

def find_flipper_com():
    ports = serial.tools.list_ports.comports()
    for port in ports:
        if port.vid == FLIPPER_VID and port.pid == FLIPPER_PID:
            return port.device
    return None

def main():
    parser = argparse.ArgumentParser(description="[Bubbsy] Flipper Serial Bridge Host Client")
    parser.add_argument("-p", "--port", help="Serial port (e.g. COM5 or /dev/ttyACM0). Auto-detects if omitted.")
    parser.add_argument("-b", "--baud", type=int, default=115200, help="Baud rate (default: 115200)")
    parser.add_argument("-f", "--file", help="File to send to Flipper SD card (/ext/bubbsy_exfil/)")
    parser.add_argument("--ping", action="store_true", help="Send ping beacon to test connection")
    parser.add_argument("--stream", help="Text string to stream into Flipper in raw log mode")
    args = parser.parse_args()

    port_name = args.port or find_flipper_com()
    if not port_name:
        print("[!] No Flipper Zero COM port found. Please specify --port manually.")
        sys.exit(1)

    print(f"[*] Opening serial connection to Flipper Zero on {port_name} at {args.baud} baud...")
    try:
        ser = serial.Serial(port_name, args.baud, timeout=2.0)
    except Exception as e:
        print(f"[!] Failed to open {port_name}: {e}")
        sys.exit(1)

    try:
        if args.ping:
            print("[*] Sending ping beacon...")
            ser.write(b">>>BUBBSY_PING<<<\n")
            ser.flush()
            resp = ser.readline().decode("utf-8", errors="ignore").strip()
            print(f"[+] Received: {resp}")

        elif args.file:
            if not os.path.isfile(args.file):
                print(f"[!] File not found: {args.file}")
                sys.exit(1)

            filename = os.path.basename(args.file)
            filesize = os.path.getsize(args.file)
            print(f"[*] Sending '{filename}' ({filesize} bytes) to Flipper...")

            header = f">>>BUBBSY_FILE:{filename}:{filesize}<<<\n".encode("utf-8")
            ser.write(header)
            ser.flush()
            time.sleep(0.05)

            with open(args.file, "rb") as f:
                sent = 0
                while chunk := f.read(256):
                    ser.write(chunk)
                    sent += len(chunk)
                    print(f"\r    Progress: {sent}/{filesize} bytes ({(sent/filesize)*100:.1f}%)", end="")
                    time.sleep(0.002)
                print()

            footer = b"\n>>>BUBBSY_EOF<<<\n"
            ser.write(footer)
            ser.flush()

            print("[*] Waiting for Flipper ACK...")
            ack = ser.readline().decode("utf-8", errors="ignore").strip()
            print(f"[+] Response: {ack}")

        elif args.stream:
            print(f"[*] Streaming text to Flipper raw log: {args.stream}")
            ser.write((args.stream + "\n").encode("utf-8"))
            ser.flush()
            print("[+] Stream sent!")

        else:
            print("[*] No action specified. Run with --ping, -f <file>, or --stream <text>.")

    finally:
        ser.close()
        print("[*] Closed serial port.")

if __name__ == "__main__":
    main()
