/*
 * DMR SMS PDU handling (ETSI TS 102 361-1 data PDUs, cleartext only).
 *
 * This module contains the hardware independent receive reassembly, text
 * decoding and transmit PDU builder.  It is shared by the HR-C6000 interrupt
 * path (dmrSmsRxFeed) and the main loop SMS engine/UI.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef _OPENGD77_DMR_SMS_PDU_H_
#define _OPENGD77_DMR_SMS_PDU_H_

#include <stdint.h>
#include <stdbool.h>

#define DMR_SMS_TEXT_MAX       140U  /* stored characters (incoming IP SMS can be long) */
#define DMR_SMS_COMPOSE_MAX     64U  /* on-radio compose limit, as documented */
#define DMR_SMS_PDU_MAX        352U  /* reassembly buffer (enough for 140 chars IP/TMS) */
#define DMR_SMS_QUICKTEXT_MAX   10
#define DMR_SMS_QUICKTEXT_TITLE 16

/* HR-C6000 slot data types (reg 0x51 bits 7..4) */
#define DMR_SMS_DT_DATA_HEADER   6
#define DMR_SMS_DT_RATE12_DATA   7
#define DMR_SMS_DT_RATE34_DATA   8

#define DMR_SMS_FMT_IP     0U
#define DMR_SMS_FMT_SHORT  1U
#define DMR_SMS_FMT_TYT    2U

/* Completed PDU description. */
typedef struct
{
	uint16_t len;        /* bytes in pdu[], CRC32 included */
	uint32_t src;
	uint32_t dst;
	uint8_t  group;      /* dst is a talkgroup */
	uint8_t  defined;    /* Defined / Raw Short Data */
	uint8_t  ddFormat;   /* DD format of short data */
	uint8_t  padBytes;   /* pad octets before the CRC32 */
} dmrSmsPduInfo_t;

/* Reassembly state for one incoming PDU.  Fed from the HR-C6000 ISR. */
typedef struct
{
	uint8_t  acc[DMR_SMS_PDU_MAX];   /* accumulated block payloads */
	uint8_t  pdu[DMR_SMS_PDU_MAX];   /* completed PDU, or kept failed copy */
	dmrSmsPduInfo_t info;            /* info of ready pdu[] */
	volatile uint8_t ready;          /* pdu[] ready for the main loop */
	volatile uint8_t ackReady;       /* ack[] owes a Response header */
	volatile uint8_t hold;           /* pdu[] lent to transmit */
	uint8_t  ack[12];

	/* PDU currently being received */
	uint32_t src;
	uint32_t dst;
	uint8_t  haveHeader;
	uint8_t  enc;                    /* encrypted header: drop without ACK */
	uint8_t  confirmed;
	uint8_t  group;
	uint8_t  defined;
	uint8_t  ddFormat;
	uint8_t  padBytes;
	uint8_t  respReq;
	uint8_t  hdrSeq;
	uint8_t  blkLen;
	uint8_t  count;

	/* Kept copy of the last incomplete PDU for retransmission merging */
	uint32_t altSrc;
	uint32_t altDst;
	uint8_t  altCount;
	uint8_t  altBlkLen;
	uint8_t  altHdr;

	/* Link-layer Response packet seen in the ISR (for ACK wait). */
	uint32_t responseSrc;
	uint8_t  responseNs;
	volatile uint8_t responseReady;
} dmrSmsRx_t;

typedef struct
{
	uint8_t  format;     /* DMR_SMS_FMT_* */
	uint16_t ipId;       /* IPv4 identification (IP format) */
	uint8_t  seq;        /* TMS / DMR format sequence */
} dmrSmsPduMeta_t;

void dmrSmsRxInit(dmrSmsRx_t *rx);
bool dmrSmsRxFeed(dmrSmsRx_t *rx, int dataType, const uint8_t *payload, uint32_t ourId);
void dmrSmsRxCallEnd(dmrSmsRx_t *rx);
bool dmrSmsPduForUs(const dmrSmsPduInfo_t *info, uint32_t ourId);
int  dmrSmsPduDecode(const uint8_t *pdu, const dmrSmsPduInfo_t *info, char *text, int textMax, dmrSmsPduMeta_t *meta);
bool dmrSmsRxTakeResponse(dmrSmsRx_t *rx, uint32_t *src, uint8_t *ns);

/* Transmit PDU builder: stock TYT/ETSI IP/UDP/TMS format, unconfirmed rate 1/2. */
#define DMR_SMS_TX_PREAMBLE    6U
#define DMR_SMS_TX_BLOCK_LEN   12U
#define DMR_SMS_TX_BURSTS_MAX  (DMR_SMS_TX_PREAMBLE + 1U + (DMR_SMS_PDU_MAX / DMR_SMS_TX_BLOCK_LEN))

int  dmrSmsTxBuild(uint8_t *pdu, int pduMax, uint8_t hdr[12], const char *text,
		uint32_t src, uint32_t dst, bool group, uint16_t ipId, uint8_t tmsSeq);
int  dmrSmsTxBuildEx(uint8_t *pdu, int pduMax, uint8_t hdr[12], const char *text,
		uint32_t src, uint32_t dst, bool group, bool requestAck,
		uint16_t ipId, uint8_t tmsSeq);
void dmrSmsTxPreamble(uint8_t out[12], uint32_t src, uint32_t dst, bool group, uint8_t following);

bool dmrSmsRxHold(dmrSmsRx_t *rx);
void dmrSmsRxRelease(dmrSmsRx_t *rx);

uint32_t dmrSmsCrc32(const uint8_t *pdu, int len);
void dmrSmsHdrCrc(const uint8_t *hdr10, uint8_t out2[2]);
char dmrSmsMapChar(uint32_t codepoint);

#endif /* _OPENGD77_DMR_SMS_PDU_H_ */
