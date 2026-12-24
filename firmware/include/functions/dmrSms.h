/*
 * DMR SMS engine for the GD-77 build.
 *
 * Receive path: HR-C6000 ISR hands CRC-valid data bursts to dmrSmsIsrBurst(),
 * the main loop decodes and stores messages in a two-sector SPI flash ring.
 * Transmit path: dmrSmsSend() builds a cleartext IP/UDP/TMS PDU and keys a
 * DMR data call; the HR-C6000 timeslot ISR asks dmrSmsIsrTxNext() for each
 * bust.  Link-layer ACKs are generated in the ISR and sent by HR-C6000.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef _OPENGD77_DMR_SMS_H_
#define _OPENGD77_DMR_SMS_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "functions/dmrSmsPdu.h"

/* SPI flash layout: 0x90000..0x91FFF inbox/sent ring, 0x92000..0x92FFF quick texts. */
#define DMR_SMS_FLASH_ADDRESS       0x00090000U
#define DMR_SMS_FLASH_SIZE          (8U * 1024U)
#define DMR_SMS_SLOTS               32U
#define DMR_SMS_QUICKTEXT_FLASH     0x00092000U

#define DMR_SMS_FLAG_LIVE           0x01U  /* cleared when deleted */
#define DMR_SMS_FLAG_UNREAD         0x02U  /* cleared when opened */
#define DMR_SMS_FLAG_GROUP          0x04U  /* dst is a talkgroup */
#define DMR_SMS_FLAG_OUTGOING       0x08U  /* sent message (else inbox) */
#define DMR_SMS_FLAG_UNSENT         0x10U  /* outgoing not confirmed as sent */

#define DMR_SMS_IS_OUTGOING(m)      (((m)->flags & DMR_SMS_FLAG_OUTGOING) != 0U)

typedef struct
{
	uint32_t seq;
	uint32_t src;
	uint32_t dst;
	uint8_t  flags;
	uint8_t  len;
	char     text[DMR_SMS_TEXT_MAX + 1];
} dmrSmsMessage_t;

/* Main loop */
void dmrSmsInit(void);
void dmrSmsTick(void);
int  dmrSmsGetCount(bool outgoing);
bool dmrSmsGet(bool outgoing, int indexFromNewest, dmrSmsMessage_t *msg);
void dmrSmsMarkRead(uint32_t seq);
bool dmrSmsDeleteIndex(bool outgoing, int indexFromNewest);
bool dmrSmsDeleteSeq(uint32_t seq);
int  dmrSmsUnreadCount(void);
uint32_t dmrSmsSerial(void);
void dmrSmsPeerName(uint32_t id, bool group, char *buf, size_t size);

/* Quick texts (10 fixed slots, 0..9). */
bool dmrSmsQuickTextGet(int slot, char *title, size_t titleSize, char *text, size_t textSize);
bool dmrSmsQuickTextSave(int slot, const char *title, const char *text);
void dmrSmsQuickTextDelete(int slot);
int  dmrSmsQuickTextFirstFree(void);

/* Transmit API. */
typedef enum
{
	DMR_SMS_TX_OK = 0,
	DMR_SMS_TX_SENDING,
	DMR_SMS_TX_NOT_DMR,
	DMR_SMS_TX_RX_ONLY,
	DMR_SMS_TX_OUT_OF_BAND,
	DMR_SMS_TX_NO_ID,
	DMR_SMS_TX_BUSY,
	DMR_SMS_TX_BAD_TEXT,
	DMR_SMS_TX_NO_REPEATER,
	DMR_SMS_TX_TIMEOUT,
	DMR_SMS_TX_NO_ACK
} dmrSmsTxResult_t;

dmrSmsTxResult_t dmrSmsSend(const char *text, uint32_t dst, bool group);
dmrSmsTxResult_t dmrSmsTxResult(void);
bool dmrSmsTxBusy(void);

/* HR-C6000 timeslot ISR transmit interface. */
bool dmrSmsIsrTxActive(void);
bool dmrSmsIsrTxNext(uint8_t *slotType, uint8_t payload[12]);

/* HR-C6000 receive ISR interface. */
void dmrSmsIsrBurst(int dataType, const uint8_t *payload);
void dmrSmsIsrCallEnd(void);
bool dmrSmsIsrAckTake(uint8_t out[12]);

#endif /* _OPENGD77_DMR_SMS_H_ */
