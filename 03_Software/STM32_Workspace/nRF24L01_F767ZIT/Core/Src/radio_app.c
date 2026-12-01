/**
  ******************************************************************************
  * @file    radio_app.c
  * @brief   Two-way nRF24L01 link and UART chat bridge. See radio_app.h.
  *          This file is identical in both projects.
  ******************************************************************************
  */
#include "radio_app.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ---- Link settings: must match on both boards --------------------------- */
#define RADIO_CHANNEL        76U               /* 2476 MHz                    */
#define RADIO_DATARATE       NRF24_DR_1MBPS
#define RADIO_POWER          NRF24_PWR_0DBM
#define RADIO_RETR_COUNT     15U

/* ---- Application timing --------------------------------------------------- */
#define HB_PERIOD_MS         1000U  /* one heartbeat per second from each node */
#define HB_JITTER_MS         100U   /* random extra delay, avoids lock-step    */
#define TX_TIMEOUT_MS        50U    /* > 15 retransmits at 750 us              */
#define TX_MAX_ATTEMPTS      3U     /* app-level retries after MAX_RT          */
#define LINK_TIMEOUT_MS      3000U  /* no contact for this long = link lost    */
#define REINIT_PERIOD_MS     2000U  /* retry init while no module is found     */

/* ---- Console / chat --------------------------------------------------------- */
#define UART_RX_BUF_SIZE     512U   /* DMA ring: ~44 ms of input at 115200     */
#define CHAT_LINE_MAX        160U
#define CHAT_CHUNK_TEXT      21U    /* text bytes per radio packet             */

#define RADIO_MAGIC          0xA5U
#define PKT_HEARTBEAT        1U
#define PKT_CHAT             2U

typedef struct __attribute__((packed))
{
  uint8_t  magic;
  uint8_t  src;                   /* radio_node_t of the sender               */
  uint8_t  type;                  /* PKT_HEARTBEAT or PKT_CHAT                */
  uint8_t  attempt;               /* app-level attempt, 0 = first try         */
  uint32_t seq;                   /* sender's sequence number (all packets)   */
  union
  {
    struct __attribute__((packed))
    {
      uint32_t ack_seq;           /* last sequence the sender got from us     */
      uint32_t uptime_ms;
      uint8_t  unused[16];
    } hb;
    struct __attribute__((packed))
    {
      uint8_t  index;             /* chunk number within the line, from 0     */
      uint8_t  last;              /* 1 on the final chunk of the line         */
      uint8_t  len;               /* valid bytes in text                      */
      char     text[CHAT_CHUNK_TEXT];
    } chat;
  } u;
} radio_packet_t;

_Static_assert(sizeof(radio_packet_t) == NRF24_PAYLOAD_SIZE, "packet must fill one payload");

typedef struct
{
  const char *name;
  uint8_t     addr[NRF24_ADDR_WIDTH];
  uint8_t     retr_delay;  /* ARD; different per node so simultaneous senders drift apart */
} node_info_t;

static const node_info_t nodes[2] =
{
  [RADIO_NODE_A] = { "F767ZI", { 'N', 'O', 'D', 'E', 'A' }, 1U },  /* 500 us */
  [RADIO_NODE_B] = { "F334R8", { 'N', 'O', 'D', 'E', 'B' }, 2U },  /* 750 us */
};

radio_stats_t radio_stats;

/* Radio */
static nrf24_t      radio;
static radio_node_t self;
static radio_node_t peer;
static bool         radio_ready;
static uint32_t     last_init_ms;
static uint32_t     rng_state;

/* Transmit scheduler: one packet in flight at a time */
static radio_packet_t tx_pkt;
static bool           tx_busy;
static uint8_t        tx_attempt;
static uint32_t       tx_at_ms;
static uint32_t       tx_seq;
static uint32_t       next_hb_ms;

/* Receive bookkeeping */
static uint32_t rx_last_seq;
static bool     rx_seen;
static bool     link_up;
static uint32_t last_contact_ms;

/* Console */
static UART_HandleTypeDef *con_uart;
static uint8_t  uart_rx_buf[UART_RX_BUF_SIZE];
static uint16_t uart_rx_tail;
static bool     uart_rx_ok;
static uint8_t  esc_state;                  /* skips ANSI escape sequences (arrow keys) */
static bool     verbose;

static char     in_line[CHAT_LINE_MAX];     /* line being typed               */
static uint16_t in_len;
static char     out_line[CHAT_LINE_MAX];    /* line being sent                */
static uint16_t out_len;
static uint16_t out_pos;
static uint8_t  out_index;
static bool     out_busy;
static char     peer_line[CHAT_LINE_MAX + 1U];  /* line being received        */
static uint16_t peer_len;

/* ------------------------------------------------------------------------- */

static void uart_write(const void *data, uint16_t len)
{
  if ((con_uart != NULL) && (len > 0U))
  {
    (void)HAL_UART_Transmit(con_uart, (const uint8_t *)data, len, 100U);
  }
}

/* Print a message without mangling a line the user is in the middle of typing:
 * move below it, print, then show the unfinished input again. */
static void con_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void con_print(const char *fmt, ...)
{
  char buf[200];
  va_list ap;

  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n <= 0)
  {
    return;
  }
  if ((size_t)n >= sizeof(buf))
  {
    n = (int)sizeof(buf) - 1;
  }

  if (in_len > 0U)
  {
    uart_write("\r\n", 2U);
  }
  uart_write(buf, (uint16_t)n);
  uart_write(in_line, in_len);
}

static uint32_t rand_u32(void)
{
  rng_state = (rng_state * 1664525U) + 1013904223U;
  return rng_state >> 8;
}

static bool time_reached(uint32_t now, uint32_t when)
{
  return (int32_t)(now - when) >= 0;
}

static const char *status_text(nrf24_status_t st)
{
  switch (st)
  {
    case NRF24_OK:            return "OK";
    case NRF24_ERR_SPI:       return "SPI error";
    case NRF24_ERR_NOT_FOUND: return "module not responding";
    case NRF24_ERR_MAX_RT:    return "no ACK";
    case NRF24_ERR_TIMEOUT:   return "timeout";
    default:                  return "bad parameter";
  }
}

static void print_stats(void)
{
  con_print("* link %s | TX ok %lu fail %lu retransmits %lu | RX ok %lu lost %lu dup %lu"
            " | chat sent %lu failed %lu received %lu\r\n",
            link_up ? "up" : "down",
            (unsigned long)radio_stats.tx_ok, (unsigned long)radio_stats.tx_fail,
            (unsigned long)radio_stats.tx_retries, (unsigned long)radio_stats.rx_ok,
            (unsigned long)radio_stats.rx_lost, (unsigned long)radio_stats.rx_dup,
            (unsigned long)radio_stats.chat_sent, (unsigned long)radio_stats.chat_failed,
            (unsigned long)radio_stats.chat_received);
}

static void print_help(void)
{
  con_print("* Type a message and press Enter to send it to %s.\r\n"
            "* Commands: /s statistics, /v verbose radio log on/off, /h help\r\n",
            nodes[peer].name);
}

/* ---- Radio ---------------------------------------------------------------- */

static bool radio_setup(void)
{
  const nrf24_config_t cfg =
  {
    .channel    = RADIO_CHANNEL,
    .datarate   = RADIO_DATARATE,
    .power      = RADIO_POWER,
    .retr_delay = nodes[self].retr_delay,
    .retr_count = RADIO_RETR_COUNT,
  };

  nrf24_status_t st = NRF24_Init(&radio, &cfg);
  radio_stats.init_status = st;
  if (st != NRF24_OK)
  {
    /* What the chip answered tells a missing answer apart from a bad one.
     * A real STATUS has bit 7 = 0 and RX_P_NO = 111 (RX FIFO was just flushed);
     * a floating MISO line gives 0x00, 0xFF or random values. */
    uint8_t status  = NRF24_GetStatus(&radio);
    uint8_t aw      = NRF24_ReadRegister(&radio, NRF24_REG_SETUP_AW);
    bool    answers = ((status & 0x80U) == 0U) && ((status & 0x0EU) == 0x0EU);
    con_print("* nRF24L01 init failed: %s (STATUS=0x%02X SETUP_AW=0x%02X). %s Retrying...\r\n",
              status_text(st), status, aw,
              answers ? "The chip answers but settings do not stick: check MOSI and the 3.3 V supply."
                      : "No valid answer on MISO: check 3.3 V, GND, CSN, SCK and MISO.");
    return false;
  }

  NRF24_SetRxAddress(&radio, nodes[self].addr);
  NRF24_SetTxAddress(&radio, nodes[peer].addr);
  NRF24_StartListening(&radio);

  con_print("* nRF24L01 ready: CONFIG=0x%02X RF_CH=%u RF_SETUP=0x%02X SETUP_RETR=0x%02X\r\n",
            NRF24_ReadRegister(&radio, NRF24_REG_CONFIG),
            NRF24_ReadRegister(&radio, NRF24_REG_RF_CH),
            NRF24_ReadRegister(&radio, NRF24_REG_RF_SETUP),
            NRF24_ReadRegister(&radio, NRF24_REG_SETUP_RETR));
  return true;
}

static void mark_contact(uint32_t now)
{
  last_contact_ms = now;
  if (!link_up)
  {
    link_up = true;
    con_print("* link up with %s\r\n", nodes[peer].name);
  }
}

static void handle_packet(const radio_packet_t *pkt, uint32_t now)
{
  if ((pkt->magic != RADIO_MAGIC) || (pkt->src != (uint8_t)peer) ||
      ((pkt->type != PKT_HEARTBEAT) && (pkt->type != PKT_CHAT)))
  {
    if (verbose)
    {
      con_print("  RX: unknown packet ignored\r\n");
    }
    return;
  }

  mark_contact(now);

  if (rx_seen && (pkt->seq == rx_last_seq))
  {
    radio_stats.rx_dup++;  /* we got it before, only our ACK was lost */
    return;
  }
  if (rx_seen && (pkt->seq < rx_last_seq))
  {
    con_print("* %s restarted\r\n", nodes[peer].name);
  }
  else if (rx_seen && (pkt->seq > (rx_last_seq + 1U)))
  {
    radio_stats.rx_lost += pkt->seq - rx_last_seq - 1U;
  }
  rx_seen     = true;
  rx_last_seq = pkt->seq;
  radio_stats.rx_ok++;

  if (pkt->type == PKT_HEARTBEAT)
  {
    radio_stats.peer_rx_seq = pkt->u.hb.ack_seq;
    if (verbose)
    {
      con_print("  RX #%lu heartbeat (it has our #%lu, up %lu s)\r\n",
                (unsigned long)pkt->seq, (unsigned long)pkt->u.hb.ack_seq,
                (unsigned long)(pkt->u.hb.uptime_ms / 1000U));
    }
    return;
  }

  /* Chat chunk: collect the line, print it when the last chunk arrives. */
  if (pkt->u.chat.index == 0U)
  {
    peer_len = 0U;
  }
  uint16_t n = pkt->u.chat.len;
  if (n > CHAT_CHUNK_TEXT)
  {
    n = CHAT_CHUNK_TEXT;
  }
  if (n > (CHAT_LINE_MAX - peer_len))
  {
    n = (uint16_t)(CHAT_LINE_MAX - peer_len);
  }
  memcpy(&peer_line[peer_len], pkt->u.chat.text, n);
  peer_len = (uint16_t)(peer_len + n);

  if (verbose)
  {
    con_print("  RX #%lu chat chunk %u (%u bytes)\r\n",
              (unsigned long)pkt->seq, pkt->u.chat.index, pkt->u.chat.len);
  }
  if (pkt->u.chat.last != 0U)
  {
    peer_line[peer_len] = '\0';
    radio_stats.chat_received++;
    con_print("%s> %s\r\n", nodes[peer].name, peer_line);
    peer_len = 0U;
  }
}

static void radio_receive(uint32_t now)
{
  for (uint8_t i = 0U; (i < 3U) && NRF24_RxAvailable(&radio); i++)  /* RX FIFO is 3 deep */
  {
    radio_packet_t pkt;
    (void)NRF24_ReadPayload(&radio, &pkt, sizeof(pkt));
    handle_packet(&pkt, now);
  }
}

/* Prepare the next packet: a pending chat chunk first, otherwise a heartbeat. */
static bool tx_prepare(uint32_t now)
{
  memset(&tx_pkt, 0, sizeof(tx_pkt));
  tx_pkt.magic = RADIO_MAGIC;
  tx_pkt.src   = (uint8_t)self;

  if (out_busy)
  {
    uint16_t n = (uint16_t)(out_len - out_pos);
    if (n > CHAT_CHUNK_TEXT)
    {
      n = CHAT_CHUNK_TEXT;
    }
    tx_pkt.type         = PKT_CHAT;
    tx_pkt.u.chat.index = out_index;
    tx_pkt.u.chat.len   = (uint8_t)n;
    tx_pkt.u.chat.last  = ((out_pos + n) >= out_len) ? 1U : 0U;
    memcpy(tx_pkt.u.chat.text, &out_line[out_pos], n);
  }
  else if (time_reached(now, next_hb_ms))
  {
    tx_pkt.type = PKT_HEARTBEAT;
  }
  else
  {
    return false;
  }

  tx_pkt.seq = ++tx_seq;
  tx_attempt = 0U;
  tx_at_ms   = now;
  return true;
}

static void tx_finished(uint32_t now, bool ok)
{
  tx_busy = false;

  if (tx_pkt.type == PKT_HEARTBEAT)
  {
    next_hb_ms = now + HB_PERIOD_MS + (rand_u32() % HB_JITTER_MS);
    return;
  }

  if (!ok)
  {
    out_busy = false;
    radio_stats.chat_failed++;
    con_print("* message not delivered: no answer from %s\r\n", nodes[peer].name);
    return;
  }

  out_pos = (uint16_t)(out_pos + tx_pkt.u.chat.len);
  out_index++;
  if (out_pos >= out_len)
  {
    out_busy = false;
    radio_stats.chat_sent++;
    /* Every chunk was ACKed by the peer's radio. The PC app waits for this line. */
    con_print("* delivered to %s\r\n", nodes[peer].name);
  }
}

static void radio_transmit(uint32_t now)
{
  uint8_t retries = 0U;

  if (!tx_busy)
  {
    tx_busy = tx_prepare(now);
    if (!tx_busy)
    {
      return;
    }
  }
  if (!time_reached(now, tx_at_ms))
  {
    return;
  }

  tx_pkt.attempt = tx_attempt;
  if (tx_pkt.type == PKT_HEARTBEAT)
  {
    tx_pkt.u.hb.ack_seq   = rx_last_seq;
    tx_pkt.u.hb.uptime_ms = now;
  }

  nrf24_status_t st = NRF24_Transmit(&radio, &tx_pkt, sizeof(tx_pkt), TX_TIMEOUT_MS, &retries);
  NRF24_StartListening(&radio);  /* back to RX right away */

  if (st == NRF24_OK)
  {
    radio_stats.tx_ok++;
    radio_stats.tx_retries += retries;
    if (verbose)
    {
      con_print("  TX #%lu %s ACK (retransmits %u)\r\n", (unsigned long)tx_pkt.seq,
                (tx_pkt.type == PKT_HEARTBEAT) ? "heartbeat" : "chat", retries);
    }
    mark_contact(now);
    tx_finished(now, true);
  }
  else if (st == NRF24_ERR_MAX_RT)
  {
    tx_attempt++;
    if (verbose)
    {
      con_print("  TX #%lu no ACK (attempt %u)\r\n", (unsigned long)tx_pkt.seq, tx_attempt);
    }
    if (tx_attempt < TX_MAX_ATTEMPTS)
    {
      /* Probably both nodes were sending at once; back off a random time. */
      tx_at_ms = now + 5U + (rand_u32() % 30U);
    }
    else
    {
      radio_stats.tx_fail++;
      tx_finished(now, false);
    }
  }
  else
  {
    radio_stats.tx_fail++;
    con_print("* TX error: %s, re-initialising the radio\r\n", status_text(st));
    tx_finished(now, false);
    radio_ready  = false;
    last_init_ms = now;
  }
}

/* ---- Console ---------------------------------------------------------------- */

static void submit_line(void)
{
  char cmd[4] = {0};
  uint16_t len = in_len;

  in_len = 0U;  /* the line is no longer "being typed" */

  if ((in_line[0] == '/') && (len <= 3U))
  {
    memcpy(cmd, in_line, len);
    if (strcmp(cmd, "/s") == 0)
    {
      print_stats();
      return;
    }
    if (strcmp(cmd, "/v") == 0)
    {
      verbose = !verbose;
      con_print("* verbose radio log %s\r\n", verbose ? "on" : "off");
      return;
    }
    if ((strcmp(cmd, "/h") == 0) || (strcmp(cmd, "/?") == 0))
    {
      print_help();
      return;
    }
  }

  if (!radio_ready)
  {
    con_print("* radio not ready, message dropped\r\n");
    return;
  }
  if (out_busy)
  {
    con_print("* still sending the previous message, try again\r\n");
    return;
  }

  memcpy(out_line, in_line, len);
  out_len   = len;
  out_pos   = 0U;
  out_index = 0U;
  out_busy  = true;
}

static void console_char(uint8_t c)
{
  /* Drop ANSI escape sequences: ESC [ ... final byte (0x40..0x7E). */
  if (esc_state == 1U)
  {
    esc_state = (c == (uint8_t)'[') ? 2U : 0U;
    return;
  }
  if (esc_state == 2U)
  {
    if ((c >= 0x40U) && (c <= 0x7EU))
    {
      esc_state = 0U;
    }
    return;
  }
  if (c == 0x1BU)
  {
    esc_state = 1U;
    return;
  }

  if ((c == (uint8_t)'\r') || (c == (uint8_t)'\n'))
  {
    if (in_len > 0U)  /* also swallows the \n of a \r\n pair */
    {
      uart_write("\r\n", 2U);
      submit_line();
    }
    return;
  }

  if ((c == 0x08U) || (c == 0x7FU))  /* Backspace / DEL */
  {
    if (in_len > 0U)
    {
      /* remove a whole UTF-8 character (ç, ş, ğ ... are 2 bytes) */
      do
      {
        in_len--;
      } while ((in_len > 0U) && (((uint8_t)in_line[in_len] & 0xC0U) == 0x80U));
      uart_write("\b \b", 3U);
    }
    return;
  }

  if ((c < 0x20U) || (in_len >= CHAT_LINE_MAX))
  {
    return;  /* other control characters, or the line is full */
  }

  in_line[in_len++] = (char)c;
  uart_write(&c, 1U);  /* local echo */
}

static void console_poll(void)
{
  if (!uart_rx_ok)
  {
    return;
  }

  /* The DMA writes the ring in circular mode; its counter tells where it is. */
  uint16_t head = (uint16_t)(UART_RX_BUF_SIZE - __HAL_DMA_GET_COUNTER(con_uart->hdmarx));
  if (head >= UART_RX_BUF_SIZE)
  {
    head = 0U;
  }
  while (uart_rx_tail != head)
  {
    console_char(uart_rx_buf[uart_rx_tail]);
    uart_rx_tail = (uint16_t)((uart_rx_tail + 1U) % UART_RX_BUF_SIZE);
  }
}

/* ---- Public ------------------------------------------------------------------ */

void RadioApp_Init(SPI_HandleTypeDef *hspi, UART_HandleTypeDef *huart, radio_node_t node)
{
  memset(&radio_stats, 0, sizeof(radio_stats));

  radio.hspi     = hspi;
  radio.ce_port  = CE_GPIO_Port;
  radio.ce_pin   = CE_Pin;
  radio.csn_port = CSN_GPIO_Port;
  radio.csn_pin  = CSN_Pin;
  radio.irq_port = IRQ_GPIO_Port;
  radio.irq_pin  = IRQ_Pin;

  con_uart  = huart;
  self      = node;
  peer      = (node == RADIO_NODE_A) ? RADIO_NODE_B : RADIO_NODE_A;
  rng_state = HAL_GetUIDw0() ^ HAL_GetUIDw1() ^ HAL_GetUIDw2() ^ ((uint32_t)node * 0x9E3779B9U);

  con_print("\r\n=== nRF24L01 chat: %s <-> %s ===\r\n", nodes[self].name, nodes[peer].name);

  uart_rx_ok = (huart != NULL) && (huart->hdmarx != NULL) &&
               (HAL_UART_Receive_DMA(huart, uart_rx_buf, UART_RX_BUF_SIZE) == HAL_OK);
  if (!uart_rx_ok)
  {
    con_print("* UART RX DMA is not set up, typing is disabled\r\n");
  }

  uint32_t now = HAL_GetTick();
  radio_ready  = radio_setup();
  last_init_ms = now;
  next_hb_ms   = now + 500U + ((uint32_t)node * 250U);  /* start the nodes out of phase */
  print_help();
}

void RadioApp_Process(void)
{
  uint32_t now = HAL_GetTick();

  console_poll();

  if (!radio_ready)
  {
    if ((now - last_init_ms) >= REINIT_PERIOD_MS)
    {
      last_init_ms = now;
      radio_ready  = radio_setup();
    }
    return;
  }

  radio_receive(now);
  radio_transmit(now);

  if (link_up && ((now - last_contact_ms) > LINK_TIMEOUT_MS))
  {
    link_up = false;
    con_print("* link lost with %s\r\n", nodes[peer].name);
  }
}
