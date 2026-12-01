# nRF24L01-STM32

Wireless communication between two STM32 boards using nRF24L01+ 2.4 GHz transceivers.

## Hardware
- **STM32F303R8** – Cortex-M4, 72 MHz
- **STM32F767ZIT** – Cortex-M7, 216 MHz
- **nRF24L01+** – 2.4 GHz ISM-band transceiver (SPI)

## Features
- SPI-based nRF24L01+ driver built on STM32 HAL
- TX/RX configuration (channel, data rate, payload size, addressing)
- Auto-ACK and retransmission support
- Example projects for both MCUs
