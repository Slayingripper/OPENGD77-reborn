/*
 * FM APRS engine for GD-77 (no GPS): AX.25 UI frames, Bell 202 AFSK transmit
 * through the AT1846S tone generator, APRS beacon/message building, message
 * store in SPI flash, and incoming frame decoding/storage.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <string.h>
#include <stdio.h>
#include "functions/aprs.h"
#include "functions/aprsRx.h"
#include "functions/settings.h"
#include "functions/trx.h"
#include "functions/sound.h"
#include "functions/ticks.h"
#include "functions/codeplug.h"
#include "functions/rxPowerSaving.h"
#include "functions/voicePrompts.h"
#include "hardware/AT1846S.h"
#include "hardware/HR-C6000.h"
#include "hardware/SPI_Flash.h"
#include "interfaces/clockManager.h"
#include "fsl_ftm.h"
#include "user_interface/menuSystem.h"
#include "user_interface/uiGlobals.h"
#include "user_interface/uiLocalisation.h"
#include "user_interface/uiUtilities.h"

/* ----------------------------------------------------------------------------------------- */
/* Message storage in SPI flash: 2 sectors, 32 x 256-byte slots, newest-wins ring.            */
/* ----------------------------------------------------------------------------------------- */
#define APRS_MSG_FLASH_ADDRESS  0x00094000U
#define APRS_PAGE_SIZE          256U
#define APRS_SECTOR_SIZE        4096U
#define APRS_SLOTS              32U
#define APRS_SLOTS_PER_SECTOR   16U
#define APRS_REC_MAGIC          0x314D5250UL /* "PRM1" */
#define APRS_EMPTY_WORD         0xFFFFFFFFUL

#define APRS_MAX_PATHS          4U

typedef struct __attribute__((packed))
{
	uint32_t magic;
	uint32_t seq;
	uint8_t  flags;
	uint8_t  len;
	char     peer[10];
	char     msgId[6];
} aprsMsgHeader_t;

typedef struct __attribute__((packed))
{
	aprsMsgHeader_t h;
	char            text[APRS_TEXT_MAX + 1U];
} aprsMsgRecord_t;

static uint8_t  msgPage[APRS_PAGE_SIZE];
static bool     msgInitialised;
static uint8_t  msgOrder[APRS_SLOTS];
static uint8_t  msgSlotFlags[APRS_SLOTS];
static uint8_t  msgCount;
static uint8_t  msgHead;
static uint32_t msgNextSeq;
static uint32_t msgSerial;

static uint32_t slotAddress(uint32_t slot)
{
	return APRS_MSG_FLASH_ADDRESS + (slot * APRS_PAGE_SIZE);
}

static bool msgHeaderValid(const aprsMsgHeader_t *h)
{
	return ((h->magic == APRS_REC_MAGIC) && (h->len <= APRS_TEXT_MAX));
}

static void scanMessages(void)
{
	aprsMsgHeader_t h;
	uint32_t seqs[APRS_SLOTS];
	uint8_t valid[APRS_SLOTS];
	uint32_t newestSeq = 0U;
	int newest = -1;

	for (uint32_t slot = 0U; slot < APRS_SLOTS; slot++)
	{
		seqs[slot] = 0U;
		valid[slot] = 0U;
		msgSlotFlags[slot] = 0U;
		SPI_Flash_read(slotAddress(slot), (uint8_t *)&h, sizeof(h));
		if (msgHeaderValid(&h))
		{
			valid[slot] = 1U;
			seqs[slot] = h.seq;
			msgSlotFlags[slot] = h.flags;
			if ((newest < 0) || (h.seq > newestSeq))
			{
				newestSeq = h.seq;
				newest = (int)slot;
			}
		}
	}
	msgCount = 0U;
	for (uint32_t slot = 0U; slot < APRS_SLOTS; slot++)
	{
		if ((valid[slot] == 0U) || ((msgSlotFlags[slot] & APRS_MSG_FLAG_LIVE) == 0U))
		{
			continue;
		}
		uint32_t pos = msgCount;
		while ((pos > 0U) && (seqs[msgOrder[pos - 1U]] < seqs[slot]))
		{
			msgOrder[pos] = msgOrder[pos - 1U];
			pos--;
		}
		msgOrder[pos] = (uint8_t)slot;
		msgCount++;
	}
	if (newest < 0)
	{
		msgHead = 0U;
		msgNextSeq = 1U;
	}
	else
	{
		msgHead = (uint8_t)((newest + 1) % APRS_SLOTS);
		msgNextSeq = newestSeq + 1U;
	}
	msgInitialised = true;
}

static void ensureMsgInit(void)
{
	if (msgInitialised == false)
	{
		scanMessages();
	}
}

static uint32_t storeMessage(const char *peer, uint8_t flags, const char *msgId,
		const char *text, int len)
{
	aprsMsgRecord_t *rec = (aprsMsgRecord_t *)msgPage;
	uint32_t addr;
	uint32_t word;
	uint32_t seq;

	ensureMsgInit();
	if ((len < 0) || (len > (int)APRS_TEXT_MAX))
	{
		len = (int)APRS_TEXT_MAX;
	}
	addr = slotAddress(msgHead);
	SPI_Flash_read(addr, (uint8_t *)&word, sizeof(word));
	if (((msgHead % APRS_SLOTS_PER_SECTOR) == 0U) || (word != APRS_EMPTY_WORD))
	{
		SPI_Flash_eraseSector(addr & ~(APRS_SECTOR_SIZE - 1U));
	}
	memset(msgPage, 0xFF, sizeof(msgPage));
	seq = msgNextSeq++;
	rec->h.magic = APRS_REC_MAGIC;
	rec->h.seq = seq;
	rec->h.flags = flags;
	rec->h.len = (uint8_t)len;
	memset(rec->h.peer, 0, sizeof(rec->h.peer));
	memset(rec->h.msgId, 0, sizeof(rec->h.msgId));
	if (peer != NULL)
	{
		snprintf(rec->h.peer, sizeof(rec->h.peer), "%.9s", peer);
	}
	if (msgId != NULL)
	{
		snprintf(rec->h.msgId, sizeof(rec->h.msgId), "%.5s", msgId);
	}
	memset(rec->text, 0, sizeof(rec->text));
	if ((text != NULL) && (len > 0))
	{
		memcpy(rec->text, text, (size_t)len);
	}
	SPI_Flash_writePage(addr, msgPage);
	scanMessages();
	msgSerial++;
	return seq;
}

static int findSlotBySeq(uint32_t seq)
{
	aprsMsgHeader_t h;

	for (uint32_t slot = 0U; slot < APRS_SLOTS; slot++)
	{
		SPI_Flash_read(slotAddress(slot), (uint8_t *)&h, sizeof(h));
		if (msgHeaderValid(&h) && (h.seq == seq) && ((h.flags & APRS_MSG_FLAG_LIVE) != 0U))
		{
			return (int)slot;
		}
	}
	return -1;
}

static uint8_t msgSector[APRS_SECTOR_SIZE];

static void updateFlagsBySeq(uint32_t seq, uint8_t setBits, uint8_t clearBits)
{
	int slot = findSlotBySeq(seq);
	aprsMsgRecord_t *rec = (aprsMsgRecord_t *)msgPage;
	uint32_t addr;

	if (slot < 0)
	{
		return;
	}
	addr = slotAddress((uint32_t)slot);
	if (setBits == 0U)
	{
		// Clearing flag bits is a plain NOR page program (only 1 -> 0).
		SPI_Flash_read(addr, msgPage, sizeof(msgPage));
		if (msgHeaderValid(&rec->h))
		{
			rec->h.flags &= (uint8_t)~clearBits;
			SPI_Flash_writePage(addr, msgPage);
			scanMessages();
			msgSerial++;
		}
		return;
	}
	// NOR cells can only be cleared by programming: setting ACKED/REJECTED needs
	// a read-modify-erase-rewrite of the 4 KiB sector holding the record.
	uint32_t sectorBase = addr & ~(APRS_SECTOR_SIZE - 1U);
	uint32_t slotInSector = (addr - sectorBase) / APRS_PAGE_SIZE;
	SPI_Flash_read(sectorBase, msgSector, APRS_SECTOR_SIZE);
	aprsMsgHeader_t *h = (aprsMsgHeader_t *)&msgSector[slotInSector * APRS_PAGE_SIZE];
	if ((h->magic == APRS_REC_MAGIC) && (h->seq == seq) && ((h->flags & APRS_MSG_FLAG_LIVE) != 0U))
	{
		h->flags |= setBits;
		h->flags &= (uint8_t)~clearBits;
		SPI_Flash_eraseSector(sectorBase);
		for (uint32_t i = 0U; i < APRS_SLOTS_PER_SECTOR; i++)
		{
			SPI_Flash_writePage(sectorBase + (i * APRS_PAGE_SIZE), &msgSector[i * APRS_PAGE_SIZE]);
		}
		scanMessages();
		msgSerial++;
	}
}

int aprsMsgGetCount(bool outgoing)
{
	ensureMsgInit();
	int count = 0;

	for (uint32_t i = 0U; i < msgCount; i++)
	{
		uint8_t flags = msgSlotFlags[msgOrder[i]];
		if (((flags & APRS_MSG_FLAG_OUTGOING) != 0U) == outgoing)
		{
			count++;
		}
	}
	return count;
}

bool aprsMsgGet(bool outgoing, int indexFromNewest, aprsMessage_t *msg)
{
	aprsMsgRecord_t rec;
	int seen = 0;

	ensureMsgInit();
	if ((indexFromNewest < 0) || (msg == NULL))
	{
		return false;
	}
	for (uint32_t i = 0U; i < msgCount; i++)
	{
		uint8_t slot = msgOrder[i];
		if (((msgSlotFlags[slot] & APRS_MSG_FLAG_OUTGOING) != 0U) != outgoing)
		{
			continue;
		}
		if (seen == indexFromNewest)
		{
			SPI_Flash_read(slotAddress(slot), (uint8_t *)&rec, sizeof(rec));
			if (msgHeaderValid(&rec.h) == false)
			{
				return false;
			}
			msg->seq = rec.h.seq;
			msg->flags = rec.h.flags;
			msg->len = rec.h.len;
			memcpy(msg->peer, rec.h.peer, sizeof(msg->peer));
			msg->peer[sizeof(msg->peer) - 1U] = 0;
			memcpy(msg->msgId, rec.h.msgId, sizeof(msg->msgId));
			msg->msgId[sizeof(msg->msgId) - 1U] = 0;
			memcpy(msg->text, rec.text, rec.h.len);
			msg->text[rec.h.len] = 0;
			return true;
		}
		seen++;
	}
	return false;
}

void aprsMsgMarkRead(uint32_t seq)
{
	ensureMsgInit();
	updateFlagsBySeq(seq, 0U, APRS_MSG_FLAG_UNREAD);
}

bool aprsMsgDeleteSeq(uint32_t seq)
{
	ensureMsgInit();
	if (findSlotBySeq(seq) < 0)
	{
		return false;
	}
	updateFlagsBySeq(seq, 0U, APRS_MSG_FLAG_LIVE);
	return true;
}

bool aprsMsgDeleteIndex(bool outgoing, int indexFromNewest)
{
	aprsMessage_t msg;

	if (aprsMsgGet(outgoing, indexFromNewest, &msg))
	{
		return aprsMsgDeleteSeq(msg.seq);
	}
	return false;
}

int aprsMsgUnreadCount(void)
{
	ensureMsgInit();
	int count = 0;

	for (uint32_t i = 0U; i < msgCount; i++)
	{
		uint8_t flags = msgSlotFlags[msgOrder[i]];
		if (((flags & APRS_MSG_FLAG_OUTGOING) == 0U) && ((flags & APRS_MSG_FLAG_UNREAD) != 0U))
		{
			count++;
		}
	}
	return count;
}

uint32_t aprsMsgSerial(void)
{
	ensureMsgInit();
	return msgSerial;
}

/* ----------------------------------------------------------------------------------------- */
/* Callsign / coordinate helpers                                                              */
/* ----------------------------------------------------------------------------------------- */
static bool isAlnumUpper(char c)
{
	return (((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9')));
}

static char upperChar(char c)
{
	if ((c >= 'a') && (c <= 'z'))
	{
		return (char)(c - ('a' - 'A'));
	}
	return c;
}

bool aprsCallsignValid(const char *call)
{
	int len = 0;
	bool hasLetter = false;

	if (call == NULL)
	{
		return false;
	}
	while ((call[len] != 0) && (len <= (int)APRS_CALL_MAX))
	{
		char c = upperChar(call[len]);
		if (isAlnumUpper(c) == false)
		{
			return false;
		}
		if ((c >= 'A') && (c <= 'Z'))
		{
			hasLetter = true;
		}
		len++;
	}
	return ((len >= 3) && (len <= (int)APRS_CALL_MAX) && hasLetter);
}

void aprsFormatCall(const char *call, uint8_t ssid, char *out, size_t outSize)
{
	int n = 0;

	if ((out == NULL) || (outSize == 0U))
	{
		return;
	}
	if (call == NULL)
	{
		call = "";
	}
	while ((call[n] != 0) && (n < (int)APRS_CALL_MAX) && ((size_t)(n + 1) < outSize))
	{
		out[n] = upperChar(call[n]);
		n++;
	}
	if ((ssid <= 15U) && (ssid != 0U) && ((size_t)(n + 4) <= outSize))
	{
		out[n++] = '-';
		if (ssid >= 10U)
		{
			out[n++] = '1';
			ssid = (uint8_t)(ssid - 10U);
		}
		out[n++] = (char)('0' + ssid);
	}
	out[n] = 0;
}

bool aprsParseCall(const char *text, char *call, uint8_t *ssid)
{
	char buf[16];
	int len = 0;
	int ss = 0;
	int i;

	if ((text == NULL) || (call == NULL) || (ssid == NULL))
	{
		return false;
	}
	const char *p = text;
	while (*p == ' ')
	{
		p++;
	}
	len = 0;
	while ((*p != 0) && (*p != ' ') && (len < (int)sizeof(buf) - 1))
	{
		buf[len++] = upperChar(*p++);
	}
	while ((*p == ' '))
	{
		p++;
	}
	if (*p != 0)
	{
		return false;
	}
	buf[len] = 0;
	if (len == 0)
	{
		return false;
	}
	char *dash = strchr(buf, '-');
	if (dash != NULL)
	{
		*dash = 0;
		const char *s = dash + 1;
		if ((*s < '0') || (*s > '9'))
		{
			return false;
		}
		while (*s != 0)
		{
			if ((*s < '0') || (*s > '9'))
			{
				return false;
			}
			ss = (ss * 10) + (*s - '0');
			if (ss > 15)
			{
				return false;
			}
			s++;
		}
	}
	for (i = 0; buf[i] != 0; i++)
	{
		if (isAlnumUpper(buf[i]) == false)
		{
			return false;
		}
	}
	if ((i < 1) || (i > (int)APRS_CALL_MAX))
	{
		return false;
	}
	strcpy(call, buf);
	*ssid = (uint8_t)ss;
	return true;
}

void aprsFormatCoord(int32_t valueE6, bool isLongitude, char *out, size_t outSize)
{
	char hemi = (char)(isLongitude ? ((valueE6 < 0) ? 'W' : 'E') : ((valueE6 < 0) ? 'S' : 'N'));
	uint32_t a = (uint32_t)((valueE6 < 0) ? -valueE6 : valueE6);
	uint32_t deg = a / 1000000U;
	uint32_t rem = a % 1000000U;
	uint32_t min100 = (uint32_t)(((uint64_t)rem * 6000ULL + 500000ULL) / 1000000ULL);

	if (min100 >= 6000U)
	{
		deg++;
		min100 -= 6000U;
	}
	if (isLongitude)
	{
		snprintf(out, outSize, "%03u%02u.%02u%c", (unsigned)deg, (unsigned)(min100 / 100U),
				(unsigned)(min100 % 100U), hemi);
	}
	else
	{
		snprintf(out, outSize, "%02u%02u.%02u%c", (unsigned)deg, (unsigned)(min100 / 100U),
				(unsigned)(min100 % 100U), hemi);
	}
}

bool aprsParseCoord(const char *s, int32_t *outE6)
{
	int len, degDigits, i;
	int deg = 0, min = 0, frac = 0;
	bool lon;

	if ((s == NULL) || (outE6 == NULL))
	{
		return false;
	}
	len = (int)strlen(s);
	while ((len > 0) && (s[len - 1] == ' '))
	{
		len--;
	}
	if ((len != 8) && (len != 9))
	{
		return false;
	}
	char h = upperChar(s[len - 1]);
	if ((h != 'N') && (h != 'S') && (h != 'E') && (h != 'W'))
	{
		return false;
	}
	lon = ((h == 'E') || (h == 'W'));
	degDigits = len - 6; // ddmm.mmH -> 2, dddmm.mmH -> 3
	if (((lon && (degDigits != 3)) || (!lon && (degDigits != 2))) || (s[degDigits + 2] != '.'))
	{
		return false;
	}
	for (i = 0; i < len - 1; i++)
	{
		if (i == (degDigits + 2))
		{
			continue;
		}
		if ((s[i] < '0') || (s[i] > '9'))
		{
			return false;
		}
	}
	for (i = 0; i < degDigits; i++)
	{
		deg = deg * 10 + (s[i] - '0');
	}
	for (i = 0; i < 2; i++)
	{
		min = min * 10 + (s[degDigits + i] - '0');
	}
	for (i = 0; i < 2; i++)
	{
		frac = frac * 10 + (s[degDigits + 3 + i] - '0');
	}
	if ((min >= 60) || (deg > (lon ? 180 : 90)) || ((deg == (lon ? 180 : 90)) && ((min > 0) || (frac > 0))))
	{
		return false;
	}
	int32_t e6 = (int32_t)((int64_t)deg * 1000000LL +
			(((int64_t)(min * 100 + frac) * 1000000LL + 3000LL) / 6000LL));
	if ((h == 'S') || (h == 'W'))
	{
		e6 = -e6;
	}
	*outE6 = e6;
	return true;
}

/* ----------------------------------------------------------------------------------------- */
/* AX.25 frame building and AFSK transmit                                                     */
/* ----------------------------------------------------------------------------------------- */
#define APRS_TX_KIND_BEACON 1U
#define APRS_TX_KIND_MSG    2U
#define APRS_TX_KIND_ACK    3U

#define APRS_TX_DELAY_MS    100U
#define APRS_TX_TAIL_MS     60U
#define APRS_RAW_MAX        160U
#define APRS_BITS_MAX       384U

static uint8_t  rawFrame[APRS_RAW_MAX];
static uint8_t  txBits[APRS_BITS_MAX];
static uint16_t txBitBuildPos;
static uint8_t  txNrzi;
static uint8_t  txOnes;
static bool     txBitOverflow;

volatile uint8_t  aprsTxActive = 0U;
volatile uint8_t  aprsTxKind = 0U;
volatile uint8_t  aprsTxBusy = 0U;
volatile uint16_t aprsTxBitIndex = 0U;
volatile uint16_t aprsTxBitCount = 0U;
volatile uint8_t  aprsTxLastLevel = 0U;
volatile uint32_t aprsTxToneChanges = 0U;

enum { TXS_IDLE = 0, TXS_DELAY, TXS_SEND, TXS_TAIL };
static volatile uint8_t txState = TXS_IDLE;
static volatile uint8_t txIsrDone = 0U;
static uint8_t txResultLocal = APRS_TX_OK;
static uint32_t txPhaseMs;
static bool txUse300;
static uint16_t txLastTone;
static bool pendingOut;
static uint32_t pendingOutSeq;
static uint8_t nextMsgId = 1U;
static uint32_t autoBeaconNextMs;
static bool autoBeaconScheduled;

typedef struct
{
	uint32_t hash;
	uint32_t whenMs;
} rxDedupEntry_t;
static rxDedupEntry_t rxDedup[4];
static uint8_t rxDedupNext;

typedef struct
{
	char    peer[10];
	char    msgId[6];
	uint32_t dueMs;
} ackPending_t;
#define APRS_ACK_QUEUE_LEN 4U
static ackPending_t ackQueue[APRS_ACK_QUEUE_LEN];
static uint8_t ackQueueCount;

static uint16_t crc16X25(const uint8_t *data, int len)
{
	uint16_t crc = 0xFFFFU;

	for (int i = 0; i < len; i++)
	{
		crc ^= data[i];
		for (int b = 0; b < 8; b++)
		{
			crc = (uint16_t)((crc & 1U) ? ((crc >> 1) ^ 0x8408U) : (crc >> 1));
		}
	}
	return crc;
}

static void putAddress(uint8_t *p, const char *call, uint8_t ssid, bool last)
{
	for (int i = 0; i < 6; i++)
	{
		char c = (call[i] != 0) ? upperChar(call[i]) : ' ';
		if (c == 0)
		{
			c = ' ';
		}
		p[i] = (uint8_t)(c << 1);
	}
	p[6] = (uint8_t)(0x60U | ((ssid & 0x0FU) << 1) | (last ? 1U : 0U));
}

static void txBitBuild(uint8_t level)
{
	if ((txBitBuildPos >> 3) >= (APRS_BITS_MAX - 4U))
	{
		txBitOverflow = true;
		return;
	}
	if (level != 0U)
	{
		txBits[txBitBuildPos >> 3] |= (uint8_t)(1U << (txBitBuildPos & 7U));
	}
	txBitBuildPos++;
}

static void txEnqueueFlag(void)
{
	for (int i = 0; i < 8; i++)
	{
		uint8_t b = (uint8_t)((0x7EU >> i) & 1U);
		if (b != 0U)
		{
			txBitBuild(txNrzi);
		}
		else
		{
			txNrzi ^= 1U;
			txBitBuild(txNrzi);
		}
	}
	txOnes = 0U;
}

static void txEnqueueDataByte(uint8_t data)
{
	for (int i = 0; i < 8; i++)
	{
		uint8_t b = (uint8_t)((data >> i) & 1U);
		if (b != 0U)
		{
			txBitBuild(txNrzi);
			txOnes++;
			if (txOnes == 5U)
			{
				txNrzi ^= 1U;
				txBitBuild(txNrzi);
				txOnes = 0U;
			}
		}
		else
		{
			txNrzi ^= 1U;
			txBitBuild(txNrzi);
			txOnes = 0U;
		}
	}
}

static void buildPathAddresses(int *pos, uint8_t pathMode)
{
	static const char * const paths[3][2] = {
		{ NULL, NULL },              /* direct */
		{ "WIDE1", NULL },           /* WIDE1-1 */
		{ "WIDE1", "WIDE2" }         /* WIDE1-1,WIDE2-1 */
	};
	uint8_t count = 0U;
	const char *p0 = NULL, *p1 = NULL;
	uint8_t s0 = 1U, s1 = 1U;

	switch (pathMode)
	{
		case APRS_PATH_WIDE1:       p0 = paths[1][0]; s0 = 1U; count = 1U; break;
		case APRS_PATH_WIDE1_WIDE2: p0 = paths[2][0]; s0 = 1U; p1 = paths[2][1]; s1 = 1U; count = 2U; break;
		case APRS_PATH_WIDE2:       p0 = "WIDE2"; s0 = 1U; count = 1U; break;
		default: break;
	}
	for (uint8_t i = 0U; i < count; i++)
	{
		const char *name = (i == 0U) ? p0 : p1;
		uint8_t ssid = (i == 0U) ? s0 : s1;
		putAddress(&rawFrame[*pos], name, ssid, (i == (uint8_t)(count - 1U)));
		*pos += 7;
	}
}

static bool buildFrame(const char *srcCall, uint8_t srcSsid, const char *info, uint16_t infoLen)
{
	int pos = 0;
	uint16_t fcs;
	uint8_t pathMode = nonVolatileSettings.aprs.pathMode;
	bool hasPath;
	uint8_t pathCount;

	if ((infoLen == 0U) || (infoLen > 96U))
	{
		return false;
	}
	pathCount = (pathMode == APRS_PATH_WIDE1_WIDE2) ? 2U : ((pathMode == APRS_PATH_DIRECT) ? 0U : 1U);
	hasPath = (pathCount > 0U);

	putAddress(&rawFrame[pos], "APRS", 0U, false);
	pos += 7;
	putAddress(&rawFrame[pos], srcCall, srcSsid, !hasPath);
	pos += 7;
	if (hasPath)
	{
		// buildPathAddresses sets the extension bit on the final path address.
		buildPathAddresses(&pos, pathMode);
	}
	rawFrame[pos++] = 0x03U; /* UI frame */
	rawFrame[pos++] = 0xF0U; /* no layer 3 protocol */
	if ((pos + (int)infoLen + 2) > (int)sizeof(rawFrame))
	{
		return false;
	}
	memcpy(&rawFrame[pos], info, infoLen);
	pos += infoLen;
	fcs = crc16X25(rawFrame, pos);
	rawFrame[pos++] = (uint8_t)((~fcs) & 0xFFU);
	rawFrame[pos++] = (uint8_t)(((~fcs) >> 8) & 0xFFU);

	txBitBuildPos = 0U;
	txNrzi = 0U;
	txOnes = 0U;
	txBitOverflow = false;
	memset(txBits, 0, sizeof(txBits));
	for (int i = 0; i < 16; i++)
	{
		txEnqueueFlag();
	}
	for (int i = 0; i < pos; i++)
	{
		txEnqueueDataByte(rawFrame[i]);
	}
	for (int i = 0; i < 4; i++)
	{
		txEnqueueFlag();
	}
	if (txBitOverflow || (txBitBuildPos < 16U))
	{
		return false;
	}
	aprsTxBitCount = txBitBuildPos;
	return true;
}

static void txWriteTone(uint16_t hz)
{
	uint16_t val = (uint16_t)(hz * 10U);
	AT1846SWriteReg2byte(0x35, (uint8_t)((val >> 8) & 0xFFU), (uint8_t)(val & 0xFFU));
	aprsTxToneChanges++;
}

void FTM1_IRQHandler(void)
{
	FTM_ClearStatusFlags(FTM1, kFTM_TimeOverflowFlag);
	if ((aprsTxActive != 0U) && (txState == TXS_SEND))
	{
		if (aprsTxBitIndex >= aprsTxBitCount)
		{
			FTM_StopTimer(FTM1);
			FTM_DisableInterrupts(FTM1, kFTM_TimeOverflowInterruptEnable);
			NVIC_DisableIRQ(FTM1_IRQn);
			txIsrDone = 1U;
		}
		else
		{
			uint8_t level = (uint8_t)((txBits[aprsTxBitIndex >> 3] >> (aprsTxBitIndex & 7U)) & 1U);
			aprsTxBitIndex++;
			aprsTxLastLevel = level;
			uint16_t tone = txUse300 ? (uint16_t)(level ? 1800U : 1600U)
					: (uint16_t)(level ? 2200U : 1200U);
			if (tone != txLastTone)
			{
				txLastTone = tone;
				txWriteTone(tone);
			}
		}
	}
	else
	{
		FTM_StopTimer(FTM1);
		FTM_DisableInterrupts(FTM1, kFTM_TimeOverflowInterruptEnable);
		NVIC_DisableIRQ(FTM1_IRQn);
	}
	__DSB();
}

static void txStartBits(void)
{
	ftm_config_t ftmInfo;
	uint32_t timerClock;
	uint32_t period;

	FTM_GetDefaultConfig(&ftmInfo);
	ftmInfo.prescale = kFTM_Prescale_Divide_4;
	FTM_Init(FTM1, &ftmInfo);
	timerClock = CLOCK_GetFreq(kCLOCK_BusClk) / 4U;
	period = timerClock / (txUse300 ? 300U : 1200U);
	if (period < 2U)
	{
		period = 2U;
	}
	FTM_SetTimerPeriod(FTM1, period - 1U);
	FTM_ClearStatusFlags(FTM1, kFTM_TimeOverflowFlag);
	NVIC_ClearPendingIRQ(FTM1_IRQn);
	FTM_EnableInterrupts(FTM1, kFTM_TimeOverflowInterruptEnable);
	NVIC_EnableIRQ(FTM1_IRQn);

	txIsrDone = 0U;
	aprsTxBitIndex = 0U;
	txLastTone = 0U;
	// Emit the first bit immediately, then let the FTM1 interrupt emit the rest.
	if (aprsTxBitCount > 0U)
	{
		uint8_t level = (uint8_t)(txBits[0] & 1U);
		aprsTxBitIndex = 1U;
		aprsTxLastLevel = level;
		uint16_t tone = txUse300 ? (uint16_t)(level ? 1800U : 1600U)
				: (uint16_t)(level ? 2200U : 1200U);
		txLastTone = tone;
		txWriteTone(tone);
	}
	FTM_StartTimer(FTM1, kFTM_SystemClock);
}

static aprsTxResult_t txPrecheck(bool needPosition)
{
	if (trxGetMode() != RADIO_MODE_ANALOG)
	{
		return APRS_TX_NOT_ANALOG;
	}
	if ((currentChannelData == NULL) || ((currentChannelData->flag4 & 0x04U) != 0U) ||
			(currentChannelData->txFreq == 0U))
	{
		return APRS_TX_RX_ONLY;
	}
	if ((nonVolatileSettings.txFreqLimited != BAND_LIMITS_NONE) &&
			(trxCheckFrequencyInAmateurBand(currentChannelData->txFreq) == false))
	{
		return APRS_TX_OUT_OF_BAND;
	}
	if (aprsCallsignValid(nonVolatileSettings.aprs.callsign) == false)
	{
		return APRS_TX_NO_CALL;
	}
	if (needPosition && ((nonVolatileSettings.aprs.flags & APRS_FLAG_POS_VALID) == 0U))
	{
		return APRS_TX_NO_POS;
	}
	if ((txState != TXS_IDLE) || (aprsTxActive != 0U) || trxTransmissionEnabled || trxIsTransmitting ||
			(settingsUsbMode == USB_MODE_HOTSPOT) || uiDataGlobal.Scan.active ||
			uiVFOModeIsScanning() || uiChannelModeIsScanning() ||
			(menuSystemGetCurrentMenuNumber() == UI_TX_SCREEN))
	{
		return APRS_TX_BUSY;
	}
	return APRS_TX_OK;
}

static aprsTxResult_t startBuiltFrame(uint8_t kind, bool use300, uint32_t now)
{
	aprsRxCaptureStop();
	rxPowerSavingSetState(ECOPHASE_POWERSAVE_INACTIVE);
	disableAudioAmp(AUDIO_AMP_MODE_RF);
	aprsTxKind = kind;
	txUse300 = use300;
	txState = TXS_DELAY;
	txPhaseMs = now;
	aprsTxActive = 1U;
	aprsTxBusy = 1U;
	txResultLocal = APRS_TX_SENDING;
	txIsrDone = 0U;
	aprsTxBitIndex = 0U;
	aprsTxLastLevel = 0U;
	txLastTone = 0U;
	txWriteTone(use300 ? 1600U : 1200U);
	// Key the transmitter and select the AT1846S tone1 generator path.
	trxEnableTransmission();
	trxSetTone1(use300 ? 1600 : 1200);
	trxSelectVoiceChannel(AT1846_VOICE_CHANNEL_TONE1);
	return APRS_TX_OK;
}

static void finishTx(bool success)
{
	FTM_StopTimer(FTM1);
	FTM_DisableInterrupts(FTM1, kFTM_TimeOverflowInterruptEnable);
	NVIC_DisableIRQ(FTM1_IRQn);
	NVIC_ClearPendingIRQ(FTM1_IRQn);
	trxSelectVoiceChannel(AT1846_VOICE_CHANNEL_MIC);
	trxTransmissionEnabled = false;
	LEDs_PinWrite(GPIO_LEDred, Pin_LEDred, 0);
	trxActivateRx();
	trxIsTransmitting = false;
	if (pendingOut)
	{
		if (success)
		{
			updateFlagsBySeq(pendingOutSeq, 0U, APRS_MSG_FLAG_UNSENT);
		}
		else
		{
			aprsMsgDeleteSeq(pendingOutSeq);
		}
		pendingOut = false;
	}
	txState = TXS_IDLE;
	aprsTxActive = 0U;
	aprsTxBusy = 0U;
	aprsTxKind = 0U;
	txResultLocal = success ? APRS_TX_OK : APRS_TX_FAILED;
}

void aprsAbort(void)
{
	if (aprsTxActive != 0U)
	{
		finishTx(false);
	}
}

bool aprsIsTransmitting(void)
{
	return (aprsTxActive != 0U);
}

aprsTxResult_t aprsTxResult(void)
{
	return (aprsTxResult_t)txResultLocal;
}

aprsTxResult_t aprsSendBeacon(void)
{
	aprsTxResult_t r;
	char lat[12], lon[12], info[96];
	int infoLen;
	uint32_t now = fw_millis();

	r = txPrecheck(true);
	if (r != APRS_TX_OK)
	{
		txResultLocal = (uint8_t)r;
		return r;
	}
	aprsFormatCoord(nonVolatileSettings.aprs.latE6, false, lat, sizeof(lat));
	aprsFormatCoord(nonVolatileSettings.aprs.lonE6, true, lon, sizeof(lon));
	infoLen = snprintf(info, sizeof(info), "!%s/%s%c%.*s", lat, lon,
			(char)nonVolatileSettings.aprs.symbol, (int)APRS_COMMENT_MAX,
			nonVolatileSettings.aprs.comment);
	if ((infoLen <= 0) || (infoLen >= (int)sizeof(info)))
	{
		return APRS_TX_BAD_TEXT;
	}
	if (buildFrame(nonVolatileSettings.aprs.callsign, nonVolatileSettings.aprs.ssid,
			info, (uint16_t)infoLen) == false)
	{
		return APRS_TX_FAILED;
	}
	r = startBuiltFrame(APRS_TX_KIND_BEACON,
			(nonVolatileSettings.aprs.flags & APRS_FLAG_BAUD300) != 0U, now);
	if (r != APRS_TX_OK)
	{
		txResultLocal = (uint8_t)r;
	}
	return r;
}

aprsTxResult_t aprsSendMessage(const char *peer, const char *text)
{
	aprsTxResult_t r;
	char peerCall[7];
	uint8_t peerSsid;
	char info[96];
	int textLen;
	int infoLen;
	char id[6];
	uint32_t now = fw_millis();

	r = txPrecheck(false);
	if (r != APRS_TX_OK)
	{
		txResultLocal = (uint8_t)r;
		return r;
	}
	if (aprsParseCall(peer, peerCall, &peerSsid) == false)
	{
		return APRS_TX_BAD_DEST;
	}
	textLen = (text != NULL) ? (int)strlen(text) : 0;
	if ((textLen <= 0) || (textLen > (int)APRS_TEXT_MAX))
	{
		return APRS_TX_BAD_TEXT;
	}
	for (int i = 0; i < textLen; i++)
	{
		uint8_t c = (uint8_t)text[i];
		if ((c < 0x20U) || (c > 0x7EU))
		{
			return APRS_TX_BAD_TEXT;
		}
	}
	snprintf(id, sizeof(id), "%02u", (unsigned)nextMsgId);
	snprintf(info, sizeof(info), ":%-9.9s:%.*s{%s", peer, textLen, text, id);
	infoLen = (int)strlen(info);
	if ((infoLen <= 0) || (infoLen >= (int)sizeof(info)))
	{
		return APRS_TX_BAD_TEXT;
	}
	if (buildFrame(nonVolatileSettings.aprs.callsign, nonVolatileSettings.aprs.ssid,
			info, (uint16_t)infoLen) == false)
	{
		return APRS_TX_FAILED;
	}
	pendingOutSeq = storeMessage(peer, APRS_MSG_FLAG_LIVE | APRS_MSG_FLAG_OUTGOING |
			APRS_MSG_FLAG_UNSENT, id, text, textLen);
	pendingOut = true;
	r = startBuiltFrame(APRS_TX_KIND_MSG,
			(nonVolatileSettings.aprs.flags & APRS_FLAG_BAUD300) != 0U, now);
	if (r != APRS_TX_OK)
	{
		pendingOut = false;
		aprsMsgDeleteSeq(pendingOutSeq);
		txResultLocal = (uint8_t)r;
		return r;
	}
	nextMsgId = (uint8_t)((nextMsgId >= 99U) ? 1U : (nextMsgId + 1U));
	return r;
}

static aprsTxResult_t sendAck(const char *peer, const char *id)
{
	char info[32];
	int infoLen;
	aprsTxResult_t r;
	uint32_t now = fw_millis();

	r = txPrecheck(false);
	if (r != APRS_TX_OK)
	{
		return r;
	}
	snprintf(info, sizeof(info), ":%-9.9s:ack%.5s", peer, id);
	infoLen = (int)strlen(info);
	if (buildFrame(nonVolatileSettings.aprs.callsign, nonVolatileSettings.aprs.ssid,
			info, (uint16_t)infoLen) == false)
	{
		return APRS_TX_FAILED;
	}
	return startBuiltFrame(APRS_TX_KIND_ACK, false, now);
}

/* ----------------------------------------------------------------------------------------- */
/* Received frame history / AX.25 + APRS parsing                                              */
/* ----------------------------------------------------------------------------------------- */
static aprsRxRecord_t rxHistory[APRS_RX_HISTORY_MAX];
static uint8_t rxHistoryCount;
static uint32_t rxHistorySerial;

static void historyPush(const aprsRxRecord_t *rec)
{
	if (rxHistoryCount < APRS_RX_HISTORY_MAX)
	{
		rxHistoryCount++;
	}
	for (int i = (int)rxHistoryCount - 1; i > 0; i--)
	{
		rxHistory[i] = rxHistory[i - 1];
	}
	rxHistory[0] = *rec;
	rxHistorySerial++;
}

uint32_t aprsRxHistoryCount(void)
{
	return rxHistoryCount;
}

const aprsRxRecord_t *aprsRxHistoryGet(uint32_t indexFromNewest)
{
	if (indexFromNewest >= rxHistoryCount)
	{
		return NULL;
	}
	return &rxHistory[indexFromNewest];
}

void aprsRxHistoryClear(void)
{
	rxHistoryCount = 0U;
	rxHistorySerial++;
}

uint32_t aprsRxHistorySerial(void)
{
	return rxHistorySerial;
}

static void makeCallFromAddress(const uint8_t *a, char *out, size_t outSize, bool *repeated)
{
	int n = 0;
	int len = 6;

	while ((len > 0) && ((a[len - 1] >> 1) == ' '))
	{
		len--;
	}
	for (int i = 0; i < len; i++)
	{
		char c = (char)(a[i] >> 1);
		if ((c < 0x20) || (c > 0x7E))
		{
			c = '?';
		}
		if ((size_t)(n + 1) < outSize)
		{
			out[n++] = c;
		}
	}
	uint8_t ssid = (uint8_t)((a[6] >> 1) & 0x0FU);
	if ((ssid != 0U) && ((size_t)(n + 4) <= outSize))
	{
		out[n++] = '-';
		if (ssid >= 10U)
		{
			out[n++] = '1';
			ssid = (uint8_t)(ssid - 10U);
		}
		out[n++] = (char)('0' + ssid);
	}
	out[n] = 0;
	if (repeated != NULL)
	{
		*repeated = ((a[6] & 0x80U) != 0U);
	}
}

static bool isPrintable(uint8_t c)
{
	return ((c >= 0x20U) && (c <= 0x7EU));
}

static void lineAppendChar(char *line, size_t size, int *pos, char c)
{
	if ((size_t)(*pos + 1) < size)
	{
		line[(*pos)++] = c;
	}
}

static void lineAppendStr(char *line, size_t size, int *pos, const char *s)
{
	while (*s != 0)
	{
		lineAppendChar(line, size, pos, *s++);
	}
}

static bool ownAddressMatches(const char *addressee)
{
	char call[7];
	uint8_t ssid;

	if (aprsParseCall(addressee, call, &ssid) == false)
	{
		return false;
	}
	return ((strcmp(call, nonVolatileSettings.aprs.callsign) == 0) &&
			((ssid == nonVolatileSettings.aprs.ssid) ||
					((nonVolatileSettings.aprs.ssid == 0U) && (ssid == 0U))));
}

static bool parsePosition(const uint8_t *q, uint16_t len, int32_t *latE6, int32_t *lonE6)
{
	uint16_t off;
	if (len < 1U)
	{
		return false;
	}
	if ((q[0] == '!') || (q[0] == '='))
	{
		off = 1U;
	}
	else if ((q[0] == '/') || (q[0] == '@'))
	{
		off = 8U;
	}
	else
	{
		return false;
	}
	if ((len >= (uint16_t)(off + 19U)) && (q[off + 4U] == '.') && (q[off + 14U] == '.') &&
			((q[off + 7U] == 'N') || (q[off + 7U] == 'S')) &&
			((q[off + 17U] == 'E') || (q[off + 17U] == 'W')))
	{
		int latDeg = (q[off] - '0') * 10 + (q[off + 1U] - '0');
		int latMin100 = ((q[off + 2U] - '0') * 10 + (q[off + 3U] - '0')) * 100 +
				(q[off + 5U] - '0') * 10 + (q[off + 6U] - '0');
		int lonDeg = (q[off + 9U] - '0') * 100 + (q[off + 10U] - '0') * 10 + (q[off + 11U] - '0');
		int lonMin100 = ((q[off + 12U] - '0') * 10 + (q[off + 13U] - '0')) * 100 +
				(q[off + 15U] - '0') * 10 + (q[off + 16U] - '0');

		for (uint16_t i = 0U; i < 19U; i++)
		{
			if ((i == 4U) || (i == 7U) || (i == 8U) || (i == 14U) || (i == 17U) || (i == 18U))
			{
				continue;
			}
			if ((q[off + i] < '0') || (q[off + i] > '9'))
			{
				return false;
			}
		}
		if ((latDeg > 90) || (lonDeg > 180) || (latMin100 >= 6000) || (lonMin100 >= 6000))
		{
			return false;
		}
		int32_t lat = (int32_t)((int64_t)latDeg * 1000000LL +
				(((int64_t)latMin100 * 1000000LL + 3000LL) / 6000LL));
		int32_t lon = (int32_t)((int64_t)lonDeg * 1000000LL +
				(((int64_t)lonMin100 * 1000000LL + 3000LL) / 6000LL));
		if (q[off + 7U] == 'S')
		{
			lat = -lat;
		}
		if (q[off + 17U] == 'W')
		{
			lon = -lon;
		}
		*latE6 = lat;
		*lonE6 = lon;
		return true;
	}
	// Compressed position: table char, 4 base-91 latitude digits, 4 base-91 longitude digits.
	if ((len >= (uint16_t)(off + 10U)) &&
			((q[off] == '/') || (q[off] == '\\') ||
					((q[off] >= 'A') && (q[off] <= 'Z')) || ((q[off] >= 'a') && (q[off] <= 'j'))))
	{
		uint64_t y = 0, x = 0;
		for (int i = 1; i <= 4; i++)
		{
			uint8_t c = q[off + i];
			if ((c < '!') || (c > '{'))
			{
				return false;
			}
			y = (y * 91ULL) + (uint64_t)(c - 33U);
		}
		for (int i = 5; i <= 8; i++)
		{
			uint8_t c = q[off + i];
			if ((c < '!') || (c > '{'))
			{
				return false;
			}
			x = (x * 91ULL) + (uint64_t)(c - 33U);
		}
		if ((y > (380926ULL * 90ULL)) || (x > (190463ULL * 180ULL)))
		{
			return false;
		}
		*latE6 = 90000000 - (int32_t)((y * 1000000ULL + 190463ULL) / 380926ULL);
		*lonE6 = (int32_t)((x * 1000000ULL + 95131ULL) / 190463ULL) - 180000000;
		return true;
	}
	return false;
}

static bool strEqualCI(const char *a, const char *b)
{
	while ((*a != 0) && (*b != 0))
	{
		if (upperChar(*a) != upperChar(*b))
		{
			return false;
		}
		a++;
		b++;
	}
	return (*a == *b);
}

static void handleIncomingAck(const char *peer, const char *id, bool rejected)
{
	aprsMessage_t msg;
	int count = aprsMsgGetCount(true);

	for (int i = 0; i < count; i++)
	{
		if (aprsMsgGet(true, i, &msg) == false)
		{
			break;
		}
		if ((msg.flags & APRS_MSG_FLAG_ACKED) != 0U)
		{
			continue;
		}
		if (strEqualCI(msg.peer, peer) == false)
		{
			continue;
		}
		if ((id[0] != 0) && (strncmp(msg.msgId, id, 5) != 0))
		{
			continue;
		}
		updateFlagsBySeq(msg.seq, rejected ? APRS_MSG_FLAG_REJECTED : APRS_MSG_FLAG_ACKED, 0U);
		break;
	}
}

static void aprsNotifyIncoming(const char *peer, const char *text)
{
	char note[MESSAGEBOX_MESSAGE_LEN_MAX];
	int currentMenu;

	snprintf(note, sizeof(note), "APRS %.10s\n%.16s", peer, text);
	soundSetMelody(MELODY_PRIVATE_CALL);
	currentMenu = menuSystemGetCurrentMenuNumber();
	if ((currentMenu == UI_VFO_MODE) || (currentMenu == UI_CHANNEL_MODE))
	{
		snprintf(uiDataGlobal.MessageBox.message, sizeof(uiDataGlobal.MessageBox.message), "%s", note);
		uiDataGlobal.MessageBox.type = MESSAGEBOX_TYPE_INFO;
		uiDataGlobal.MessageBox.decoration = MESSAGEBOX_DECORATION_NONE;
		uiDataGlobal.MessageBox.buttons = MESSAGEBOX_BUTTONS_DISMISS;
		uiDataGlobal.MessageBox.validatorCallback = NULL;
		menuSystemPushNewMenu(UI_MESSAGE_BOX);
	}
}

void aprsHandleReceivedFrame(const uint8_t *frame, uint16_t len)
{
	aprsRxRecord_t rec;
	char dst[10], src[10], path[APRS_MAX_PATHS][11];
	uint8_t pathCount = 0U;
	uint16_t pos = 0U;
	bool last = false;
	uint8_t ctrl = 0, pid = 0;
	int linePos = 0;
	const uint8_t *info;
	uint16_t infoLen;
	bool uiFrame = false;
	int32_t latE6 = 0, lonE6 = 0;
	bool hasPos = false;
	uint32_t now = fw_millis();
	uint32_t hash = 2166136261UL;

	memset(&rec, 0, sizeof(rec));
	if (len < 18U)
	{
		return;
	}
	// Parse AX.25 addresses.
	uint32_t addrCount = 0;
	while ((last == false) && ((pos + 7U) <= len) && (addrCount < 10U))
	{
		const uint8_t *a = &frame[pos];
		last = ((a[6] & 0x01U) != 0U);
		if (addrCount == 0U)
		{
			makeCallFromAddress(a, dst, sizeof(dst), NULL);
		}
		else if (addrCount == 1U)
		{
			makeCallFromAddress(a, src, sizeof(src), NULL);
		}
		else if (pathCount < APRS_MAX_PATHS)
		{
			bool repeated = false;
			makeCallFromAddress(a, path[pathCount], sizeof(path[pathCount]), &repeated);
			if (repeated && (strlen(path[pathCount]) + 1U < sizeof(path[pathCount])))
			{
				strcat(path[pathCount], "*");
			}
			pathCount++;
		}
		addrCount++;
		pos += 7U;
	}
	if ((last == false) || (addrCount < 2U) || (pos >= len))
	{
		return;
	}
	ctrl = frame[pos++];
	if (pos < len)
	{
		pid = frame[pos++];
	}
	uiFrame = ((ctrl == 0x03U) && (pid == 0xF0U));
	info = &frame[pos];
	infoLen = (uint16_t)(len - pos);

	// Build a TNC2 text line for the monitor (newest first history).
	snprintf(rec.src, sizeof(rec.src), "%s", src);
	snprintf(rec.dst, sizeof(rec.dst), "%s", dst);
	lineAppendStr(rec.line, sizeof(rec.line), &linePos, rec.src);
	lineAppendChar(rec.line, sizeof(rec.line), &linePos, '>');
	lineAppendStr(rec.line, sizeof(rec.line), &linePos, rec.dst);
	for (uint8_t i = 0; i < pathCount; i++)
	{
		lineAppendChar(rec.line, sizeof(rec.line), &linePos, ',');
		lineAppendStr(rec.line, sizeof(rec.line), &linePos, path[i]);
	}
	lineAppendChar(rec.line, sizeof(rec.line), &linePos, ':');
	for (uint16_t i = 0; i < infoLen; i++)
	{
		lineAppendChar(rec.line, sizeof(rec.line), &linePos,
				isPrintable(info[i]) ? (char)info[i] : '.');
	}
	rec.line[linePos] = 0;

	// Unwind third-party frames (IGate -> RF), up to 3 levels.
	const uint8_t *inner = info;
	uint16_t innerLen = infoLen;
	char innerSrc[10];
	snprintf(innerSrc, sizeof(innerSrc), "%s", src);
	for (int level = 0; (level < 3) && (innerLen > 0U) && (inner[0] == '}'); level++)
	{
		uint16_t gt = 1U, colon = 1U;
		while ((gt < innerLen) && (inner[gt] != '>') && (inner[gt] != ':'))
		{
			gt++;
		}
		while ((colon < innerLen) && (inner[colon] != ':'))
		{
			colon++;
		}
		if ((gt <= 1U) || (gt > 9U) || (gt >= innerLen) || (inner[gt] != '>') || (colon >= innerLen))
		{
			break;
		}
		uint16_t srcLen = (uint16_t)(gt - 1U);
		if (srcLen >= sizeof(innerSrc))
		{
			break;
		}
		memcpy(innerSrc, &inner[1], srcLen);
		innerSrc[srcLen] = 0;
		inner = &inner[colon + 1U];
		innerLen = (uint16_t)(innerLen - colon - 1U);
	}
	if ((inner != info) && (menuSystemGetCurrentMenuNumber() == MENU_APRS_MONITOR))
	{
		// Monitor shows the inner frame for third-party traffic, which is more useful.
		linePos = 0;
		lineAppendStr(rec.line, sizeof(rec.line), &linePos, innerSrc);
		lineAppendChar(rec.line, sizeof(rec.line), &linePos, ':');
		for (uint16_t i = 0; i < innerLen; i++)
		{
			lineAppendChar(rec.line, sizeof(rec.line), &linePos,
					isPrintable(inner[i]) ? (char)inner[i] : '.');
		}
		rec.line[linePos] = 0;
	}

	// Parse position (uncompressed or compressed).
	if (uiFrame && (innerLen > 0U))
	{
		hasPos = parsePosition(inner, innerLen, &latE6, &lonE6);
	}

	// Hash source + info for duplicate filtering (digipeater copies).
	for (uint16_t i = 0; i < innerLen; i++)
	{
		hash ^= inner[i];
		hash *= 16777619UL;
	}
	for (int i = 0; innerSrc[i] != 0; i++)
	{
		hash ^= (uint8_t)innerSrc[i];
		hash *= 16777619UL;
	}
	for (int i = 0; i < 4; i++)
	{
		if ((rxDedup[i].hash == hash) && ((now - rxDedup[i].whenMs) < 30000U))
		{
			return;
		}
	}
	rxDedup[rxDedupNext].hash = hash;
	rxDedup[rxDedupNext].whenMs = now;
	rxDedupNext = (uint8_t)((rxDedupNext + 1U) & 3U);

	if (hasPos)
	{
		rec.latE6 = latE6;
		rec.lonE6 = lonE6;
		rec.flags |= 0x01U;
	}

	// APRS messages: ":ADDRESSEE:text".
	if (uiFrame && (innerLen >= 11U) && (inner[0] == ':') && (inner[10] == ':'))
	{
		char addressee[11];
		int aLen = 9;
		memcpy(addressee, &inner[1], 9);
		addressee[9] = 0;
		while ((aLen > 0) && (addressee[aLen - 1] == ' '))
		{
			addressee[--aLen] = 0;
		}
		if (ownAddressMatches(addressee))
		{
			const char *text = (const char *)&inner[11];
			int textLen = (int)(innerLen - 11U);
			char msgText[APRS_TEXT_MAX + 1];
			char msgId[6];
			msgId[0] = 0;
			// Trim trailing spaces, then split optional "{" message id.
			while ((textLen > 0) && ((text[textLen - 1] == ' ') || (text[textLen - 1] == '\r')))
			{
				textLen--;
			}
			int brace = -1;
			for (int i = textLen - 1; i >= 0; i--)
			{
				if (text[i] == '{')
				{
					brace = i;
					break;
				}
				if ((i < (textLen - 5)) || isAlnumUpper(text[i]) == false)
				{
					break;
				}
			}
			if ((brace >= 0) && ((textLen - brace - 1) >= 1) && ((textLen - brace - 1) <= 5))
			{
				int idLen = textLen - brace - 1;
				for (int i = 0; i < idLen; i++)
				{
					msgId[i] = upperChar(text[brace + 1 + i]);
				}
				msgId[idLen] = 0;
				textLen = brace;
			}
			if (textLen > (int)APRS_TEXT_MAX)
			{
				textLen = (int)APRS_TEXT_MAX;
			}
			if (textLen > 0)
			{
				memcpy(msgText, text, (size_t)textLen);
				msgText[textLen] = 0;
				if ((textLen >= 3) &&
						((strncmp(msgText, "ack", 3) == 0) || (strncmp(msgText, "rej", 3) == 0)))
				{
					const char *ackId = &msgText[3];
					while (*ackId == ' ')
					{
						ackId++;
					}
					handleIncomingAck(innerSrc, ackId, (msgText[0] == 'r'));
				}
				else if (textLen > 0)
				{
					storeMessage(innerSrc, APRS_MSG_FLAG_LIVE | APRS_MSG_FLAG_UNREAD,
							msgId, msgText, textLen);
					rec.flags |= 0x02U;
					if ((msgId[0] != 0) && ((nonVolatileSettings.aprs.flags & APRS_FLAG_AUTO_ACK) != 0U))
					{
						if (ackQueueCount < APRS_ACK_QUEUE_LEN)
						{
							ackPending_t *a = &ackQueue[ackQueueCount++];
							snprintf(a->peer, sizeof(a->peer), "%.9s", innerSrc);
							snprintf(a->msgId, sizeof(a->msgId), "%.5s", msgId);
							a->dueMs = now + 1500U;
						}
					}
					aprsNotifyIncoming(innerSrc, msgText);
				}
			}
		}
	}
	historyPush(&rec);
}

/* ----------------------------------------------------------------------------------------- */
/* Life cycle / main loop tick                                                                */
/* ----------------------------------------------------------------------------------------- */
static void callsignSanitizeAndFallback(void)
{
	aprsSettings_t *a = &nonVolatileSettings.aprs;
	char clean[APRS_CALL_MAX + 1];
	int n = 0;

	a->callsign[APRS_CALL_MAX] = 0;
	for (int i = 0; (a->callsign[i] != 0) && (i < (int)APRS_CALL_MAX); i++)
	{
		char c = upperChar(a->callsign[i]);
		if (isAlnumUpper(c))
		{
			clean[n++] = c;
		}
	}
	clean[n] = 0;
	memset(a->callsign, 0, sizeof(a->callsign));
	memcpy(a->callsign, clean, (size_t)n + 1U);
	if (aprsCallsignValid(a->callsign) == false)
	{
		char name[16];
		codeplugGetRadioName(name);
		n = 0;
		for (int i = 0; (name[i] != 0) && (n < (int)APRS_CALL_MAX); i++)
		{
			char c = upperChar(name[i]);
			if (isAlnumUpper(c))
			{
				a->callsign[n++] = c;
			}
		}
		a->callsign[n] = 0;
		if (aprsCallsignValid(a->callsign) == false)
		{
			a->callsign[0] = 0;
		}
	}
}

void aprsInit(void)
{
	aprsSettings_t *a = &nonVolatileSettings.aprs;

	a->comment[APRS_COMMENT_MAX] = 0;
	for (size_t i = 0U; i < APRS_COMMENT_MAX; i++)
	{
		uint8_t c = (uint8_t)a->comment[i];
		if (c == 0U)
		{
			break;
		}
		if ((c < 0x20U) || (c > 0x7EU))
		{
			a->comment[i] = 0;
			break;
		}
	}
	if (a->ssid > 15U)
	{
		a->ssid = 0U;
	}
	if (a->pathMode > 3U)
	{
		a->pathMode = 2U;
	}
	if ((a->symbol < 0x21U) || (a->symbol > 0x7EU))
	{
		a->symbol = '>';
	}
	if ((a->beaconIntervalMin < 1U) || (a->beaconIntervalMin > 60U))
	{
		a->beaconIntervalMin = 10U;
	}
	callsignSanitizeAndFallback();
	msgInitialised = false;
	nextMsgId = 1U;
	ackQueueCount = 0U;
	pendingOut = false;
	aprsTxActive = 0U;
	aprsTxBusy = 0U;
	txState = TXS_IDLE;
	txResultLocal = APRS_TX_OK;
	aprsTxToneChanges = 0U;
	autoBeaconScheduled = false;
	memset(rxDedup, 0, sizeof(rxDedup));
	rxDedupNext = 0U;
	aprsRxHistoryClear();
}

void aprsTick(void)
{
	uint32_t now = fw_millis();

	// Receive message store lazy init (first tick reads the flash index once).
	ensureMsgInit();

	// TX state machine.
	switch (txState)
	{
		case TXS_DELAY:
			if ((uint32_t)(now - txPhaseMs) >= APRS_TX_DELAY_MS)
			{
				txState = TXS_SEND;
				txPhaseMs = now;
				txStartBits();
			}
			else if ((uint32_t)(now - txPhaseMs) > 1000U)
			{
				finishTx(false);
			}
			break;
		case TXS_SEND:
			if (txIsrDone != 0U)
			{
				txState = TXS_TAIL;
				txPhaseMs = now;
			}
			else
			{
				// Safety net: never leave the transmitter keyed if the bit
				// timer stops (one nominal bit period per unit + 1 s margin).
				uint32_t timeoutMs = (uint32_t)aprsTxBitCount * (txUse300 ? 4U : 1U) + 1000U;
				if ((uint32_t)(now - txPhaseMs) > timeoutMs)
				{
					finishTx(false);
				}
			}
			break;
		case TXS_TAIL:
			if ((uint32_t)(now - txPhaseMs) >= APRS_TX_TAIL_MS)
			{
				finishTx(true);
			}
			else if ((uint32_t)(now - txPhaseMs) > 500U)
			{
				finishTx(false);
			}
			break;
		default:
			break;
	}

	// Automatic ACK transmission for received messages.
	if ((ackQueueCount > 0U) && (txState == TXS_IDLE) && ((int32_t)(now - ackQueue[0].dueMs) >= 0))
	{
		bool drop = false;
		if ((uint32_t)(now - ackQueue[0].dueMs) > 15000U)
		{
			drop = true;
		}
		else if (aprsTxActive == 0U)
		{
			aprsTxResult_t r = sendAck(ackQueue[0].peer, ackQueue[0].msgId);
			if (r == APRS_TX_OK)
			{
				drop = true;
			}
			else if (r != APRS_TX_BUSY)
			{
				drop = true;
			}
		}
		if (drop)
		{
			ackQueueCount--;
			for (uint8_t i = 0U; i < ackQueueCount; i++)
			{
				ackQueue[i] = ackQueue[i + 1U];
			}
		}
	}

	// Automatic beacon timer.
	if (((nonVolatileSettings.aprs.flags & APRS_FLAG_AUTO_BEACON) != 0U) &&
			((nonVolatileSettings.aprs.flags & APRS_FLAG_POS_VALID) != 0U) &&
			aprsCallsignValid(nonVolatileSettings.aprs.callsign))
	{
		if (!autoBeaconScheduled)
		{
			autoBeaconScheduled = true;
			autoBeaconNextMs = now + ((uint32_t)nonVolatileSettings.aprs.beaconIntervalMin * 60000UL);
		}
		else if ((txState == TXS_IDLE) && ((int32_t)(now - autoBeaconNextMs) >= 0) &&
				(menuSystemGetCurrentMenuNumber() != UI_TX_SCREEN) &&
				(menuSystemGetCurrentMenuNumber() != MENU_APRS_SETTINGS))
		{
			aprsTxResult_t r = aprsSendBeacon();
			autoBeaconNextMs = now + ((r == APRS_TX_OK)
					? ((uint32_t)nonVolatileSettings.aprs.beaconIntervalMin * 60000UL)
					: 5000UL);
		}
	}
	else
	{
		autoBeaconScheduled = false;
	}
}
