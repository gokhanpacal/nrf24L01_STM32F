/**
  ******************************************************************************
  * @file    nrf24l01.h
  * @brief   Minimal blocking nRF24L01 / nRF24L01+ driver on top of STM32 HAL.
  *
  *          - SPI mode 0, MSB first, 8-bit, max 8 MHz, CSN driven by software.
  *          - Static 32-byte payloads, 5-byte addresses, 2-byte CRC,
  *            Enhanced ShockBurst (auto-ACK + auto-retransmit).
  *          - Only uses features present on both nRF24L01 and nRF24L01+.
  *
  *          This file is identical in both projects (F767ZIT and F334R8).
  ******************************************************************************
  */
#ifndef NRF24L01_H
#define NRF24L01_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"
#include <stdbool.h>
#include <stdint.h>

#define NRF24_ADDR_WIDTH    5U
#define NRF24_PAYLOAD_SIZE  32U
#define NRF24_MAX_CHANNEL   125U

/* Commands */
#define NRF24_CMD_R_REGISTER    0x00U
#define NRF24_CMD_W_REGISTER    0x20U
#define NRF24_CMD_R_RX_PAYLOAD  0x61U
#define NRF24_CMD_W_TX_PAYLOAD  0xA0U
#define NRF24_CMD_FLUSH_TX      0xE1U
#define NRF24_CMD_FLUSH_RX      0xE2U
#define NRF24_CMD_NOP           0xFFU

/* Registers */
#define NRF24_REG_CONFIG        0x00U
#define NRF24_REG_EN_AA         0x01U
#define NRF24_REG_EN_RXADDR     0x02U
#define NRF24_REG_SETUP_AW      0x03U
#define NRF24_REG_SETUP_RETR    0x04U
#define NRF24_REG_RF_CH         0x05U
#define NRF24_REG_RF_SETUP      0x06U
#define NRF24_REG_STATUS        0x07U
#define NRF24_REG_OBSERVE_TX    0x08U
#define NRF24_REG_RX_ADDR_P0    0x0AU
#define NRF24_REG_RX_ADDR_P1    0x0BU
#define NRF24_REG_TX_ADDR       0x10U
#define NRF24_REG_RX_PW_P0      0x11U
#define NRF24_REG_RX_PW_P1      0x12U
#define NRF24_REG_FIFO_STATUS   0x17U
#define NRF24_REG_DYNPD         0x1CU
#define NRF24_REG_FEATURE       0x1DU

/* CONFIG bits */
#define NRF24_CONFIG_PRIM_RX    (1U << 0)
#define NRF24_CONFIG_PWR_UP     (1U << 1)
#define NRF24_CONFIG_CRCO       (1U << 2)
#define NRF24_CONFIG_EN_CRC     (1U << 3)

/* STATUS bits */
#define NRF24_STATUS_TX_FULL    (1U << 0)
#define NRF24_STATUS_MAX_RT     (1U << 4)
#define NRF24_STATUS_TX_DS      (1U << 5)
#define NRF24_STATUS_RX_DR      (1U << 6)
#define NRF24_STATUS_IRQ_ALL    (NRF24_STATUS_RX_DR | NRF24_STATUS_TX_DS | NRF24_STATUS_MAX_RT)

/* FIFO_STATUS bits */
#define NRF24_FIFO_RX_EMPTY     (1U << 0)
#define NRF24_FIFO_TX_EMPTY     (1U << 4)

typedef enum
{
  NRF24_OK = 0,
  NRF24_ERR_SPI,        /* HAL SPI transfer failed                         */
  NRF24_ERR_NOT_FOUND,  /* register read-back mismatch: check wiring/power */
  NRF24_ERR_MAX_RT,     /* no ACK after all retransmits                    */
  NRF24_ERR_TIMEOUT,    /* chip never reported TX_DS or MAX_RT             */
  NRF24_ERR_PARAM
} nrf24_status_t;

typedef enum
{
  NRF24_DR_1MBPS   = 0x00U,
  NRF24_DR_2MBPS   = 0x08U,
  NRF24_DR_250KBPS = 0x20U   /* nRF24L01+ only */
} nrf24_datarate_t;

typedef enum
{
  NRF24_PWR_M18DBM = 0x00U,
  NRF24_PWR_M12DBM = 0x02U,
  NRF24_PWR_M6DBM  = 0x04U,
  NRF24_PWR_0DBM   = 0x06U
} nrf24_power_t;

typedef struct
{
  uint8_t          channel;      /* RF frequency = 2400 + channel MHz (0..125)  */
  nrf24_datarate_t datarate;
  nrf24_power_t    power;
  uint8_t          retr_delay;   /* ARD: wait (n + 1) * 250 us between retries  */
  uint8_t          retr_count;   /* ARC: 0..15 retransmits, 0 = disabled        */
} nrf24_config_t;

typedef struct
{
  SPI_HandleTypeDef *hspi;
  GPIO_TypeDef      *ce_port;
  uint16_t           ce_pin;
  GPIO_TypeDef      *csn_port;
  uint16_t           csn_pin;
  GPIO_TypeDef      *irq_port;   /* optional, may be NULL */
  uint16_t           irq_pin;
} nrf24_t;

nrf24_status_t NRF24_Init(nrf24_t *dev, const nrf24_config_t *cfg);

/* Address of this node: packets sent to it are received on pipe 1. */
void NRF24_SetRxAddress(nrf24_t *dev, const uint8_t addr[NRF24_ADDR_WIDTH]);
/* Address of the peer: TX_ADDR and RX_ADDR_P0 (pipe 0 receives the ACKs). */
void NRF24_SetTxAddress(nrf24_t *dev, const uint8_t addr[NRF24_ADDR_WIDTH]);

/* Enter PRX mode (CE high). Packets keep arriving into the RX FIFO. */
void NRF24_StartListening(nrf24_t *dev);
/* Leave PRX mode (CE low, standby-I). */
void NRF24_StopListening(nrf24_t *dev);

/*
 * Send one payload as PTX and block until it is ACKed, the retransmits run
 * out (NRF24_ERR_MAX_RT) or timeout_ms elapses. The radio is left in
 * standby-I; call NRF24_StartListening() to receive again.
 * retries (optional) returns how many retransmits were needed.
 */
nrf24_status_t NRF24_Transmit(nrf24_t *dev, const void *data, uint8_t len,
                              uint32_t timeout_ms, uint8_t *retries);

bool    NRF24_RxAvailable(nrf24_t *dev);
/* Reads one payload from the RX FIFO, returns the pipe number (0..5). */
uint8_t NRF24_ReadPayload(nrf24_t *dev, void *buf, uint8_t len);

bool    NRF24_IrqActive(const nrf24_t *dev);
uint8_t NRF24_GetStatus(nrf24_t *dev);
uint8_t NRF24_ReadRegister(nrf24_t *dev, uint8_t reg);
void    NRF24_WriteRegister(nrf24_t *dev, uint8_t reg, uint8_t value);
void    NRF24_FlushTx(nrf24_t *dev);
void    NRF24_FlushRx(nrf24_t *dev);

#ifdef __cplusplus
}
#endif

#endif /* NRF24L01_H */
