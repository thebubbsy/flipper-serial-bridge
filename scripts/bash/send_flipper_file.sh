#!/usr/bin/env bash
# [Bubbsy] Send-FlipperFile for Linux & Android (Termux)
# Streams files or raw text to Flipper Zero via /dev/ttyACM0

set -e

DEVICE="${1:-/dev/ttyACM0}"
FILE="$2"

if [ -z "$FILE" ]; then
    echo "Usage: $0 [device_path] <file_to_send>"
    echo "Example: $0 /dev/ttyACM0 my_report.txt"
    exit 1
fi

if [ ! -e "$DEVICE" ]; then
    echo "[-] Error: Device $DEVICE not found. Is Flipper plugged in via USB/OTG?"
    exit 1
fi

if [ ! -f "$FILE" ]; then
    echo "[-] Error: File $FILE not found."
    exit 1
fi

FILENAME=$(basename "$FILE")
FILESIZE=$(wc -c < "$FILE" | tr -d ' ')

# Configure ttyACM
stty -F "$DEVICE" 115200 raw -echo -echoe -echok -echoctl -echoke

echo "[*] Uploading '$FILENAME' ($FILESIZE bytes) to Flipper via $DEVICE..."
printf ">>>BUBBSY_FILE:%s:%s<<<\n" "$FILENAME" "$FILESIZE" > "$DEVICE"
sleep 0.05
cat "$FILE" > "$DEVICE"
printf "\n>>>BUBBSY_EOF<<<\n" > "$DEVICE"

echo "[+] Upload finished!"
