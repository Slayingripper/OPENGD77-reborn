/*
 * DMR SMS PDU handling (ETSI TS 102 361-1 data PDUs, cleartext only).
 *
 * Receive side: data header / rate 1/2 / rate 3/4 burst reassembly, packet
 * CRC32 completion, retransmission merge, link-layer Response (ACK) builder
 * and text decoding for the formats used by TYT/Motorola radios and
 * BrandMeister.
 *
 * Transmit side: builds the stock TYT/ETSI IPv4 + UDP(4007) + TMS cleartext
 * packet and the CSBK preamble, data header and rate 1/2 blocks.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <string.h>
#include "functions/dmrSmsPdu.h"

/* Data header DPF values (ETSI TS 102 361-1 9.2). */
#define DPF_RESPONSE        0x01U
#define DPF_UNCONFIRMED     0x02U
#define DPF_CONFIRMED       0x03U
#define DPF_DEFINED_SHORT   0x0DU
#define DPF_RAW_SHORT       0x0EU
#define DPF_PROPRIETARY     0x0FU

#define BLK_R12_LEN         12U
#define BLK_R34_LEN         18U
#define BLK_CONFIRMED_OFF   2U
#define ALT_MAX_DIFF_BLOCKS 4
#define UDP_TMS_PORT        4007U
#define TYT_FMT_PREFIX      5

static uint16_t crc16Ccitt(const uint8_t *data, int len)
{
	uint16_t crc = 0;

	for (int i = 0; i < len; i++)
	{
		for (int k = 7; k >= 0; k--)
		{
			int bit = ((data[i] >> k) & 1);

			if ((((crc >> 15) & 1) ^ bit) != 0)
			{
				crc = (uint16_t)((crc << 1) ^ 0x1021U);
			}
			else
			{
				crc = (uint16_t)(crc << 1);
			}
		}
	}
	return (uint16_t)(crc ^ 0xFFFFU);
}

void dmrSmsHdrCrc(const uint8_t *hdr10, uint8_t out2[2])
{
	uint16_t v = (uint16_t)(crc16Ccitt(hdr10, 10) ^ 0xCCCCU);

	out2[0] = (uint8_t)(v >> 8);
	out2[1] = (uint8_t)(v & 0xFFU);
}

/* DMR packet CRC32: byte pairs swapped, poly 0x04C11DB7, over len - 4 bytes. */
static uint32_t crc32Over(const uint8_t *a, const uint8_t *b, int blkLen, uint32_t newMask, int len)
{
	uint32_t crc = 0;
	int nbits = ((len * 8) - 32);
	int bitno = 0;

	for (int i = 0; (i + 1) < len; i += 2)
	{
		for (int pass = 0; pass < 2; pass++)
		{
			int idx = ((pass == 0) ? (i + 1) : i);
			uint8_t byte;

			if (b == NULL)
			{
				byte = a[idx];
			}
			else
			{
				int blk = (idx / blkLen);
				byte = (((newMask >> blk) & 1U) ? a[idx] : b[idx]);
			}

			for (int k = 7; k >= 0; k--)
			{
				if (bitno >= nbits)
				{
					goto done;
				}

				int bit = ((byte >> k) & 1);

				if ((((crc >> 31) & 1U) ^ (uint32_t)bit) != 0U)
				{
					crc = ((crc << 1) ^ 0x04C11DB7U);
				}
				else
				{
					crc = (crc << 1);
				}
				bitno++;
			}
		}
	}
done:
	return (((crc & 0xFFU) << 24) | ((crc & 0xFF00U) << 8) | ((crc >> 8) & 0xFF00U) | ((crc >> 24) & 0xFFU));
}

uint32_t dmrSmsCrc32(const uint8_t *pdu, int len)
{
	return crc32Over(pdu, NULL, 1, 0U, len);
}

static inline uint8_t candByte(const dmrSmsRx_t *rx, int i, uint32_t newMask, int blkLen)
{
	int b = (i / blkLen);

	return (((newMask >> b) & 1U) ? rx->acc[i] : rx->pdu[i]);
}

static bool candCrcOk(const dmrSmsRx_t *rx, int total, uint32_t newMask, int blkLen)
{
	if (total < 8)
	{
		return false;
	}

	uint32_t want = (((uint32_t)candByte(rx, (total - 4), newMask, blkLen) << 24) |
			((uint32_t)candByte(rx, (total - 3), newMask, blkLen) << 16) |
			((uint32_t)candByte(rx, (total - 2), newMask, blkLen) << 8) |
			(uint32_t)candByte(rx, (total - 1), newMask, blkLen));

	if (newMask == 0xFFFFFFFFU)
	{
		return (crc32Over(rx->acc, NULL, 1, 0U, total) == want);
	}
	return (crc32Over(rx->acc, rx->pdu, blkLen, newMask, total) == want);
}

static void accReset(dmrSmsRx_t *rx)
{
	rx->haveHeader = 0U;
	rx->enc = 0U;
	rx->confirmed = 0U;
	rx->defined = 0U;
	rx->count = 0U;
	rx->blkLen = BLK_R12_LEN;
	rx->padBytes = 0U;
	rx->respReq = 0U;
}

void dmrSmsRxInit(dmrSmsRx_t *rx)
{
	memset(rx, 0, sizeof(dmrSmsRx_t));
	accReset(rx);
}

static uint8_t identity(const dmrSmsRx_t *rx)
{
	return (uint8_t)((rx->confirmed ? DPF_CONFIRMED : DPF_UNCONFIRMED) |
			(rx->defined ? 0x40U : 0U) | (rx->group ? 0x80U : 0U));
}

void dmrSmsRxCallEnd(dmrSmsRx_t *rx)
{
	int total = (rx->count * rx->blkLen);

	if (rx->hold)
	{
		return;
	}

	if (rx->haveHeader && (rx->enc == 0U) && (rx->count >= 2U) && (rx->ready == 0U) && (total <= (int)DMR_SMS_PDU_MAX))
	{
		memcpy(rx->pdu, rx->acc, (size_t)total);
		rx->altCount = rx->count;
		rx->altBlkLen = rx->blkLen;
		rx->altHdr = identity(rx);
		rx->altSrc = rx->src;
		rx->altDst = rx->dst;
	}
	accReset(rx);
}

static void dataHeader(dmrSmsRx_t *rx, const uint8_t *p)
{
	uint8_t dpf = (uint8_t)(p[0] & 0x0FU);

	if (dpf == DPF_RESPONSE)
	{
		/* Link-layer acknowledgement (Response packet) from a peer. */
		rx->responseSrc = (((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7]);
		rx->responseNs = (uint8_t)(p[9] & 0x07U);
		rx->responseReady = 1U;
		return;
	}

	if ((dpf == DPF_PROPRIETARY) && (p[1] == 0x10U))
	{
		/* Motorola ENC extended header: encrypted, not read and not acknowledged. */
		rx->enc = 1U;
		rx->haveHeader = 0U;
		rx->count = 0U;
		rx->altCount = 0U;
		return;
	}

	if ((dpf != DPF_UNCONFIRMED) && (dpf != DPF_CONFIRMED) && (dpf != DPF_DEFINED_SHORT) && (dpf != DPF_RAW_SHORT))
	{
		return; /* other proprietary/UDT headers are not ours */
	}

	rx->group = ((p[0] & 0x80U) ? 1U : 0U);
	rx->respReq = ((p[0] & 0x40U) ? 1U : 0U);
	rx->dst = (((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 8) | p[4]);
	rx->src = (((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7]);
	rx->confirmed = ((dpf == DPF_CONFIRMED) ? 1U : 0U);
	rx->defined = (((dpf == DPF_DEFINED_SHORT) || (dpf == DPF_RAW_SHORT)) ? 1U : 0U);
	rx->ddFormat = ((dpf == DPF_DEFINED_SHORT) ? (uint8_t)(p[8] >> 2) : 0x03U);
	rx->hdrSeq = p[9];
	rx->padBytes = (rx->defined ? (uint8_t)(p[9] / 8U) :
			(uint8_t)((((p[0] >> 4) & 0x03U) << 4) | (p[1] & 0x0FU)));
	rx->blkLen = BLK_R12_LEN;
	rx->count = 0U;
	rx->enc = 0U;
	rx->haveHeader = 1U;

	if (rx->altCount && ((rx->src != rx->altSrc) || (rx->dst != rx->altDst) || (identity(rx) != rx->altHdr)))
	{
		rx->altCount = 0U;
	}
}

static void buildAck(dmrSmsRx_t *rx, uint32_t ourId)
{
	uint8_t ns = (rx->confirmed ? (uint8_t)((rx->hdrSeq >> 4) & 0x07U) : 0U);

	rx->ack[0] = 0x01U;
	rx->ack[1] = 0x40U;
	rx->ack[2] = (uint8_t)(rx->src >> 16);
	rx->ack[3] = (uint8_t)(rx->src >> 8);
	rx->ack[4] = (uint8_t)rx->src;
	rx->ack[5] = (uint8_t)(ourId >> 16);
	rx->ack[6] = (uint8_t)(ourId >> 8);
	rx->ack[7] = (uint8_t)ourId;
	rx->ack[8] = 0x00U;
	rx->ack[9] = (uint8_t)(0x08U | ns);
	dmrSmsHdrCrc(rx->ack, &rx->ack[10]);
	rx->ackReady = 1U;
}

bool dmrSmsRxFeed(dmrSmsRx_t *rx, int dataType, const uint8_t *p, uint32_t ourId)
{
	uint8_t raw;
	uint8_t off;
	uint8_t blkLen;
	int total;
	uint32_t mask;
	bool stripped;

	if (rx->hold)
	{
		return false;
	}

	if (dataType == DMR_SMS_DT_DATA_HEADER)
	{
		dataHeader(rx, p);
		return false;
	}

	if (((dataType != DMR_SMS_DT_RATE12_DATA) && (dataType != DMR_SMS_DT_RATE34_DATA)) || (rx->haveHeader == 0U))
	{
		return false;
	}

	raw = ((dataType == DMR_SMS_DT_RATE34_DATA) ? BLK_R34_LEN : BLK_R12_LEN);
	off = (rx->confirmed ? BLK_CONFIRMED_OFF : 0U);
	blkLen = (uint8_t)(raw - off);

	if ((rx->count > 0U) && (blkLen != rx->blkLen))
	{
		rx->count = 0U;
	}
	if ((((rx->count + 1U) * blkLen) > DMR_SMS_PDU_MAX) || (rx->ready != 0U))
	{
		return false;
	}

	rx->blkLen = blkLen;
	memcpy(&rx->acc[rx->count * blkLen], (p + off), blkLen);
	rx->count++;

	total = (rx->count * blkLen);
	mask = 0xFFFFFFFFU;
	stripped = false;

	/* Short data with response requested may arrive in confirmed-style blocks
	 * (2 byte DBSN/CRC-9 prefix); the packet CRC32 decides. */
	if (rx->defined && rx->respReq && (rx->altCount == 0U) && (rx->ready == 0U) && (candCrcOk(rx, total, mask, blkLen) == false))
	{
		int sl = (blkLen - BLK_CONFIRMED_OFF);
		int t2 = (rx->count * sl);

		if (t2 >= 8)
		{
			for (int b = 0; b < rx->count; b++)
			{
				memcpy(&rx->pdu[b * sl], &rx->acc[(b * blkLen) + BLK_CONFIRMED_OFF], (size_t)sl);
			}

			uint32_t want = (((uint32_t)rx->pdu[t2 - 4] << 24) | ((uint32_t)rx->pdu[t2 - 3] << 16) |
					((uint32_t)rx->pdu[t2 - 2] << 8) | rx->pdu[t2 - 1]);

			if (dmrSmsCrc32(rx->pdu, t2) == want)
			{
				stripped = true;
				total = t2;
			}
		}
	}

	if ((stripped == false) && (candCrcOk(rx, total, mask, blkLen) == false))
	{
		uint32_t diff = 0U;
		int ndiff = 0;

		if ((rx->altCount != rx->count) || (rx->altBlkLen != blkLen) || (rx->enc != 0U) ||
				(rx->altSrc != rx->src) || (rx->altDst != rx->dst) || (rx->altHdr != identity(rx)))
		{
			return false;
		}

		for (int b = 0; b < rx->count; b++)
		{
			if (memcmp(&rx->acc[b * blkLen], &rx->pdu[b * blkLen], blkLen) != 0)
			{
				diff |= (1U << b);
				ndiff++;
			}
		}
		if ((ndiff == 0) || (ndiff > ALT_MAX_DIFF_BLOCKS))
		{
			return false;
		}

		mask = 0U;
		for (uint32_t sub = ((diff - 1U) & diff); sub != 0U; sub = ((sub - 1U) & diff))
		{
			if (candCrcOk(rx, total, sub, blkLen))
			{
				mask = sub;
				break;
			}
		}
		if (mask == 0U)
		{
			return false;
		}
	}

	if (rx->enc)
	{
		accReset(rx);
		rx->altCount = 0U;
		return false;
	}

	if (stripped == false)
	{
		for (int i = 0; i < total; i++)
		{
			rx->pdu[i] = candByte(rx, i, mask, blkLen);
		}
	}
	rx->altCount = 0U;
	rx->info.len = (uint16_t)total;
	rx->info.src = rx->src;
	rx->info.dst = rx->dst;
	rx->info.group = rx->group;
	rx->info.defined = rx->defined;
	rx->info.ddFormat = rx->ddFormat;
	rx->info.padBytes = rx->padBytes;

	if ((rx->group == 0U) && rx->respReq && (rx->dst == ourId) && (ourId != 0U))
	{
		buildAck(rx, ourId);
	}

	rx->ready = 1U;
	accReset(rx);
	return true;
}

bool dmrSmsRxHold(dmrSmsRx_t *rx)
{
	rx->hold = 1U;
	if (rx->ready || (rx->haveHeader && (rx->count > 0U)))
	{
		rx->hold = 0U;
		return false;
	}
	rx->altCount = 0U;
	accReset(rx);
	return true;
}

void dmrSmsRxRelease(dmrSmsRx_t *rx)
{
	rx->altCount = 0U;
	accReset(rx);
	rx->hold = 0U;
}

bool dmrSmsPduForUs(const dmrSmsPduInfo_t *info, uint32_t ourId)
{
	return (info->group || (info->dst == ourId) || (info->dst == 0xFFFFFFU));
}

bool dmrSmsRxTakeResponse(dmrSmsRx_t *rx, uint32_t *src, uint8_t *ns)
{
	if (rx->responseReady == 0U)
	{
		return false;
	}
	if (src != NULL)
	{
		*src = rx->responseSrc;
	}
	if (ns != NULL)
	{
		*ns = rx->responseNs;
	}
	rx->responseReady = 0U;
	return true;
}

/* --- text decoding ---------------------------------------------------------------------- */
static const char latin1Base[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
static const char latinExtABase[] =
		"AaAaAaCcCcCcCcDd" "DdEeEeEeEeEeGgGg" "GgGgHhHhIiIiIiIi" "IiJjJjKkkLlLlLlL"
		"lLlNnNnNnnNnOoOo" "OoOoRrRrRrSsSsSs" "SsTtTtTtUuUuUuUu" "UuUuWwYyYZzZzZzs";

char dmrSmsMapChar(uint32_t cp)
{
	if ((cp >= 0x20U) && (cp < 0x7FU))
	{
		return (char)cp;
	}
	if ((cp == 0x0AU) || (cp == 0x0DU) || (cp == 0x09U) || (cp == 0xA0U))
	{
		return ' ';
	}
	if (cp < 0xA0U)
	{
		return 0;
	}
	if ((cp >= 0xC0U) && (cp <= 0xFFU))
	{
		return latin1Base[cp - 0xC0U];
	}
	if ((cp >= 0x100U) && (cp <= 0x17FU))
	{
		return latinExtABase[cp - 0x100U];
	}
	switch (cp)
	{
		case 0x2018U: case 0x2019U: case 0xB4U: return '\'';
		case 0x201CU: case 0x201DU: case 0x201EU: case 0xABU: case 0xBBU: return '"';
		case 0x2013U: case 0x2014U: return '-';
		case 0x2026U: return '.';
		case 0xB0U: return 'o';
		case 0x20ACU: return 'E';
		default: return '?';
	}
}

static uint32_t latin2ToCodepoint(uint8_t b)
{
	switch (b)
	{
		case 0xA1U: return 0x104U;
		case 0xA3U: return 0x141U;
		case 0xA6U: return 0x15AU;
		case 0xACU: return 0x179U;
		case 0xAFU: return 0x17BU;
		case 0xB1U: return 0x105U;
		case 0xB3U: return 0x142U;
		case 0xB6U: return 0x15BU;
		case 0xBCU: return 0x17AU;
		case 0xBFU: return 0x17CU;
		case 0xC6U: return 0x106U;
		case 0xCAU: return 0x118U;
		case 0xD1U: return 0x143U;
		case 0xE6U: return 0x107U;
		case 0xEAU: return 0x119U;
		case 0xF1U: return 0x144U;
		default: return b;
	}
}

static int textDecode(const uint8_t *p, int len, uint8_t fmt, char *out, int outMax)
{
	int n = 0;
	int printable = 0;
	int step;
	bool le = ((fmt == 0x15U) || (fmt == 0x18U));

	if ((len <= 0) || (outMax <= 1) || (fmt <= 0x01U) || (fmt == 0x08U) || (fmt == 0x09U) || (fmt > 0x18U))
	{
		return -1;
	}
	step = ((fmt >= 0x16U) ? 4 : (((fmt >= 0x13U) && (fmt <= 0x15U)) ? 2 : 1));

	for (int i = 0; ((i + step - 1) < len) && (n < (outMax - 1)); )
	{
		uint32_t cp;

		if (step == 1)
		{
			cp = p[i++];
			if (fmt == 0x12U) /* UTF-8 */
			{
				int more = ((cp >= 0xF0U) ? 3 : ((cp >= 0xE0U) ? 2 : ((cp >= 0xC0U) ? 1 : 0)));

				if (more)
				{
					cp &= (0x3FU >> more);
					while ((more-- > 0) && (i < len) && ((p[i] & 0xC0U) == 0x80U))
					{
						cp = ((cp << 6) | (p[i++] & 0x3FU));
					}
				}
			}
			else if (fmt == 0x04U) /* ISO 8859-2 */
			{
				cp = latin2ToCodepoint((uint8_t)cp);
			}
			else if ((fmt != 0x03U) && (cp >= 0x80U))
			{
				cp = '?';
			}
		}
		else if (step == 2)
		{
			cp = (le ? (uint32_t)(p[i] | (p[i + 1] << 8)) : (uint32_t)((p[i] << 8) | p[i + 1]));
			i += 2;
		}
		else
		{
			cp = (le ? ((uint32_t)p[i] | ((uint32_t)p[i + 1] << 8) | ((uint32_t)p[i + 2] << 16) | ((uint32_t)p[i + 3] << 24))
					: (((uint32_t)p[i] << 24) | ((uint32_t)p[i + 1] << 16) | ((uint32_t)p[i + 2] << 8) | (uint32_t)p[i + 3]));
			i += 4;
		}

		if (cp == 0U)
		{
			break;
		}

		char c = dmrSmsMapChar(cp);

		if (c == 0)
		{
			continue;
		}
		if ((c == ' ') && ((n == 0) || (out[n - 1] == ' ')))
		{
			continue;
		}
		out[n++] = c;
		if (c != ' ')
		{
			printable++;
		}
	}

	while ((n > 0) && (out[n - 1] == ' '))
	{
		n--;
	}
	out[n] = 0;
	return ((printable > 0) ? n : -1);
}

static int ipDecode(const uint8_t *p, int len, char *out, int outMax, dmrSmsPduMeta_t *meta)
{
	if ((len < 34) || ((p[0] >> 4) != 4U) || (p[9] != 0x11U))
	{
		return -1;
	}

	int ihl = ((p[0] & 0x0FU) * 4);
	int iptot = ((p[2] << 8) | p[3]);
	int udp = ihl;
	int start = (udp + 8 + 6);

	if (ihl < 20)
	{
		return -1;
	}
	if (iptot > len)
	{
		iptot = len;
	}
	if ((start > iptot) || (((p[udp + 2] << 8) | p[udp + 3]) != UDP_TMS_PORT))
	{
		return -1;
	}

	meta->format = DMR_SMS_FMT_IP;
	meta->ipId = (uint16_t)((p[4] << 8) | p[5]);
	meta->seq = p[udp + 8 + 4];
	return textDecode(&p[start], (iptot - start), 0x15U, out, outMax);
}

int dmrSmsPduDecode(const uint8_t *pdu, const dmrSmsPduInfo_t *info, char *text, int textMax, dmrSmsPduMeta_t *meta)
{
	int len = info->len;
	int body;
	int r;

	if (meta != NULL)
	{
		memset(meta, 0, sizeof(dmrSmsPduMeta_t));
	}
	if ((len < 8) || (len > (int)DMR_SMS_PDU_MAX) || (textMax < 2))
	{
		return -1;
	}

	uint32_t want = (((uint32_t)pdu[len - 4] << 24) | ((uint32_t)pdu[len - 3] << 16) |
			((uint32_t)pdu[len - 2] << 8) | (uint32_t)pdu[len - 1]);
	if (dmrSmsCrc32(pdu, len) != want)
	{
		return -1;
	}

	body = (len - 4 - info->padBytes);
	if (body <= 0)
	{
		return -1;
	}

	if (info->defined)
	{
		if (meta != NULL)
		{
			meta->format = DMR_SMS_FMT_SHORT;
		}
		return textDecode(pdu, body, info->ddFormat, text, textMax);
	}

	r = ipDecode(pdu, (len - 4), text, textMax, meta);
	if (r > 0)
	{
		return r;
	}

	/* Stock TYT "DMR format": [seq] 00 [00 | 02] 01 01, UTF-16BE text. */
	if ((body >= (TYT_FMT_PREFIX + 2)) && (pdu[1] == 0x00U) && (pdu[3] == 0x01U) && (pdu[4] == 0x01U))
	{
		if (meta != NULL)
		{
			memset(meta, 0, sizeof(dmrSmsPduMeta_t));
			meta->format = DMR_SMS_FMT_TYT;
			meta->seq = pdu[0];
		}
		return textDecode(&pdu[TYT_FMT_PREFIX], (body - TYT_FMT_PREFIX), 0x14U, text, textMax);
	}
	return -1;
}

/* --- transmit --------------------------------------------------------------------------- */
#define TMS_HDR_LEN    10
#define CSBK_PREAMBLE  0xBDU

static uint32_t onesSum(uint32_t sum, const uint8_t *b, int len)
{
	for (int i = 0; i < len; i += 2)
	{
		sum += (((uint32_t)b[i] << 8) | (((i + 1) < len) ? b[i + 1] : 0U));
	}
	return sum;
}

static uint16_t onesFold(uint32_t sum)
{
	while (sum >> 16)
	{
		sum = ((sum & 0xFFFFU) + (sum >> 16));
	}
	return (uint16_t)(~sum & 0xFFFFU);
}

static void put24(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 16);
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)v;
}

void dmrSmsTxPreamble(uint8_t out[12], uint32_t src, uint32_t dst, bool group, uint8_t following)
{
	uint16_t v;

	out[0] = CSBK_PREAMBLE;
	out[1] = 0x00U;
	out[2] = (group ? 0xC0U : 0x80U);
	out[3] = following;
	put24(&out[4], dst);
	put24(&out[7], src);
	v = (uint16_t)(crc16Ccitt(out, 10) ^ 0xA5A5U);
	out[10] = (uint8_t)(v >> 8);
	out[11] = (uint8_t)v;
}

int dmrSmsTxBuildEx(uint8_t *pdu, int pduMax, uint8_t hdr[12], const char *text,
		uint32_t src, uint32_t dst, bool group, bool requestAck,
		uint16_t ipId, uint8_t tmsSeq)
{
	int n = (int)strlen(text);
	int tmsLen;
	int udpLen;
	int ipLen;
	int total;
	int pad;
	uint8_t *ip;
	uint8_t *udp;
	uint8_t *tms;
	uint16_t c;

	if (n > (int)DMR_SMS_TEXT_MAX)
	{
		n = (int)DMR_SMS_TEXT_MAX;
	}
	if (n == 0)
	{
		return 0;
	}

	tmsLen = (TMS_HDR_LEN + (2 * n));
	udpLen = (8 + tmsLen);
	ipLen = (20 + udpLen);
	total = ((((ipLen + 4) + (int)DMR_SMS_TX_BLOCK_LEN - 1) / (int)DMR_SMS_TX_BLOCK_LEN) * (int)DMR_SMS_TX_BLOCK_LEN);
	pad = (total - 4 - ipLen);
	if (total > pduMax)
	{
		return 0;
	}

	ip = pdu;
	udp = &pdu[20];
	tms = &pdu[28];
	memset(pdu, 0, (size_t)total);

	tms[0] = (uint8_t)((tmsLen - 2) >> 8);
	tms[1] = (uint8_t)(tmsLen - 2);
	tms[2] = 0xA0U;
	tms[3] = 0x00U;
	tms[4] = tmsSeq;
	tms[5] = 0x04U;
	tms[6] = 0x0DU;
	tms[8] = 0x0AU;
	for (int i = 0; i < n; i++)
	{
		uint8_t ch = (uint8_t)text[i];

		if (((ch >= 0x20U) && (ch < 0x7FU)) || (ch == '\r') || (ch == '\n'))
		{
			tms[TMS_HDR_LEN + (2 * i)] = ch;
		}
		else
		{
			tms[TMS_HDR_LEN + (2 * i)] = (uint8_t)'?';
		}
	}

	/* IPv4 */
	ip[0] = 0x45U;
	ip[2] = (uint8_t)(ipLen >> 8);
	ip[3] = (uint8_t)ipLen;
	ip[4] = (uint8_t)(ipId >> 8);
	ip[5] = (uint8_t)ipId;
	ip[8] = 0x40U;
	ip[9] = 0x11U;
	ip[12] = 0x0CU;
	put24(&ip[13], src);
	ip[16] = (group ? 0xE1U : 0x0CU);
	put24(&ip[17], dst);
	c = onesFold(onesSum(0U, ip, 20));
	ip[10] = (uint8_t)(c >> 8);
	ip[11] = (uint8_t)c;

	/* UDP 4007 -> 4007 */
	udp[0] = 0x0FU;
	udp[1] = 0xA7U;
	udp[2] = 0x0FU;
	udp[3] = 0xA7U;
	udp[4] = (uint8_t)(udpLen >> 8);
	udp[5] = (uint8_t)udpLen;
	c = onesFold(onesSum((0x0011U + (uint32_t)udpLen), &ip[12], 8) + onesSum(0U, udp, udpLen));
	if (c == 0U)
	{
		c = 0xFFFFU;
	}
	udp[6] = (uint8_t)(c >> 8);
	udp[7] = (uint8_t)c;

	/* Packet CRC32 after pad octets */
	uint32_t crc = dmrSmsCrc32(pdu, total);

	pdu[total - 4] = (uint8_t)(crc >> 24);
	pdu[total - 3] = (uint8_t)(crc >> 16);
	pdu[total - 2] = (uint8_t)(crc >> 8);
	pdu[total - 1] = (uint8_t)crc;

	int blocks = (total / (int)DMR_SMS_TX_BLOCK_LEN);

	hdr[0] = (uint8_t)((group ? 0x80U : 0x00U) | ((pad & 0x10) ? 0x10U : 0x00U) |
			(requestAck ? 0x40U : 0x00U) | DPF_UNCONFIRMED);
	hdr[1] = (uint8_t)(0x40U | ((uint32_t)pad & 0x0FU));
	put24(&hdr[2], dst);
	put24(&hdr[5], src);
	hdr[8] = (uint8_t)(0x80U | ((uint32_t)blocks & 0x7FU));
	hdr[9] = 0x00U;
	dmrSmsHdrCrc(hdr, &hdr[10]);
	return blocks;
}

int dmrSmsTxBuild(uint8_t *pdu, int pduMax, uint8_t hdr[12], const char *text,
		uint32_t src, uint32_t dst, bool group, uint16_t ipId, uint8_t tmsSeq)
{
	return dmrSmsTxBuildEx(pdu, pduMax, hdr, text, src, dst, group, false, ipId, tmsSeq);
}
