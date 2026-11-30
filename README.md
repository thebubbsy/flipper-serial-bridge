# Flipper Serial Bridge (`bubbsy_serial_bridge`)

A bidirectional serial data transport and file sink application for the Flipper Zero.

The application allows streaming files, logs, and diagnostic data directly into the Flipper Zero's microSD card (`/ext/bubbsy_exfil/`) over **USB CDC (Virtual COM Port)** or **GPIO USART (Pins 13 TX / 14 RX)** without requiring USB Mass Storage mode, driver installations, or unmounting the SD card.

---

## Capabilities

- **USB CDC Ingestion**: Emulates a standard serial port on endpoint 0, compatible with Windows PowerShell, Linux ttyACM, macOS, and Android via USB OTG.
- **GPIO Hardware Bridge**: Interfaces with external host microcontrollers (e.g., ESP32-P4, ESP32-S3, Raspberry Pi Zero) over hardware USART (Pins 13 TX / 14 RX) at selectable baud rates (9600 to 921600).
- **Framed File Transfer**: Automatically parses incoming stream headers (`>>>BUBBSY_FILE:name:size<<<`), writes payload bytes to `/ext/bubbsy_exfil/`, closes the file upon reaching EOF, and returns an ACK to the sender.
- **Continuous Stream Logging**: Ingests unstructured text and serial dumps into timestamped log files with idle auto-flush.
- **Live LCD Telemetry**: Displays real-time transfer rates (KB/s), cumulative bytes, active filename, port status, and DTR state.

---

## Directory Structure

```
flipper-serial-bridge/
├── fap/
│   ├── application.fam
│   ├── bubbsy_serial_bridge.c
│   ├── bubbsy_serial_bridge.png
│   └── dist/
│       └── bubbsy_serial_bridge.fap
└── scripts/
    ├── badusb/
    │   └── bubbsy_serial_bridge_badusb.js
    ├── bash/
    │   └── send_flipper_file.sh
    ├── powershell/
    │   └── Send-FlipperFile.ps1
    └── python/
        └── bubbsy_serial_client.py
```

---

## On-Device Controls

- **Left / Right**: Switch transport mode between **USB VCP** and **GPIO USART (Pin 13/14)**.
- **Up / Down**: Cycle baud rate when in GPIO USART mode (115200, 230400, 460800, 921600, etc.).
- **OK**: Manually flush and commit active stream to the microSD card.
- **Back**: Exit application and restore the default Flipper CLI serial service.

---

## Sending Data to Flipper Zero

### PowerShell (Windows)
```powershell
.\scripts\powershell\Send-FlipperFile.ps1 -FilePath ".\sample.txt"
```

### Python (Cross-Platform)
```bash
python scripts/python/bubbsy_serial_client.py -f "sample.bin"
```

### Bash (Linux / Android Termux)
```bash
./scripts/bash/send_flipper_file.sh /dev/ttyACM0 "sample.txt"
```

---

## Building from Source

Build using the official `ufbt` toolchain:
```bash
cd fap
ufbt
```

---

## License

Released under the MIT License.
