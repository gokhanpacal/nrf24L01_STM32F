/**
  ******************************************************************************
  * @file    nrf24l01.c
  * @brief   Minimal blocking nRF24L01 / nRF24L01+ driver on top of STM32 HAL.
  *          See nrf24l01.h. This file is identical in both projects.
  ******************************************************************************
  */
#include "nrf24l01.h"
#include <string.h>

#define NRF24_SPI_TIMEOUT_MS  10U

/* PTX/PRX share this CONFIG value: 2-byte CRC, powered up, all IRQs enabled. */
#define NRF24_CONFIG_BASE     (NRF24_CONFIG_EN_CRC | NRF24_CONFIG_CRCO | NRF24_CONFIG_PWR_UP)

/* RF_SETUP bit 0 is LNA_HCURR on the nRF24L01 and "don't care" on the + version. */
#define NRF24_RF_SETUP_LNA    0x01U

static inline void ce_high(const nrf24_t *dev)  { HAL_GPIO_WritePin(dev->ce_port,  dev->ce_pin,  GPIO_PIN_SET);   }
static inline void ce_low(const nrf24_t *dev)   { HAL_GPIO_WritePin(dev->ce_port,  dev->ce_pin,  GPIO_PIN_RESET); }
static inline void csn_high(const nrf24_t *dev) { HAL_GPIO_WritePin(dev->csn_port, dev->csn_pin, GPIO_PIN_SET);   }
static inline void csn_low(const nrf24_t *dev)  { HAL_GPIO_WritePin(dev->csn_port, dev->csn_pin, GPIO_PIN_RESET); }

/*
 * Busy-wait for at least `us` microseconds. Each loop iteration takes at least
 * one core cycle, so the real delay is >= the requested one (longer on the
 * Cortex-M4, which is fine for the CE pulse this is used for).
 */
static void delay_us(uint32_t us)
{
  uint32_t loops = us * (SystemCoreClock / 1000000U);
  while (loops--)
  {
    __NOP();
  }
}

/*
 * One SPI command: CSN low, command byte, `len` data bytes, CSN high.
 * `out` == NULL sends NOP bytes, `in` == NULL discards what comes back.
 * `status` (optional) receives the STATUS byte clocked out with the command.
 */
static bool spi_command(nrf24_t *dev, uint8_t cmd, const uint8_t *out,
                        uint8_t *in, uint8_t len, uint8_t *status)
{
  uint8_t tx[1U + NRF24_PAYLOAD_SIZE];
  uint8_t rx[1U + NRF24_PAYLOAD_SIZE];

  if (len > NRF24_PAYLOAD_SIZE)
  {
    return false;
  }

  tx[0] = cmd;
  for (uint8_t i = 0; i < len; i++)
  {
    tx[1U + i] = (out != NULL) ? out[i] : NRF24_CMD_NOP;
  }

  csn_low(dev);
  HAL_StatusTypeDef hal = HAL_SPI_TransmitReceive(dev->hspi, tx, rx, (uint16_t)(1U + len),
                                                  NRF24_SPI_TIMEOUT_MS);
  csn_high(dev);

  if (hal != HAL_OK)
  {
    return false;
  }
  if (status != NULL)
  {
    *status = rx[0];
  }
  if (in != NULL)
  {
    memcpy(in, &rx[1], len);
  }
  return true;
}

uint8_t NRF24_ReadRegister(nrf24_t *dev, uint8_t reg)
{
  uint8_t value = 0xFFU;
  (void)spi_command(dev, NRF24_CMD_R_REGISTER | (reg & 0x1FU), NULL, &value, 1U, NULL);
  return value;
}

void NRF24_WriteRegister(nrf24_t *dev, uint8_t reg, uint8_t value)
{
  (void)spi_command(dev, NRF24_CMD_W_REGISTER | (reg & 0x1FU), &value, NULL, 1U, NULL);
}

static void write_address(nrf24_t *dev, uint8_t reg, const uint8_t addr[NRF24_ADDR_WIDTH])
{
  (void)spi_command(dev, NRF24_CMD_W_REGISTER | (reg & 0x1FU), addr, NULL, NRF24_ADDR_WIDTH, NULL);
}

uint8_t NRF24_GetStatus(nrf24_t *dev)
{
  uint8_t status = 0xFFU;
  (void)spi_command(dev, NRF24_CMD_NOP, NULL, NULL, 0U, &status);
  return status;
}

void NRF24_FlushTx(nrf24_t *dev)
{
  (void)spi_command(dev, NRF24_CMD_FLUSH_TX, NULL, NULL, 0U, NULL);
}

void NRF24_FlushRx(nrf24_t *dev)
{
  (void)spi_command(dev, NRF24_CMD_FLUSH_RX, NULL, NULL, 0U, NULL);
}

nrf24_status_t NRF24_Init(nrf24_t *dev, const nrf24_config_t *cfg)
{
  if ((dev == NULL) || (dev->hspi == NULL) || (cfg == NULL) ||
      (cfg->channel > NRF24_MAX_CHANNEL) || (cfg->retr_delay > 15U) || (cfg->retr_count > 15U))
  {
    return NRF24_ERR_PARAM;
  }

  ce_low(dev);
  csn_high(dev);
  HAL_Delay(100);  /* power-on reset time of the module */

  /* Presence check: SETUP_AW keeps exactly what we write into its 2 bits.
   * A missing chip reads back 0x00 or 0xFF and fails at least one of these. */
  NRF24_WriteRegister(dev, NRF24_REG_SETUP_AW, 0x01U);
  if (NRF24_ReadRegister(dev, NRF24_REG_SETUP_AW) != 0x01U)
  {
    return NRF24_ERR_NOT_FOUND;
  }
  NRF24_WriteRegister(dev, NRF24_REG_SETUP_AW, 0x03U);  /* 5-byte addresses */
  if (NRF24_ReadRegister(dev, NRF24_REG_SETUP_AW) != 0x03U)
  {
    return NRF24_ERR_NOT_FOUND;
  }

  NRF24_WriteRegister(dev, NRF24_REG_CONFIG, 0x00U);  /* power down while configuring */
  NRF24_WriteRegister(dev, NRF24_REG_EN_AA, 0x03U);      /* auto-ACK on pipes 0 and 1 */
  NRF24_WriteRegister(dev, NRF24_REG_EN_RXADDR, 0x03U);  /* enable pipes 0 and 1      */
  NRF24_WriteRegister(dev, NRF24_REG_SETUP_RETR,
                      (uint8_t)((cfg->retr_delay << 4) | cfg->retr_count));
  NRF24_WriteRegister(dev, NRF24_REG_RF_CH, cfg->channel);
  NRF24_WriteRegister(dev, NRF24_REG_RF_SETUP,
                      (uint8_t)cfg->datarate | (uint8_t)cfg->power | NRF24_RF_SETUP_LNA);
  NRF24_WriteRegister(dev, NRF24_REG_RX_PW_P0, NRF24_PAYLOAD_SIZE);
  NRF24_WriteRegister(dev, NRF24_REG_RX_PW_P1, NRF24_PAYLOAD_SIZE);
  NRF24_WriteRegister(dev, NRF24_REG_DYNPD, 0x00U);    /* static payload length */
  NRF24_WriteRegister(dev, NRF24_REG_FEATURE, 0x00U);

  NRF24_FlushTx(dev);
  NRF24_FlushRx(dev);
  NRF24_WriteRegister(dev, NRF24_REG_STATUS, NRF24_STATUS_IRQ_ALL);

  NRF24_WriteRegister(dev, NRF24_REG_CONFIG, NRF24_CONFIG_BASE);
  HAL_Delay(5);  /* power down -> standby: 1.5 ms typ., up to 4.5 ms */

  if ((NRF24_ReadRegister(dev, NRF24_REG_RF_CH) != cfg->channel) ||
      (NRF24_ReadRegister(dev, NRF24_REG_CONFIG) != NRF24_CONFIG_BASE))
  {
    return NRF24_ERR_NOT_FOUND;
  }
  return NRF24_OK;
}

void NRF24_SetRxAddress(nrf24_t *dev, const uint8_t addr[NRF24_ADDR_WIDTH])
{
  write_address(dev, NRF24_REG_RX_ADDR_P1, addr);
}

void NRF24_SetTxAddress(nrf24_t *dev, const uint8_t addr[NRF24_ADDR_WIDTH])
{
  write_address(dev, NRF24_REG_TX_ADDR, addr);
  write_address(dev, NRF24_REG_RX_ADDR_P0, addr);  /* the ACK comes back on pipe 0 */
}

void NRF24_StartListening(nrf24_t *dev)
{
  NRF24_WriteRegister(dev, NRF24_REG_CONFIG, NRF24_CONFIG_BASE | NRF24_CONFIG_PRIM_RX);
  NRF24_WriteRegister(dev, NRF24_REG_STATUS, NRF24_STATUS_TX_DS | NRF24_STATUS_MAX_RT);
  ce_high(dev);  /* RX mode is active 130 us after this */
}

void NRF24_StopListening(nrf24_t *dev)
{
  ce_low(dev);
}

nrf24_status_t NRF24_Transmit(nrf24_t *dev, const void *data, uint8_t len,
                              uint32_t timeout_ms, uint8_t *retries)
{
  uint8_t payload[NRF24_PAYLOAD_SIZE] = {0};
  uint8_t status = 0U;

  if ((data == NULL) || (len == 0U) || (len > NRF24_PAYLOAD_SIZE))
  {
    return NRF24_ERR_PARAM;
  }
  memcpy(payload, data, len);

  ce_low(dev);
  NRF24_WriteRegister(dev, NRF24_REG_CONFIG, NRF24_CONFIG_BASE);  /* PRIM_RX = 0: PTX */
  NRF24_WriteRegister(dev, NRF24_REG_STATUS, NRF24_STATUS_TX_DS | NRF24_STATUS_MAX_RT);
  NRF24_FlushTx(dev);
  if (!spi_command(dev, NRF24_CMD_W_TX_PAYLOAD, payload, NULL, NRF24_PAYLOAD_SIZE, NULL))
  {
    return NRF24_ERR_SPI;
  }

  /* A CE pulse longer than 10 us sends exactly one packet (plus its retransmits). */
  ce_high(dev);
  delay_us(15U);
  ce_low(dev);

  uint32_t start = HAL_GetTick();
  for (;;)
  {
    if (!spi_command(dev, NRF24_CMD_NOP, NULL, NULL, 0U, &status) || ((status & 0x80U) != 0U))
    {
      /* STATUS bit 7 always reads 0 on a working chip */
      NRF24_FlushTx(dev);
      return NRF24_ERR_SPI;
    }
    if ((status & (NRF24_STATUS_TX_DS | NRF24_STATUS_MAX_RT)) != 0U)
    {
      break;
    }
    if ((HAL_GetTick() - start) >= timeout_ms)
    {
      NRF24_FlushTx(dev);
      return NRF24_ERR_TIMEOUT;
    }
  }

  if (retries != NULL)
  {
    *retries = NRF24_ReadRegister(dev, NRF24_REG_OBSERVE_TX) & 0x0FU;  /* ARC_CNT */
  }
  NRF24_WriteRegister(dev, NRF24_REG_STATUS, NRF24_STATUS_TX_DS | NRF24_STATUS_MAX_RT);

  if ((status & NRF24_STATUS_TX_DS) != 0U)
  {
    return NRF24_OK;
  }
  NRF24_FlushTx(dev);  /* on MAX_RT the payload stays in the TX FIFO */
  return NRF24_ERR_MAX_RT;
}

bool NRF24_RxAvailable(nrf24_t *dev)
{
  uint8_t fifo = NRF24_ReadRegister(dev, NRF24_REG_FIFO_STATUS);
  if ((fifo & 0x80U) != 0U)
  {
    return false;  /* bit 7 is always 0: 0xFF means no answer from the chip */
  }
  return (fifo & NRF24_FIFO_RX_EMPTY) == 0U;
}

uint8_t NRF24_ReadPayload(nrf24_t *dev, void *buf, uint8_t len)
{
  uint8_t payload[NRF24_PAYLOAD_SIZE];
  uint8_t status = 0U;

  (void)spi_command(dev, NRF24_CMD_R_RX_PAYLOAD, NULL, payload, NRF24_PAYLOAD_SIZE, &status);
  NRF24_WriteRegister(dev, NRF24_REG_STATUS, NRF24_STATUS_RX_DR);

  if (buf != NULL)
  {
    memcpy(buf, payload, (len < NRF24_PAYLOAD_SIZE) ? len : NRF24_PAYLOAD_SIZE);
  }
  return (uint8_t)((status >> 1) & 0x07U);  /* RX_P_NO of the payload just read */
}

bool NRF24_IrqActive(const nrf24_t *dev)
{
  if (dev->irq_port == NULL)
  {
    return false;
  }
  return HAL_GPIO_ReadPin(dev->irq_port, dev->irq_pin) == GPIO_PIN_RESET;
}
