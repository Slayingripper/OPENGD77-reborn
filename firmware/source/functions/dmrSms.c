/*
 * DMR SMS engine for the GD-77 build.
 *
 * Storage:
 *   0x00090000 .. 0x00091FFF : two 4 KB sectors, 32 message slots of one
 *                              256 byte flash page (ring buffer, newest wins)
 *   0x00092000 .. 0x00092FFF : one sector, 10 quick-text slots (page 0..9)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <string.h>
#include <stdio.h>
#include "functions/dmrSms.h"
#include "functions/settings.h"
#include "functions/trx.h"
#include "functions/sound.h"
#include "functions/ticks.h"
#include "functions/codeplug.h"
#include "functions/rxPowerSaving.h"
#include "hardware/HR-C6000.h"
#include "hardware/SPI_Flash.h"
#include "user_interface/menuSystem.h"
#include "user_interface/uiGlobals.h"
#include "user_interface/uiUtilities.h"
#include "user_interface/uiLocalisation.h"

#define SMS_SECTOR_SIZE         4096U
#define SMS_PAGE_SIZE           256U
#define SMS_SLOTS_PER_SECTOR    16U
#define SMS_REC_MAGIC           0x314D5344UL  /* "DSM1" */
#define SMS_QT_MAGIC            0x31544D51UL  /* "QMT1" */
#define SMS_EMPTY_WORD          0xFFFFFFFFUL

#define RX_STALE_MS             2000U
#define DUP_WINDOW_MS           60000U

/* TX state machine timing. */
#define TX_TIMEOUT_MS           10000U
#define TX_END_WAIT_MS          1500U
#define TX_ACK_TIMEOUT_MS       2500U
#define TX_GRACE_MS             200U

#define SLOT_TYPE_CSBK          0x30U
#define SLOT_TYPE_HEADER        0x60U
#define SLOT_TYPE_RATE12        0x70U

typedef struct __attribute__((__packed__))
{
	uint32_t magic;
	uint32_t seq;
	uint32_t src;
	uint32_t dst;
	uint8_t  flags;
	uint8_t  len;
	uint8_t  reserved[2];
} smsRecordHeader_t;

typedef struct __attribute__((__packed__))
{
	smsRecordHeader_t h;
	char text[DMR_SMS_TEXT_MAX];
} smsRecord_t;

typedef struct __attribute__((__packed__))
{
	uint32_t magic;
	char     title[DMR_SMS_QUICKTEXT_TITLE + 1];
	char     text[DMR_SMS_COMPOSE_MAX + 1];
} smsQuickTextRecord_t;

/* Interrupt side reassembly state. */
static dmrSmsRx_t rx;
static volatile uint32_t rxLastBurstMs;

/* Main-loop message index (newest first). */
static bool     msgInitialised;
static uint8_t  msgOrder[DMR_SMS_SLOTS];
static uint8_t  msgSlotFlags[DMR_SMS_SLOTS];
static uint8_t  msgCount;
static uint8_t  msgHead;
static uint32_t msgNextSeq;
static uint32_t msgSerial;

/* Main-loop receive decode scratch buffer. */
static uint8_t  rxPduCopy[DMR_SMS_PDU_MAX];
static dmrSmsPduInfo_t rxInfoCopy;

/* Duplicate/repeat filter. */
static bool     lastValid;
static uint32_t lastSrc;
static uint32_t lastMs;
static uint16_t lastIpId;
static uint8_t  lastSeq;
static uint8_t  lastFormat;
static uint16_t lastLen;
static char     lastText[DMR_SMS_TEXT_MAX + 1];

/* Shared scratch page for flash access (main loop only). */
static uint8_t  smsPage[SMS_PAGE_SIZE];

/* TX state, shared between the main loop and the HR-C6000 timeslot ISR. */
enum { TXS_IDLE = 0, TXS_RUN, TXS_DRAINED, TXS_WAIT_ACK, TXS_GRACE };

static struct
{
	volatile uint8_t  state;
	volatile uint8_t  next;
	uint8_t           total;
	uint8_t           group;
	uint8_t           slot;
	volatile uint8_t  result;
	uint8_t           wantAck;
	volatile uint8_t  ackReceived;
	uint8_t           hdr[12];
	uint16_t          counter;
	uint32_t          dst;
	uint32_t          startMs;
	uint32_t          drainedMs;
	uint32_t          ackStartMs;
	uint32_t          graceStartMs;
} tx;

void dmrSmsInit(void)
{
	dmrSmsRxInit(&rx);
	rxLastBurstMs = 0;
	msgInitialised = false;
	memset(&tx, 0, sizeof(tx));
}

/* --- message store ---------------------------------------------------------------------- */
static uint32_t slotAddress(uint32_t slot)
{
	return (DMR_SMS_FLASH_ADDRESS + (slot * SMS_PAGE_SIZE));
}

static bool headerValid(const smsRecordHeader_t *h)
{
	return ((h->magic == SMS_REC_MAGIC) && (h->len <= DMR_SMS_TEXT_MAX));
}

static void scanMessages(void)
{
	smsRecordHeader_t h;
	uint32_t seqs[DMR_SMS_SLOTS];
	uint8_t slotValid[DMR_SMS_SLOTS];
	int newest = -1;
	uint32_t newestSeq = 0U;

	for (uint32_t slot = 0U; slot < DMR_SMS_SLOTS; slot++)
	{
		seqs[slot] = 0U;
		slotValid[slot] = 0U;
		msgSlotFlags[slot] = 0U;
		SPI_Flash_read(slotAddress(slot), (uint8_t *)&h, sizeof(h));
		if (headerValid(&h))
		{
			slotValid[slot] = 1U;
			if ((newest < 0) || (h.seq > newestSeq))
			{
				newestSeq = h.seq;
				newest = (int)slot;
			}
			msgSlotFlags[slot] = h.flags;
			seqs[slot] = h.seq;
		}
	}

	msgCount = 0U;
	for (uint32_t slot = 0U; slot < DMR_SMS_SLOTS; slot++)
	{
		if ((slotValid[slot] == 0U) || ((msgSlotFlags[slot] & DMR_SMS_FLAG_LIVE) == 0U))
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
		msgHead = (uint8_t)((newest + 1) % DMR_SMS_SLOTS);
		msgNextSeq = newestSeq + 1U;
	}
	msgInitialised = true;
}

static void ensureInit(void)
{
	if (msgInitialised == false)
	{
		scanMessages();
	}
}

static uint8_t storeMessage(uint32_t src, uint32_t dst, uint8_t flags, const char *text, int len)
{
	smsRecord_t *rec = (smsRecord_t *)smsPage;
	uint32_t addr = slotAddress(msgHead);
	uint32_t word;

	ensureInit();
	if (len > (int)DMR_SMS_TEXT_MAX)
	{
		len = (int)DMR_SMS_TEXT_MAX;
	}
	SPI_Flash_read(addr, (uint8_t *)&word, sizeof(word));
	if (((msgHead % SMS_SLOTS_PER_SECTOR) == 0U) || (word != SMS_EMPTY_WORD))
	{
		SPI_Flash_eraseSector((addr & ~(SMS_SECTOR_SIZE - 1U)));
	}

	memset(smsPage, 0xFF, sizeof(smsPage));
	rec->h.magic = SMS_REC_MAGIC;
	rec->h.seq = msgNextSeq++;
	rec->h.src = src;
	rec->h.dst = dst;
	rec->h.flags = flags;
	rec->h.len = (uint8_t)len;
	memcpy(rec->text, text, (size_t)len);
	SPI_Flash_writePage(addr, smsPage);

	uint8_t storedSlot = msgHead;
	msgHead = (uint8_t)((msgHead + 1U) % DMR_SMS_SLOTS);
	scanMessages();
	msgSerial++;
	return storedSlot;
}

static void clearFlagsBySlot(uint32_t slot, uint8_t bits)
{
	smsRecord_t *rec = (smsRecord_t *)smsPage;
	uint32_t addr = slotAddress(slot);

	SPI_Flash_read(addr, smsPage, sizeof(smsPage));
	if (headerValid(&rec->h) && ((rec->h.flags & bits) != 0U))
	{
		rec->h.flags &= (uint8_t)~bits;
		SPI_Flash_writePage(addr, smsPage);
	}
}

static int findSlotBySeq(uint32_t seq)
{
	smsRecordHeader_t h;

	for (uint32_t slot = 0U; slot < DMR_SMS_SLOTS; slot++)
	{
		SPI_Flash_read(slotAddress(slot), (uint8_t *)&h, sizeof(h));
		if (headerValid(&h) && (h.seq == seq) && ((h.flags & DMR_SMS_FLAG_LIVE) != 0U))
		{
			return (int)slot;
		}
	}
	return -1;
}

int dmrSmsGetCount(bool outgoing)
{
	ensureInit();
	int count = 0;

	for (uint32_t i = 0U; i < msgCount; i++)
	{
		uint8_t slot = msgOrder[i];
		if (((msgSlotFlags[slot] & DMR_SMS_FLAG_OUTGOING) != 0U) == outgoing)
		{
			count++;
		}
	}
	return count;
}

bool dmrSmsGet(bool outgoing, int indexFromNewest, dmrSmsMessage_t *msg)
{
	smsRecord_t rec;
	int seen = 0;

	ensureInit();
	if (indexFromNewest < 0)
	{
		return false;
	}
	for (uint32_t i = 0U; i < msgCount; i++)
	{
		uint8_t slot = msgOrder[i];
		if (((msgSlotFlags[slot] & DMR_SMS_FLAG_OUTGOING) != 0U) != outgoing)
		{
			continue;
		}
		if (seen == indexFromNewest)
		{
			SPI_Flash_read(slotAddress(slot), (uint8_t *)&rec, sizeof(rec));
			if (headerValid(&rec.h) == false)
			{
				return false;
			}
			msg->seq = rec.h.seq;
			msg->src = rec.h.src;
			msg->dst = rec.h.dst;
			msg->flags = rec.h.flags;
			msg->len = rec.h.len;
			memcpy(msg->text, rec.text, rec.h.len);
			msg->text[rec.h.len] = 0;
			return true;
		}
		seen++;
	}
	return false;
}

uint32_t dmrSmsSerial(void)
{
	ensureInit();
	return msgSerial;
}

int dmrSmsUnreadCount(void)
{
	ensureInit();
	int count = 0;

	for (uint32_t i = 0U; i < msgCount; i++)
	{
		uint8_t slot = msgOrder[i];
		if (((msgSlotFlags[slot] & DMR_SMS_FLAG_OUTGOING) == 0U) &&
				((msgSlotFlags[slot] & DMR_SMS_FLAG_UNREAD) != 0U))
		{
			count++;
		}
	}
	return count;
}

void dmrSmsMarkRead(uint32_t seq)
{
	smsRecordHeader_t h;
	int slot = findSlotBySeq(seq);

	if (slot < 0)
	{
		return;
	}
	SPI_Flash_read(slotAddress((uint32_t)slot), (uint8_t *)&h, sizeof(h));
	if (headerValid(&h) && ((h.flags & DMR_SMS_FLAG_UNREAD) != 0U))
	{
		clearFlagsBySlot((uint32_t)slot, DMR_SMS_FLAG_UNREAD);
		scanMessages();
		msgSerial++;
	}
}

bool dmrSmsDeleteSeq(uint32_t seq)
{
	int slot = findSlotBySeq(seq);

	if (slot < 0)
	{
		return false;
	}
	clearFlagsBySlot((uint32_t)slot, DMR_SMS_FLAG_LIVE);
	scanMessages();
	msgSerial++;
	return true;
}

bool dmrSmsDeleteIndex(bool outgoing, int indexFromNewest)
{
	dmrSmsMessage_t msg;

	if (dmrSmsGet(outgoing, indexFromNewest, &msg))
	{
		return dmrSmsDeleteSeq(msg.seq);
	}
	return false;
}

void dmrSmsPeerName(uint32_t id, bool group, char *buf, size_t size)
{
	id &= 0x00FFFFFFU;

	if (group)
	{
		struct_codeplugContact_t contact;
		if ((codeplugContactIndexByTGorPC((int)id, CONTACT_CALLTYPE_TG, &contact, 0) != -1))
		{
			char name[17];
			codeplugUtilConvertBufToString(contact.name, name, 16);
			snprintf(buf, size, "%s", name);
			return;
		}
		snprintf(buf, size, "TG %u", (unsigned)id);
		return;
	}

	char name[17];
	if (contactIDLookup(id, CONTACT_CALLTYPE_PC, name))
	{
		snprintf(buf, size, "%s", name);
		return;
	}

	dmrIdDataStruct_t rec;
	dmrIDLookup((int)id, &rec);
	snprintf(buf, size, "%.*s", 16, rec.text);
}

/* --- quick texts ------------------------------------------------------------------------ */
static uint32_t quickTextAddress(int slot)
{
	return (DMR_SMS_QUICKTEXT_FLASH + ((uint32_t)slot * SMS_PAGE_SIZE));
}

bool dmrSmsQuickTextGet(int slot, char *title, size_t titleSize, char *text, size_t textSize)
{
	smsQuickTextRecord_t rec;

	if ((slot < 0) || (slot >= DMR_SMS_QUICKTEXT_MAX))
	{
		return false;
	}
	SPI_Flash_read(quickTextAddress(slot), (uint8_t *)&rec, sizeof(rec));
	if (rec.magic != SMS_QT_MAGIC)
	{
		return false;
	}
	rec.title[DMR_SMS_QUICKTEXT_TITLE] = 0;
	rec.text[DMR_SMS_COMPOSE_MAX] = 0;
	if (title != NULL)
	{
		snprintf(title, titleSize, "%s", rec.title);
	}
	if (text != NULL)
	{
		snprintf(text, textSize, "%s", rec.text);
	}
	return true;
}

bool dmrSmsQuickTextSave(int slot, const char *title, const char *text)
{
	smsQuickTextRecord_t *rec;

	if ((slot < 0) || (slot >= DMR_SMS_QUICKTEXT_MAX))
	{
		return false;
	}
	memset(smsPage, 0xFF, sizeof(smsPage));
	rec = (smsQuickTextRecord_t *)smsPage;
	rec->magic = SMS_QT_MAGIC;
	if (title != NULL)
	{
		size_t n = strlen(title);
		if (n > DMR_SMS_QUICKTEXT_TITLE)
		{
			n = DMR_SMS_QUICKTEXT_TITLE;
		}
		memcpy(rec->title, title, n);
		rec->title[n] = 0;
	}
	else
	{
		rec->title[0] = 0;
	}
	if (text != NULL)
	{
		size_t n = strlen(text);
		if (n > DMR_SMS_COMPOSE_MAX)
		{
			n = DMR_SMS_COMPOSE_MAX;
		}
		memcpy(rec->text, text, n);
		rec->text[n] = 0;
	}
	else
	{
		rec->text[0] = 0;
	}
	return SPI_Flash_write(quickTextAddress(slot), smsPage, SMS_PAGE_SIZE);
}

void dmrSmsQuickTextDelete(int slot)
{
	if ((slot < 0) || (slot >= DMR_SMS_QUICKTEXT_MAX))
	{
		return;
	}
	memset(smsPage, 0xFF, sizeof(smsPage));
	SPI_Flash_write(quickTextAddress(slot), smsPage, SMS_PAGE_SIZE);
}

int dmrSmsQuickTextFirstFree(void)
{
	for (int slot = 0; slot < DMR_SMS_QUICKTEXT_MAX; slot++)
	{
		uint32_t magic;
		SPI_Flash_read(quickTextAddress(slot), (uint8_t *)&magic, sizeof(magic));
		if (magic != SMS_QT_MAGIC)
		{
			return slot;
		}
	}
	return -1;
}

/* --- RX engine -------------------------------------------------------------------------- */
void dmrSmsIsrBurst(int dataType, const uint8_t *payload)
{
	rxLastBurstMs = fw_millis();
	dmrSmsRxFeed(&rx, dataType, payload, trxDMRID);
}

void dmrSmsIsrCallEnd(void)
{
	dmrSmsRxCallEnd(&rx);
}

bool dmrSmsIsrAckTake(uint8_t out[12])
{
	if (rx.ackReady == 0U)
	{
		return false;
	}
	memcpy(out, rx.ack, 12);
	rx.ackReady = 0U;
	return true;
}

static bool isDuplicate(uint32_t src, const dmrSmsPduMeta_t *meta, const char *text, int len)
{
	uint32_t now = fw_millis();

	if (lastValid && (meta->format != DMR_SMS_FMT_SHORT) && (src == lastSrc) &&
			(meta->format == lastFormat) && (meta->ipId == lastIpId) && (meta->seq == lastSeq))
	{
		return true;
	}
	if (lastValid && ((now - lastMs) < DUP_WINDOW_MS) && (src == lastSrc) &&
			(lastLen == (uint16_t)len) && (memcmp(lastText, text, (size_t)len) == 0))
	{
		return true;
	}

	lastValid = true;
	lastSrc = src;
	lastIpId = meta->ipId;
	lastSeq = meta->seq;
	lastFormat = meta->format;
	lastLen = (uint16_t)len;
	memcpy(lastText, text, (size_t)len);
	lastText[len] = 0;
	lastMs = now;
	return false;
}

static void notifyIncoming(const char *peer, const char *text)
{
	char note[MESSAGEBOX_MESSAGE_LEN_MAX];

	snprintf(note, sizeof(note), "%s %.12s\n%.16s", currentLanguage->sms, peer, text);
	soundSetMelody(MELODY_PRIVATE_CALL);

	int currentMenu = menuSystemGetCurrentMenuNumber();
	if ((currentMenu == UI_VFO_MODE) || (currentMenu == UI_CHANNEL_MODE))
	{
		snprintf(uiDataGlobal.MessageBox.message, MESSAGEBOX_MESSAGE_LEN_MAX, "%s", note);
		uiDataGlobal.MessageBox.type = MESSAGEBOX_TYPE_INFO;
		uiDataGlobal.MessageBox.decoration = MESSAGEBOX_DECORATION_NONE;
		uiDataGlobal.MessageBox.buttons = MESSAGEBOX_BUTTONS_DISMISS;
		uiDataGlobal.MessageBox.validatorCallback = NULL;
		menuSystemPushNewMenu(UI_MESSAGE_BOX);
	}
}

static void rxStaleCheck(void)
{
	if ((rx.haveHeader == 0U) || rx.ready || rx.hold ||
			((fw_millis() - rxLastBurstMs) < RX_STALE_MS))
	{
		return;
	}
	taskENTER_CRITICAL();
	if ((rx.haveHeader != 0U) && (rx.ready == 0U) && (rx.hold == 0U) &&
			((fw_millis() - rxLastBurstMs) >= RX_STALE_MS))
	{
		dmrSmsRxCallEnd(&rx);
	}
	taskEXIT_CRITICAL();
}

static void rxProcess(void)
{
	bool havePdu = false;

	taskENTER_CRITICAL();
	if (rx.ready != 0U)
	{
		rxInfoCopy = rx.info;
		memcpy(rxPduCopy, rx.pdu, rxInfoCopy.len);
		rx.ready = 0U;
		havePdu = true;
	}
	taskEXIT_CRITICAL();

	if (havePdu == false)
	{
		return;
	}

	char text[DMR_SMS_TEXT_MAX + 1];
	dmrSmsPduMeta_t meta;
	int len = dmrSmsPduDecode(rxPduCopy, &rxInfoCopy, text, sizeof(text), &meta);

	if (len <= 0)
	{
		return;
	}
	if (dmrSmsPduForUs(&rxInfoCopy, trxDMRID) == false)
	{
		return;
	}
	if ((nonVolatileSettings.smsInFilter == SMS_IN_FILTER_PC) && (rxInfoCopy.group != 0U))
	{
		return;
	}
	if (isDuplicate(rxInfoCopy.src, &meta, text, len))
	{
		return;
	}

	uint8_t flags = (uint8_t)(DMR_SMS_FLAG_LIVE | DMR_SMS_FLAG_UNREAD |
			((rxInfoCopy.group != 0U) ? DMR_SMS_FLAG_GROUP : 0U));
	storeMessage(rxInfoCopy.src, rxInfoCopy.dst, flags, text, len);

	char peer[24];
	dmrSmsPeerName(rxInfoCopy.src, false, peer, sizeof(peer));
	notifyIncoming(peer, text);
}

/* --- TX engine -------------------------------------------------------------------------- */
static dmrSmsTxResult_t txCheck(void)
{
	if ((currentChannelData == NULL) || (trxGetMode() != RADIO_MODE_DIGITAL))
	{
		return DMR_SMS_TX_NOT_DMR;
	}
	if (((currentChannelData->flag4 & 0x04U) != 0U) || (currentChannelData->txFreq == 0U))
	{
		return DMR_SMS_TX_RX_ONLY;
	}
	if ((nonVolatileSettings.txFreqLimited != BAND_LIMITS_NONE) &&
			(trxCheckFrequencyInAmateurBand(currentChannelData->txFreq) == false))
	{
		return DMR_SMS_TX_OUT_OF_BAND;
	}
	if ((trxDMRID == 0U) || (trxDMRID > 0x00FFFFFFU))
	{
		return DMR_SMS_TX_NO_ID;
	}
	if ((tx.state != TXS_IDLE) || trxTransmissionEnabled || trxIsTransmitting ||
			(settingsUsbMode == USB_MODE_HOTSPOT) || uiDataGlobal.Scan.active ||
			(slot_state >= DMR_STATE_TX_START_1) ||
			((getAudioAmpStatus() & AUDIO_AMP_MODE_RF) != 0U))
	{
		return DMR_SMS_TX_BUSY;
	}
	return DMR_SMS_TX_OK;
}

dmrSmsTxResult_t dmrSmsSend(const char *text, uint32_t dst, bool group)
{
	dmrSmsTxResult_t r = txCheck();
	int len = (int)strlen(text);

	if (r != DMR_SMS_TX_OK)
	{
		return r;
	}
	if ((len == 0) || (len > (int)DMR_SMS_TEXT_MAX) || (dst == 0U) || (dst > 0x00FFFFFFU))
	{
		return DMR_SMS_TX_BAD_TEXT;
	}
	if (dmrSmsRxHold(&rx) == false)
	{
		return DMR_SMS_TX_BUSY;
	}

	if (tx.counter == 0U)
	{
		tx.counter = (uint16_t)fw_millis();
	}
	tx.counter++;

	bool requestAck = (nonVolatileSettings.smsAckWait != 0U) && (group == false);
	int blocks = dmrSmsTxBuildEx(rx.pdu, (int)sizeof(rx.pdu), tx.hdr, text, trxDMRID, dst, group,
			requestAck, tx.counter, (uint8_t)(0x90U | (tx.counter & 0x0FU)));
	if (blocks <= 0)
	{
		dmrSmsRxRelease(&rx);
		return DMR_SMS_TX_BAD_TEXT;
	}

	tx.slot = storeMessage(trxDMRID, dst,
			(uint8_t)(DMR_SMS_FLAG_LIVE | DMR_SMS_FLAG_OUTGOING | DMR_SMS_FLAG_UNSENT |
					(group ? DMR_SMS_FLAG_GROUP : 0U)), text, len);
	tx.dst = dst;
	tx.group = (group ? 1U : 0U);
	tx.total = (uint8_t)(DMR_SMS_TX_PREAMBLE + 1U + (uint32_t)blocks);
	tx.next = 0U;
	tx.result = DMR_SMS_TX_SENDING;
	tx.wantAck = (requestAck ? 1U : 0U);
	tx.ackReceived = 0U;
	tx.startMs = fw_millis();
	tx.drainedMs = 0U;
	tx.ackStartMs = 0U;
	tx.graceStartMs = 0U;

	rxPowerSavingSetState(ECOPHASE_POWERSAVE_INACTIVE);
	HRC6000ForceDMRIdleForTx();
	tx.state = TXS_RUN;
	trxEnableTransmission();
	return DMR_SMS_TX_OK;
}

static void txAbort(dmrSmsTxResult_t r, uint32_t now)
{
	if (tx.state == TXS_RUN)
	{
		tx.state = TXS_DRAINED;
		tx.result = (uint8_t)r;
		tx.drainedMs = now;
		trxTransmissionEnabled = false;
	}
}

static void txFinish(void)
{
	uint8_t result = tx.result;

	tx.state = TXS_IDLE;
	trxTransmissionEnabled = false;
	trxDisableTransmission();
	HRC6000ForceDMRIdleForTx();
	clearIsWakingState();
	dmrSmsRxRelease(&rx);

	if (result == DMR_SMS_TX_SENDING)
	{
		result = DMR_SMS_TX_OK;
		tx.result = DMR_SMS_TX_OK;
		clearFlagsBySlot(tx.slot, DMR_SMS_FLAG_UNSENT);
		scanMessages();
	}
	tx.result = result;
	msgSerial++;
}

static void txTick(void)
{
	uint32_t now = fw_millis();
	uint8_t state = tx.state;

	if (state == TXS_IDLE)
	{
		return;
	}

	if (state == TXS_RUN)
	{
		if (getIsWakingState() == WAKING_MODE_FAILED)
		{
			txAbort(DMR_SMS_TX_NO_REPEATER, now);
		}
		else if ((now - tx.startMs) > TX_TIMEOUT_MS)
		{
			txAbort(DMR_SMS_TX_TIMEOUT, now);
		}
		else if ((trxTransmissionEnabled == false) && (tx.next >= tx.total))
		{
			tx.state = TXS_DRAINED;
			tx.drainedMs = now;
		}
		return;
	}

	if (state == TXS_DRAINED)
	{
		if (tx.drainedMs == 0U)
		{
			tx.drainedMs = now;
		}
		if (trxIsTransmitting && ((now - tx.drainedMs) < TX_END_WAIT_MS))
		{
			return;
		}
		if ((tx.wantAck != 0U) && (tx.ackReceived == 0U))
		{
			tx.state = TXS_WAIT_ACK;
			tx.ackStartMs = now;
		}
		else
		{
			tx.state = TXS_GRACE;
			tx.graceStartMs = now;
		}
		return;
	}

	if (state == TXS_WAIT_ACK)
	{
		if (tx.ackReceived != 0U)
		{
			tx.state = TXS_GRACE;
			tx.graceStartMs = now;
		}
		else if ((now - tx.ackStartMs) > TX_ACK_TIMEOUT_MS)
		{
			tx.result = DMR_SMS_TX_NO_ACK;
			tx.state = TXS_GRACE;
			tx.graceStartMs = now;
		}
		return;
	}

	if (state == TXS_GRACE)
	{
		if ((now - tx.graceStartMs) < TX_GRACE_MS)
		{
			return;
		}
		txFinish();
	}
}

dmrSmsTxResult_t dmrSmsTxResult(void)
{
	return (dmrSmsTxResult_t)tx.result;
}

bool dmrSmsTxBusy(void)
{
	return (tx.state != TXS_IDLE);
}

bool dmrSmsIsrTxActive(void)
{
	return (tx.state == TXS_RUN);
}

bool dmrSmsIsrTxNext(uint8_t *slotType, uint8_t payload[12])
{
	uint8_t k = tx.next;

	if (tx.state != TXS_RUN)
	{
		return false;
	}
	if (k >= tx.total)
	{
		tx.state = TXS_DRAINED;
		trxTransmissionEnabled = false;
		return false;
	}

	if (k < DMR_SMS_TX_PREAMBLE)
	{
		dmrSmsTxPreamble(payload, trxDMRID, tx.dst, (tx.group != 0U), (uint8_t)(tx.total - 1U - k));
		*slotType = SLOT_TYPE_CSBK;
	}
	else if (k == DMR_SMS_TX_PREAMBLE)
	{
		memcpy(payload, tx.hdr, 12);
		*slotType = SLOT_TYPE_HEADER;
	}
	else
	{
		memcpy(payload, &rx.pdu[(k - DMR_SMS_TX_PREAMBLE - 1U) * DMR_SMS_TX_BLOCK_LEN], DMR_SMS_TX_BLOCK_LEN);
		*slotType = SLOT_TYPE_RATE12;
	}
	tx.next = (uint8_t)(k + 1U);
	if (tx.next >= tx.total)
	{
		// The last burst is copied out of rx.pdu here: lend the receive path
		// back immediately so a link-layer Response (ACK) in the next timeslot
		// can be received while the HR-C6000 finishes the call.
		dmrSmsRxRelease(&rx);
	}
	return true;
}

/* --- main loop tick --------------------------------------------------------------------- */
void dmrSmsTick(void)
{
	uint32_t rsrc;
	uint8_t rns;

	if (dmrSmsRxTakeResponse(&rx, &rsrc, &rns) &&
			(tx.wantAck != 0U) && ((tx.state == TXS_RUN) || (tx.state == TXS_DRAINED) || (tx.state == TXS_WAIT_ACK)) &&
			(rsrc == tx.dst))
	{
		tx.ackReceived = 1U;
	}
	txTick();
	rxStaleCheck();
	rxProcess();
}
