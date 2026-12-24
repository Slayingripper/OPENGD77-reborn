/*
 * APRS receive: HR-C6000 FM RX capture over I2S, fixed-point Bell 202
 * AFSK 1200 demodulator, HDLC deframer and frame queue.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef _OPENGD77_APRS_RX_H_
#define _OPENGD77_APRS_RX_H_

#include <stdint.h>
#include <stdbool.h>

#define APRS_RX_FRAME_MAX       300U

typedef struct
{
	uint32_t callbacks;     /* I2S blocks received */
	uint32_t peak;          /* largest combined sample magnitude */
	uint32_t peak0;         /* largest slot 0 sample magnitude */
	uint32_t peak1;         /* largest slot 1 sample magnitude */
	uint32_t lastPeak0;     /* latest block slot 0 peak */
	uint32_t lastPeak1;     /* latest block slot 1 peak */
	uint32_t bits;          /* reference slicer bit decisions */
	uint32_t flags;         /* HDLC flag bytes seen (any slicer) */
	uint32_t crcErrors;     /* full frames failing the FCS (reference slicer) */
	uint32_t framesOk;      /* frames with a valid FCS */
	uint32_t reqFails;      /* I2S receive re-arm failures */
	/* Hardware state sampled while capture is active (Monitor debug pages). */
	uint32_t saiRcsr;       /* I2S0->RCSR */
	uint32_t saiRcr3;       /* I2S0->RCR3 (RCE bit 16) */
	uint32_t saiRfr;        /* I2S0->RFR (RFP/WFP FIFO pointers) */
	uint32_t dmaErq;        /* DMA0->ERQ */
	uint32_t dmaCsr;        /* DMA0 TCD[1] CSR */
	uint32_t dmaCiter;      /* DMA0 TCD[1] CITER */
	uint32_t hrcI2s;        /* HR-C6000 page 4: 0x22 | 0x2F<<8 | 0x32<<16 | 0x33<<24 */
	uint32_t hrcAudio;      /* HR-C6000 page 4: 0x36 | 0xE0<<8 | 0xE2<<16 | 0x10<<24 */
	uint32_t hrcMisc;       /* HR-C6000 page 4: 0x26 | 0x34<<8 | 0xE4<<16 | 0x06<<24 */
	uint32_t dmaCr;         /* DMA0->CR */
	uint32_t dmaErr;        /* DMA0->ERR */
	uint32_t dmaEs;         /* DMA0->ES */
	uint32_t dmaHrs;        /* DMA0->HRS */
	uint32_t dmaMuxCfg;     /* DMAMUX0->CHCFG[1] */
	uint32_t dmaAttr;       /* DMA0 TCD[1] ATTR */
	uint32_t dmaNbytes;     /* DMA0 TCD[1] NBYTES */
	uint32_t simScgc;       /* SIM->SCGC6 & 0xFFFF | (SIM->SCGC7 & 0xFFFF) << 16 */
} aprsRxDiag_t;

/* Called from the main loop at the 10 ms tick. */
void aprsRxInit(void);
void aprsRxTick(void);
void aprsRxCaptureStop(void);
bool aprsRxI2SActive(void);
bool aprsRxIsCapturing(void);
void aprsRxI2SCallback(void);
void aprsRxGetDiag(aprsRxDiag_t *out);

#endif /* _OPENGD77_APRS_RX_H_ */
