/*
 * APRS receive for GD-77: capture the HR-C6000 FM RX PCM stream from I2S
 * (8 kHz, 16-bit stereo), demodulate 1200 baud Bell 202 AFSK with fixed
 * point quadrature correlators, recover AX.25 HDLC frames and hand complete
 * CRC-valid frames to the APRS engine.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <string.h>
#include "functions/aprsRx.h"
#include "functions/aprs.h"
#include "functions/settings.h"
#include "functions/trx.h"
#include "functions/sound.h"
#include "functions/ticks.h"
#include "functions/voicePrompts.h"
#include "functions/rxPowerSaving.h"
#include "hardware/HR-C6000.h"
#include "interfaces/i2s.h"
#include "interfaces/gpio.h"
#include "user_interface/menuSystem.h"
#include "user_interface/uiGlobals.h"
#include "user_interface/uiUtilities.h"

#define RX_SAMPLE_RATE      8000U
#define RX_BAUD_RATE        1200U
#define RX_CORR_LEN         9U
#define RX_SLICERS          10U
#define RX_REFERENCE_SLICER 3U
#define RX_PLL_STEP         ((uint32_t)(((uint64_t)RX_BAUD_RATE << 32) / RX_SAMPLE_RATE))
#define RX_PLL_ALPHA        48
#define RX_PLL_LOCK_PHASE   0x80000000U
#define RX_DEDUP_SAMPLES    (RX_SAMPLE_RATE / 2U)
#define RX_FCS_RESIDUE      0xF0B8U
#define RX_QUEUE_SLOTS      2U

/* 9 samples at 8 kHz = 1.125 bit periods; this gives much better rejection
 * of the opposite Bell 202 tone and noise than the old 7 tap window. */
static const int32_t markCos[RX_CORR_LEN]  = { 1024, 602, -316, -974, -828, 0, 828, 974, 316 };
static const int32_t markSin[RX_CORR_LEN]  = { 0, 828, 974, 316, -602, -1024, -602, 316, 974 };
static const int32_t spaceCos[RX_CORR_LEN] = { 1024, -160, -974, 465, 828, -724, -602, 912, 316 };
static const int32_t spaceSin[RX_CORR_LEN] = { 0, 1011, -316, -912, 602, 724, -828, -465, 974 };
/* Threshold ratios (mark/space linear amplitude gain squared * 100) covering
 * the ~0..12 dB twist from de-emphasis and discriminator response. */
static const uint16_t spaceGainSq[RX_SLICERS] = { 64U, 100U, 144U, 196U, 289U, 400U, 576U, 784U, 1156U, 1600U };

typedef struct
{
	uint32_t phase;
	uint16_t len;
	uint8_t  rawShift;
	uint8_t  ones;
	uint8_t  acc;
	uint8_t  bitCount;
	uint8_t  lastLevel;
	uint8_t  lastSampled;
	uint8_t  inFrame;
	uint8_t  buf[APRS_RX_FRAME_MAX];
} aprsSlicer_t;

typedef struct
{
	uint16_t len;
	uint8_t  data[APRS_RX_FRAME_MAX];
} aprsRxQueueEntry_t;

static aprsSlicer_t slicers[RX_SLICERS];
static int32_t hist[RX_CORR_LEN * 2U];
static uint32_t histIdx;
static int32_t dcPrevIn;
static int32_t dcPrevOut;
static uint32_t sampleCounter;
static bool hasDelivered;
static uint32_t lastDeliveredAt;
static uint16_t lastFcs;
static uint16_t lastLen;

static aprsRxQueueEntry_t rxQueue[RX_QUEUE_SLOTS];
static volatile uint8_t queueHead;
static volatile uint8_t queueTail;

/* Two DMA blocks: the next transfer is armed before the completed block is
 * decoded, so the decoder never delays re-arming the I2S receive FIFO.
 * The eDMA performs 16-bit transfers, so the destination must be aligned
 * to at least 2 bytes (an odd uint8_t array address raises a DMA address
 * error and halts the eDMA controller). */
static uint8_t i2sRxBuffer[2][WAV_BUFFER_SIZE * 2U] __attribute__((aligned(4)));
static volatile uint8_t i2sRxFillBuf;
static volatile uint8_t captureActive;
static volatile uint8_t captureState;
static uint32_t captureStartMs;
static uint8_t rxFrameCopy[APRS_RX_FRAME_MAX];
static uint32_t lastHwDiagMs;

aprsRxDiag_t aprsRxDiagData;

enum { RXS_OFF = 0, RXS_STARTING, RXS_LISTENING };

static uint16_t fcsCompute(const uint8_t *data, uint16_t len)
{
	uint16_t crc = 0xFFFFU;

	for (uint16_t i = 0; i < len; i++)
	{
		crc ^= data[i];
		for (int b = 0; b < 8; b++)
		{
			crc = (uint16_t)((crc & 1U) ? ((crc >> 1) ^ 0x8408U) : (crc >> 1));
		}
	}
	return crc;
}

static void queueFrame(const uint8_t *frame, uint16_t len)
{
	uint8_t next = (uint8_t)((queueHead + 1U) % RX_QUEUE_SLOTS);

	if ((next == queueTail) || (len > APRS_RX_FRAME_MAX))
	{
		return;
	}
	memcpy(rxQueue[queueHead].data, frame, len);
	rxQueue[queueHead].len = len;
	__DMB();
	queueHead = next;
}

static void frameEnd(aprsSlicer_t *s, uint32_t slicerIdx)
{
	if ((s->len < 18U) || (s->bitCount != 7U))
	{
		return;
	}
	if (fcsCompute(s->buf, s->len) != RX_FCS_RESIDUE)
	{
		if (slicerIdx == RX_REFERENCE_SLICER)
		{
			aprsRxDiagData.crcErrors++;
		}
		return;
	}
	uint16_t fcs = (uint16_t)(s->buf[s->len - 2U] | (s->buf[s->len - 1U] << 8));
	if (hasDelivered && (fcs == lastFcs) && (s->len == lastLen) &&
			((sampleCounter - lastDeliveredAt) < RX_DEDUP_SAMPLES))
	{
		return;
	}
	hasDelivered = true;
	lastFcs = fcs;
	lastLen = s->len;
	lastDeliveredAt = sampleCounter;
	aprsRxDiagData.framesOk++;
	queueFrame(s->buf, (uint16_t)(s->len - 2U));
	(void)slicerIdx;
}

static void hdlcBit(aprsSlicer_t *s, uint32_t slicerIdx, uint8_t bit)
{
	s->rawShift = (uint8_t)((s->rawShift >> 1) | (bit ? 0x80U : 0U));
	if (s->rawShift == 0x7EU)
	{
		if (slicerIdx == RX_REFERENCE_SLICER)
		{
			aprsRxDiagData.flags++;
		}
		if (s->inFrame != 0U)
		{
			frameEnd(s, slicerIdx);
		}
		s->inFrame = 1U;
		s->len = 0U;
		s->bitCount = 0U;
		s->acc = 0U;
		s->ones = 0U;
		return;
	}
	if (bit != 0U)
	{
		s->ones++;
		if (s->ones >= 7U)
		{
			s->inFrame = 0U;
			return;
		}
	}
	else
	{
		uint8_t stuffed = (s->ones == 5U) ? 1U : 0U;
		s->ones = 0U;
		if (stuffed != 0U)
		{
			return;
		}
	}
	if (s->inFrame == 0U)
	{
		return;
	}
	s->acc = (uint8_t)((s->acc >> 1) | (bit ? 0x80U : 0U));
	s->bitCount++;
	if (s->bitCount >= 8U)
	{
		if (s->len >= APRS_RX_FRAME_MAX)
		{
			s->inFrame = 0U;
			return;
		}
		s->buf[s->len++] = s->acc;
		s->bitCount = 0U;
	}
}

static void decoderInit(void)
{
	memset(&aprsRxDiagData, 0, sizeof(aprsRxDiagData));
	memset(slicers, 0, sizeof(slicers));
	memset(hist, 0, sizeof(hist));
	histIdx = 0U;
	dcPrevIn = 0;
	dcPrevOut = 0;
	sampleCounter = 0U;
	hasDelivered = false;
	lastDeliveredAt = 0U;
}

static void decoderProcessSample(int32_t x)
{
	int32_t y = x - dcPrevIn + ((dcPrevOut * 251) >> 8);
	dcPrevIn = x;
	dcPrevOut = y;

	hist[histIdx] = y;
	hist[histIdx + RX_CORR_LEN] = y;
	histIdx++;
	if (histIdx >= RX_CORR_LEN)
	{
		histIdx = 0U;
	}
	const int32_t *w = &hist[histIdx];

	int32_t mi = 0, mq = 0, si = 0, sq = 0;
	for (uint32_t k = 0U; k < RX_CORR_LEN; k++)
	{
		mi += w[k] * markCos[k];
		mq += w[k] * markSin[k];
		si += w[k] * spaceCos[k];
		sq += w[k] * spaceSin[k];
	}
	// Scale the squared energies down so the threshold comparison stays
	// well inside 64 bits even for full-scale summed stereo samples.
	int64_t markSq = (((int64_t)mi * mi) + ((int64_t)mq * mq)) >> 16;
	int64_t spaceSq = (((int64_t)si * si) + ((int64_t)sq * sq)) >> 16;
	sampleCounter++;

	for (uint32_t i = 0U; i < RX_SLICERS; i++)
	{
		aprsSlicer_t *s = &slicers[i];
		uint8_t level = ((markSq * 100) > (spaceSq * (int64_t)spaceGainSq[i])) ? 1U : 0U;

		if (level != s->lastLevel)
		{
			// Tone changes mark bit boundaries. Pull the NCO toward the
			// half-bit point so sampling happens at the centre of each bit.
			int32_t err = (int32_t)(s->phase - RX_PLL_LOCK_PHASE);
			int64_t adjust = ((int64_t)err * RX_PLL_ALPHA) >> 8;
			s->phase -= (uint32_t)(int32_t)adjust;
			s->lastLevel = level;
		}
		uint32_t next = s->phase + RX_PLL_STEP;
		if (next < s->phase)
		{
			uint8_t bit = (level == s->lastSampled) ? 1U : 0U;
			s->lastSampled = level;
			if (i == RX_REFERENCE_SLICER)
			{
				aprsRxDiagData.bits++;
			}
			hdlcBit(s, i, bit);
		}
		s->phase = next;
	}
}

static void decoderProcessBuffer(const uint8_t *buf, size_t len)
{
	uint32_t blockPeak0 = 0U;
	uint32_t blockPeak1 = 0U;

	for (size_t i = 0; i + 3U < len; i += 4U)
	{
		int16_t s0 = (int16_t)((uint16_t)buf[i] | ((uint16_t)buf[i + 1U] << 8));
		int16_t s1 = (int16_t)((uint16_t)buf[i + 2U] | ((uint16_t)buf[i + 3U] << 8));
		uint32_t a0 = (s0 < 0) ? (uint32_t)(-(int32_t)s0) : (uint32_t)s0;
		uint32_t a1 = (s1 < 0) ? (uint32_t)(-(int32_t)s1) : (uint32_t)s1;
		if (a0 > blockPeak0) blockPeak0 = a0;
		if (a1 > blockPeak1) blockPeak1 = a1;
		int32_t sum = (int32_t)s0 + (int32_t)s1;
		uint32_t asum = (sum < 0) ? (uint32_t)(-sum) : (uint32_t)sum;
		if (asum > aprsRxDiagData.peak) aprsRxDiagData.peak = asum;
		// FM RX audio is normally identical on both I2S slots; summing also
		// works if the codec puts the audio on only one of them.
		decoderProcessSample(sum);
	}
	if (blockPeak0 > aprsRxDiagData.peak0) aprsRxDiagData.peak0 = blockPeak0;
	if (blockPeak1 > aprsRxDiagData.peak1) aprsRxDiagData.peak1 = blockPeak1;
	aprsRxDiagData.lastPeak0 = blockPeak0;
	aprsRxDiagData.lastPeak1 = blockPeak1;
}

static uint8_t hrcReadDiagReg(uint8_t reg)
{
	volatile uint8_t v = 0U;

	if (SPI0ReadPageRegByte(0x04, reg, &v) != 0)
	{
		return 0U;
	}
	return v;
}

static void aprsRxSampleHardwareDiag(void)
{
	aprsRxDiagData.saiRcsr = I2S0->RCSR;
	aprsRxDiagData.saiRcr3 = I2S0->RCR3;
	aprsRxDiagData.saiRfr = I2S0->RFR[0];
	aprsRxDiagData.dmaErq = DMA0->ERQ;
	aprsRxDiagData.dmaCsr = DMA0->TCD[1].CSR;
	aprsRxDiagData.dmaCiter = DMA0->TCD[1].CITER_ELINKNO & 0x7FFFU;

	aprsRxDiagData.hrcI2s = (uint32_t)hrcReadDiagReg(0x22) |
			((uint32_t)hrcReadDiagReg(0x2F) << 8) |
			((uint32_t)hrcReadDiagReg(0x32) << 16) |
			((uint32_t)hrcReadDiagReg(0x33) << 24);
	aprsRxDiagData.hrcAudio = (uint32_t)hrcReadDiagReg(0x36) |
			((uint32_t)hrcReadDiagReg(0xE0) << 8) |
			((uint32_t)hrcReadDiagReg(0xE2) << 16) |
			((uint32_t)hrcReadDiagReg(0x10) << 24);
	aprsRxDiagData.hrcMisc = (uint32_t)hrcReadDiagReg(0x26) |
			((uint32_t)hrcReadDiagReg(0x34) << 8) |
			((uint32_t)hrcReadDiagReg(0xE4) << 16) |
			((uint32_t)hrcReadDiagReg(0x06) << 24);

	aprsRxDiagData.dmaCr = DMA0->CR;
	aprsRxDiagData.dmaErr = DMA0->ERR;
	aprsRxDiagData.dmaEs = DMA0->ES;
	aprsRxDiagData.dmaHrs = DMA0->HRS;
	aprsRxDiagData.dmaMuxCfg = DMAMUX0->CHCFG[1];
	aprsRxDiagData.dmaAttr = DMA0->TCD[1].ATTR;
	aprsRxDiagData.dmaNbytes = DMA0->TCD[1].NBYTES_MLNO;
	aprsRxDiagData.simScgc = (SIM->SCGC6 & 0xFFFFU) | ((SIM->SCGC7 & 0xFFFFU) << 16);
}

void aprsRxGetDiag(aprsRxDiag_t *out)
{
	if (out != NULL)
	{
		*out = aprsRxDiagData;
	}
}

bool aprsRxI2SActive(void)
{
	return (captureActive != 0U);
}

bool aprsRxIsCapturing(void)
{
	return (captureState != RXS_OFF);
}

void aprsRxI2SCallback(void)
{
	if (captureActive == 0U)
	{
		return;
	}
	uint8_t doneBuf = i2sRxFillBuf;
	uint8_t nextBuf = (uint8_t)(doneBuf ^ 1U);
	i2sRxFillBuf = nextBuf;
	aprsRxDiagData.callbacks++;
	// Re-arm the next block first: decoding must never overrun the codec's
	// small receive FIFO while it runs in interrupt context.
	if (I2STransferReceive(i2sRxBuffer[nextBuf], sizeof(i2sRxBuffer[nextBuf])) == false)
	{
		aprsRxDiagData.reqFails++;
		captureActive = 0U;
		captureState = RXS_STARTING;
		captureStartMs = fw_millis();
		return;
	}
	decoderProcessBuffer(i2sRxBuffer[doneBuf], sizeof(i2sRxBuffer[doneBuf]));
}

static bool menuWantsAprsRx(int menu)
{
	if ((menu == MENU_APRS_MONITOR) || (menu == MENU_APRS_INBOX) ||
			(menu == MENU_APRS_MESSAGE) || (menu == MENU_APRS_SENT))
	{
		return true;
	}
	return false;
}

static bool captureAllowed(void)
{
	int menu = menuSystemGetCurrentMenuNumber();
	if (trxGetMode() != RADIO_MODE_ANALOG)
	{
		return false;
	}
	if (trxTransmissionEnabled || trxIsTransmitting || aprsIsTransmitting())
	{
		return false;
	}
	if ((melody_play != NULL) || voicePromptsIsPlaying())
	{
		return false;
	}
	if ((settingsUsbMode == USB_MODE_HOTSPOT) || uiDataGlobal.Scan.active ||
			uiVFOModeIsScanning() || uiChannelModeIsScanning() ||
			(menu == UI_TX_SCREEN))
	{
		return false;
	}
	if (((nonVolatileSettings.aprs.flags & APRS_FLAG_BG_RX) == 0U) && !menuWantsAprsRx(menu))
	{
		return false;
	}
	return true;
}

void aprsRxCaptureStop(void)
{
	uint8_t wasActive = captureActive;
	bool wasEnabled = (captureState != RXS_OFF);
	captureActive = 0U;
	captureState = RXS_OFF;
	if (wasActive != 0U)
	{
		I2STerminateReceive();
	}
	HRC6000StopFMRxCapture();
	if (wasEnabled)
	{
		// Analog FM listening returns the speaker amplifier input to the
		// direct AT1846S audio path (PTC5 high).
		GPIO_PinWrite(GPIO_RX_audio_mux, Pin_RX_audio_mux, 1);
	}
}

void aprsRxInit(void)
{
	captureActive = 0U;
	captureState = RXS_OFF;
	queueHead = 0U;
	queueTail = 0U;
	captureStartMs = 0U;
	lastHwDiagMs = 0U;
	decoderInit();
}

void aprsRxTick(void)
{
	uint32_t now = fw_millis();

	if ((captureState != RXS_OFF) && (captureAllowed() == false))
	{
		aprsRxCaptureStop();
	}
	else if ((captureState == RXS_OFF) && captureAllowed())
	{
		// A sleeping receiver would miss packets and may have the HR-C6000
		// powered down; wake it and hold power saving off while capturing.
		rxPowerSavingSetState(ECOPHASE_POWERSAVE_INACTIVE);
		// On the GD-77 PTC5 selects the speaker amplifier source: low routes
		// the AT1846S FM audio into the HR-C6000 (and its line-out to the amp)
		// so the FM demodulator can feed the I2S RX PCM stream.  High bypasses
		// the HR-C6000 straight to the amplifier.
		GPIO_PinWrite(GPIO_RX_audio_mux, Pin_RX_audio_mux, 0);
		// Match the proven DMR TX start order: reset the SAI/FIFO state, then
		// put the codec into I2S master mode before arming RX DMA.
		I2SReset();
		HRC6000StartFMRxCapture();
		decoderInit();
		queueHead = 0U;
		queueTail = 0U;
		captureState = RXS_STARTING;
		captureStartMs = now;
	}
	else if ((captureState == RXS_STARTING) && ((uint32_t)(now - captureStartMs) >= 30U))
	{
		I2STerminateReceive();
		I2SPrepareReceive();
		memset(i2sRxBuffer[0], 0, sizeof(i2sRxBuffer[0]));
		memset(i2sRxBuffer[1], 0, sizeof(i2sRxBuffer[1]));
		i2sRxFillBuf = 0U;
		if (I2STransferReceive(i2sRxBuffer[0], sizeof(i2sRxBuffer[0])))
		{
			captureActive = 1U;
			captureState = RXS_LISTENING;
			aprsRxSampleHardwareDiag();
			lastHwDiagMs = now;
		}
		else
		{
			aprsRxDiagData.reqFails++;
			captureStartMs = now;
		}
	}

	if ((captureState != RXS_OFF) && ((uint32_t)(now - lastHwDiagMs) >= 100U))
	{
		aprsRxSampleHardwareDiag();
		lastHwDiagMs = now;
	}

	while (queueTail != queueHead)
	{
		uint8_t tail = queueTail;
		uint16_t len = rxQueue[tail].len;
		if (len > APRS_RX_FRAME_MAX)
		{
			len = APRS_RX_FRAME_MAX;
		}
		memcpy(rxFrameCopy, rxQueue[tail].data, len);
		__DMB();
		queueTail = (uint8_t)((tail + 1U) % RX_QUEUE_SLOTS);
		aprsHandleReceivedFrame(rxFrameCopy, len);
	}
}
