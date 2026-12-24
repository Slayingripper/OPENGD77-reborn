/*
 * FM APRS (Bell 202 AFSK 1200/300 baud, AX.25 UI, APRS messages) for GD-77.
 *
 * Transmit uses the AT1846S tone generator switched by FTM1; receive uses
 * the HR-C6000 FM path captured over I2S. No GPS is used: position comes
 * from fixed coordinates entered in the APRS settings menu.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef _OPENGD77_APRS_H_
#define _OPENGD77_APRS_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* APRS paths (settings.aprs.pathMode). */
#define APRS_PATH_DIRECT        0U
#define APRS_PATH_WIDE1         1U
#define APRS_PATH_WIDE1_WIDE2   2U
#define APRS_PATH_WIDE2         3U

/* Message flags. */
#define APRS_MSG_FLAG_LIVE      0x01U
#define APRS_MSG_FLAG_UNREAD    0x02U
#define APRS_MSG_FLAG_OUTGOING  0x04U
#define APRS_MSG_FLAG_ACKED     0x08U
#define APRS_MSG_FLAG_REJECTED  0x10U
#define APRS_MSG_FLAG_UNSENT    0x20U

#define APRS_RX_HISTORY_MAX     8U
#define APRS_RX_LINE_MAX        128U

typedef enum
{
	APRS_TX_OK = 0,
	APRS_TX_SENDING,
	APRS_TX_BUSY,
	APRS_TX_NOT_ANALOG,
	APRS_TX_RX_ONLY,
	APRS_TX_OUT_OF_BAND,
	APRS_TX_NO_CALL,
	APRS_TX_NO_POS,
	APRS_TX_BAD_DEST,
	APRS_TX_BAD_TEXT,
	APRS_TX_FAILED
} aprsTxResult_t;

typedef struct
{
	uint32_t seq;
	uint8_t  flags;
	uint8_t  len;
	char     peer[10];       // CALL or CALL-SSID
	char     msgId[6];       // APRS message id (without '{')
	char     text[65];
} aprsMessage_t;

typedef struct
{
	char     src[10];
	char     dst[10];
	char     line[APRS_RX_LINE_MAX];
	int32_t  latE6;
	int32_t  lonE6;
	uint8_t  flags;          // bit0: position valid, bit1: message
} aprsRxRecord_t;

/* Engine life cycle and main-loop tick. */
void aprsInit(void);
void aprsTick(void);
void aprsAbort(void);
bool aprsIsTransmitting(void);
aprsTxResult_t aprsTxResult(void);

/* Callsign / coordinate helpers. */
bool aprsCallsignValid(const char *call);
void aprsFormatCall(const char *call, uint8_t ssid, char *out, size_t outSize);
bool aprsParseCall(const char *text, char *call, uint8_t *ssid);
void aprsFormatCoord(int32_t valueE6, bool isLongitude, char *out, size_t outSize);
bool aprsParseCoord(const char *s, int32_t *outE6);

/* Transmit API. */
aprsTxResult_t aprsSendBeacon(void);
aprsTxResult_t aprsSendMessage(const char *peer, const char *text);

/* Message store (SPI flash ring, newest first). */
int  aprsMsgGetCount(bool outgoing);
bool aprsMsgGet(bool outgoing, int indexFromNewest, aprsMessage_t *msg);
void aprsMsgMarkRead(uint32_t seq);
bool aprsMsgDeleteSeq(uint32_t seq);
bool aprsMsgDeleteIndex(bool outgoing, int indexFromNewest);
int  aprsMsgUnreadCount(void);
uint32_t aprsMsgSerial(void);

/* Received frame history / monitor. */
uint32_t aprsRxHistoryCount(void);
const aprsRxRecord_t *aprsRxHistoryGet(uint32_t indexFromNewest); // 0 = newest
void aprsRxHistoryClear(void);
uint32_t aprsRxHistorySerial(void);

/* Called by the RX decoder in main-loop context. */
void aprsHandleReceivedFrame(const uint8_t *frame, uint16_t len);

/* TX debug/state used by the emulator and diagnostics. */
extern volatile uint8_t  aprsTxActive;
extern volatile uint8_t  aprsTxKind;
extern volatile uint8_t  aprsTxBusy;
extern volatile uint16_t aprsTxBitIndex;
extern volatile uint16_t aprsTxBitCount;
extern volatile uint8_t  aprsTxLastLevel;
extern volatile uint32_t aprsTxToneChanges;

#endif /* _OPENGD77_APRS_H_ */
