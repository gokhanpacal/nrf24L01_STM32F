# nRF24L01-STM32

Two-way wireless link between two STM32 Nucleo boards using nRF24L01(+) 2.4 GHz
transceivers, with a UART chat bridge: a line typed into one board's serial terminal
shows up on the other board's terminal, and the other way round.

## Hardware
- **STM32F334R8** (NUCLEO-F334R8): Cortex-M4, runs at 8 MHz (HSI). This is node **B**.
- **STM32F767ZIT** (NUCLEO-F767ZI): Cortex-M7, 216 MHz. This is node **A**.
- 2 × **nRF24L01 / nRF24L01+** modules (SPI)

## Wiring

| nRF24L01 | STM32F767ZIT | STM32F334R8 | Notes                          |
|----------|--------------|-------------|--------------------------------|
| VCC      | 3V3          | 3V3         | **3.3 V only.** Add 10 µF across VCC/GND at the module |
| GND      | GND          | GND         |                                |
| CE       | PB4          | PA9 (D8)    | GPIO output                    |
| CSN      | PA4          | PB6 (D10)   | GPIO output, driven by software |
| SCK      | PA5 (D13)    | PA5 (D13)   | SPI1                           |
| MOSI     | PA7 (D11)    | PA7 (D11)   | SPI1                           |
| MISO     | PA6 (D12)    | PA6 (D12)   | SPI1                           |
| IRQ      | PF12 (D8)    | PC7 (D9)    | Input with pull-up (read, not used as an interrupt yet) |

Chat terminal: the ST-LINK virtual COM port of each board, **115200 8N1**
(F767: USART3 PD8/PD9, F334: USART2 PA2/PA3). UART RX uses a circular DMA channel
(F767: DMA1 Stream1, F334: DMA1 Channel6), so no typed characters are lost while the radio is busy.

## Radio settings
Channel 76 (2476 MHz), 1 Mbps, 0 dBm, 5-byte addresses, 2-byte CRC, static 32-byte
payloads, auto-ACK with up to 15 retransmits. Only features present on both the
nRF24L01 and the nRF24L01+ are used.

| Node | Board  | Own address (pipe 1) | Sends to | Retransmit delay |
|------|--------|----------------------|----------|------------------|
| A    | F767ZI | `NODEA`              | `NODEB`  | 500 µs           |
| B    | F334R8 | `NODEB`              | `NODEA`  | 750 µs           |

## How it works
- `nrf24l01.c/.h`: a small blocking driver on top of the HAL (SPI1 in polling mode,
  CSN as a GPIO). Same file in both projects.
- `radio_app.c/.h`: the application. Same file in both projects; `main.c` only picks
  the node: `RadioApp_Init(&hspi1, &huart3, RADIO_NODE_A)` (F767) /
  `RadioApp_Init(&hspi1, &huart2, RADIO_NODE_B)` (F334).
- Each node stays in RX mode and switches to TX for a few milliseconds when it has
  something to send, then goes straight back to RX:
  - a **heartbeat** about every second (plus random jitter), used for the link status,
  - **chat lines** typed into its terminal, split into 21-byte chunks (max 160 bytes per line).
- Every 32-byte packet carries a sequence number. Receivers drop duplicates and count gaps.
- If both nodes transmit at the same moment neither is listening, so both get no ACK.
  The sender then retries after a random 5–35 ms, up to 3 times.
- The counters are in the global `radio_stats`, handy for the Live Expressions view.

## Build and run
1. Open both projects in STM32CubeIDE, refresh them (F5) and build.
2. Flash both boards and open a serial terminal (PuTTY, Tera Term...) on each
   ST-LINK COM port: 115200 8N1, no local echo (the board echoes what you type).
3. Type a line on one terminal and press Enter: it appears on the other one.

Terminal commands: `/s` statistics, `/v` verbose radio log on/off, `/h` help.
Backspace works, including on Turkish characters (UTF-8).

Expected output on the F767 terminal:
```
=== nRF24L01 chat: F767ZI <-> F334R8 ===
* nRF24L01 ready: CONFIG=0x0F RF_CH=76 RF_SETUP=0x07 SETUP_RETR=0x1F
* Type a message and press Enter to send it to F334R8.
* Commands: /s statistics, /v verbose radio log on/off, /h help
* link up with F334R8
merhaba F334
* delivered to F334R8
F334R8> selam F767, seni duyuyorum
```
`* delivered to ...` appears once every packet of the line was ACKed by the other board;
`* message not delivered: ...` if it could not be sent.

## PC chat app (PyQt5)
`03_Software/PC_Chat/nrf_chat.py` is a desktop window that replaces the serial terminals.
It shows both boards side by side, one panel per ST-LINK COM port, with a link indicator,
the chat history, delivery status per message and the radio statistics.

```
cd 03_Software/PC_Chat
pip install -r requirements.txt     # PyQt5, QtSerialPort is included
python nrf_chat.py                  # or: python nrf_chat.py --panels 1
```
The two ST-LINK ports are put into the panels automatically. Press **Connect** in each panel,
or start with `--connect` to connect right away.

Standalone `nrf_chat.exe` (runs on a PC without Python), built with PyInstaller:
```
cd 03_Software/PC_Chat
python -m PyInstaller --noconfirm --clean --onefile --windowed --name nrf_chat --exclude-module tkinter --exclude-module numpy --exclude-module serial nrf_chat.py
```
The exe lands in `dist/` (about 35 MB). It unpacks itself at every start, so the window
takes a few seconds to appear.

- A message shows `sending`, then `delivered` when the board reports `* delivered to ...`
  (typically within 50 ms), or `not delivered` (red; the reason is in the tooltip). If the board
  reports nothing within 5 s (older firmware) the message is left as `sent`.
- **Radio log** switches the board's verbose mode (`/v`), **Stats** asks for `/s`. The statistics
  line under each panel refreshes every 5 s.
- Close any other terminal (PuTTY...) on the same COM port first: a port can only be opened once.
- The firmware is unchanged: the app parses its console output (`chat_protocol.py`) and
  hides the echo of what it sends. Parser tests: `python -m unittest test_chat_protocol.py`.

## Troubleshooting
- **`nRF24L01 init failed: module not responding (STATUS=0x.. SETUP_AW=0x..)`**: the values are
  what the chip answered. A working nRF24L01 answers STATUS `0x0E`. `0x00`, `0xFF` or random values
  ("No valid answer on MISO") mean nothing drives MISO: check 3.3 V, GND, CSN, SCK and MISO, or try
  another module. A plausible STATUS whose settings do not stick points at MOSI or a weak supply.
- **Only the F767 side fails:** on NUCLEO-144 boards PA7 is also connected to the
  Ethernet PHY (RMII CRS_DV), which fights with SPI1 MOSI. Remove the Ethernet jumper
  (JP6 on these boards; check the UM1974 schematic for your board revision) or move MOSI
  to PB5 in CubeMX.
- **`link up` never appears / `message not delivered`**: the other board isn't listening, or the modules
  are too close (try `NRF24_PWR_M12DBM` in `radio_app.c` for modules with a PA/LNA), or the
  supply sags while transmitting (add the 10 µF capacitor).

## CubeMX / CubeIDE with a Turkish Windows locale
With the `tr-TR` locale, CubeMX/CubeIDE code generation breaks: the linker script and
`syscalls.c`/`sysmem.c` were never created, and the startup file was named
`startup_stm32f767zıtx.s` (dotless ı). Both projects have been regenerated with an English locale
and fixed by hand. To avoid this when you regenerate, start the tools with an English locale,
for example by adding these lines at the end of `stm32cubeide.ini` (and to
`STM32CubeMX.l4j.ini` for the standalone CubeMX):
```
-Duser.language=en
-Duser.country=US
```
`Drivers/CMSIS` is excluded from the build in both projects because CubeMX copied
the whole CMSIS pack (DSP, NN, RTOS sources) into them.
