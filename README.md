# RIDRR — RFID ID Reader & Recorder (PN532 + Pico 2W + FreeRTOS)

RIDRR is a real-time embedded attendance recorder built for **ELEX 7820**. Students tap an NFC/RFID card, the device reads the card UID using a **PN532** reader, provides **LED + buzzer** feedback, and stores the UID in the Pico’s **on-board flash**. At the end of a session, stored UIDs can be exported to a PC over **USB serial** and saved to a `.csv` file using the included Python tools.

## Key Features
- ISO14443A NFC card scanning (e.g., student ID cards) via PN532
- FreeRTOS multi-task architecture (scan, indicator, logging, flash, timing/ISR, USB)
- Persistent UID logging to reserved flash region
- USB serial export (`dump`) and flash erase (`clear`)
- Python scripts for one-command CSV export and memory erase

---

## Hardware
- **Raspberry Pi Pico 2W (RP2350)**
- **PN532 NFC reader module** (I2C mode)
- 1× Green LED + resistor (success)
- 1× Red LED + resistor (interrupt disabled timer)
- 1× Buzzer (success feedback)
- Breadboard/jumpers (prototype) or enclosure (recommended)

### Wiring (PN532 → Pico 2W)
> Note: PN532 pin labels vary by breakout. Match by function.

- **SDA** → **GP4**
- **SCL** → **GP5**
- **SVDD** → **3.3V**
- **RST** → **3.3V**
- **5V** → **5V**
- **GND** → **GND**

### GPIO (Feedback / Debug)
- LED + buzzer outputs use **GPIO 16** and **GPIO 13** (see code for exact mapping).
- **GPIO 17** is used as a timing/debug pin for measuring interrupt downtime during flash operations.

---

## Software Overview (FreeRTOS Tasks)
Typical task responsibilities:
- **NFC Task**: polls for cards and reads UID (PN532 over I2C)
- **Indicator Task**: controls LEDs + buzzer on successful scan
- **Logger Task**: formats UID and queues it for storage
- **Flash Task**: writes UID records to reserved flash region
- **Timer Task**: drives periodic interrupts for timing demonstrations

---

## Our Custom Files
- **lab3.c**
- **attendance_helpers.c**
- **attendance_helpers.h**
- **memmap_custom.ld**
- **CMakeLists.txt**
- **dump_to_csv.py**
- **clear_logs.py**

---

## Serial Commands (expected)
- **dump**: shows all UIDs over serial connection
- **clear**: erases all UIDs from flash and RAM memory
- **1, 0, t, s, ?**: control LED and provide info on its state
- **UIDs**: UIDs can be manually input in the format expected by the card scanner ie. 1A 2B 3C 4D 5E 6F 70. This was originally implemented for testing but remains as a little addition. UIDs that stray from this format will be rejected.

---

## Python Tools
- **dump_to_csv.py**: sends dump over serial, captures the printed log, and writes a uniquely named attendance CSV in the current folder.
  Common usage:
  ```bash
  python dump_to_csv.py --port COMx --strip_zero_pad

- **clear_logs.py**: sends clear over serial to erase saved UIDs.
  Common usage:
  ```bash
  python clear_logs.py --port COMx --echo

---

## Flash Logging Notes (Important)
The RP2350 cannot execute from flash during flash erase/write. The Pico SDK temporarily disables interrupts and the other core during flash programming. RIDRR mitigates user-visible impact by buffering UIDs in RAM and writing in short bursts, but this still creates measurable interrupt downtime during flash operations.

---

## Flash Partitioning (Reserved Log Region)
This project reserves a persistent flash region using a custom linker script (memmap_custom.ld), based on editing the stock memmap_default.ld and adjusting the persistent storage length.

If you change the reserved log size or memory layout, ensure:
- **Your log region does not overlap the application binary.**
- **Your CMakeLists.txt / linker configuration points to the custom .ld file.**

---

## Future Improvements
- Wear leveling for flash to reduce sector wear
- Enclosure for durability and classroom usability
- Moving critical code / vector table to RAM for more flash-safe real-time behavior
- Data integrity (CRC/checksums), encryption, wireless export, OLED status display

---

# Authors
### **Ryan McKay & Yizuo Chen**
# Course
### **ELEX 7280 - Real-Time Emedded Systems**
