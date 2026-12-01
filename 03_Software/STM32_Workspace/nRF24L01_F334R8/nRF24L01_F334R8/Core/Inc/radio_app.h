/**
  ******************************************************************************
  * @file    radio_app.h
  * @brief   Two-way nRF24L01 link and UART chat bridge between two boards.
  *
  *          Both boards run the same code; only the node (A or B) differs.
  *          Each node listens (PRX) all the time and switches to PTX for a
  *          few milliseconds when it has something to send:
  *            - a heartbeat about once a second (link status, statistics),
  *            - the lines typed into its serial terminal (ST-LINK VCP).
  *          Lines received from the other board are printed on the terminal.
  *
  *          The UART must have an RX DMA channel in circular mode; reception
  *          then needs no interrupt code and no bytes are lost while the
  *          radio is busy.
  *
  *          This file is identical in both projects.
  ******************************************************************************
  */
#ifndef RADIO_APP_H
#define RADIO_APP_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"
#include "nrf24l01.h"

typedef enum
{
  RADIO_NODE_A = 0,   /* STM32F767ZIT */
  RADIO_NODE_B = 1    /* STM32F334R8  */
} radio_node_t;

/* Counters, handy to watch in the debugger's Live Expressions view. */
typedef struct
{
  nrf24_status_t init_status;
  uint32_t tx_ok;          /* packets ACKed by the peer                     */
  uint32_t tx_fail;        /* packets given up after all attempts           */
  uint32_t tx_retries;     /* hardware retransmits needed by ACKed packets  */
  uint32_t rx_ok;          /* packets received from the peer                */
  uint32_t rx_lost;        /* gaps in the peer's sequence numbers           */
  uint32_t rx_dup;         /* repeated packets (our ACK got lost)           */
  uint32_t peer_rx_seq;    /* our latest sequence number the peer confirmed */
  uint32_t chat_sent;      /* lines delivered to the peer                   */
  uint32_t chat_failed;    /* lines that could not be delivered             */
  uint32_t chat_received;  /* lines received from the peer                  */
} radio_stats_t;

extern radio_stats_t radio_stats;

void RadioApp_Init(SPI_HandleTypeDef *hspi, UART_HandleTypeDef *huart, radio_node_t node);
void RadioApp_Process(void);

#ifdef __cplusplus
}
#endif

#endif /* RADIO_APP_H */
