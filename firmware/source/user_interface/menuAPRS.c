/*
 * FM APRS user interface: send beacon, compose/send messages, inbox/sent,
 * message view, live monitor/decoder view and settings (fixed position).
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
#include "functions/ticks.h"
#include "functions/sound.h"
#include "hardware/UC1701.h"
#include "user_interface/menuSystem.h"
#include "user_interface/uiLocalisation.h"
#include "user_interface/uiUtilities.h"

#define APRS_COLS       21
#define APRS_MAX_LINES  8

static const char * const pathNames[4] = { "DIRECT", "WIDE1-1", "W1-1,W2-1", "WIDE2-1" };

static void aprsMenuIncrement(int *idx, int count)
{
	*idx = (*idx + 1) % count;
}

static void aprsMenuDecrement(int *idx, int count)
{
	*idx = (*idx + count - 1) % count;
}

static int aprsWrapText(const char *text, char lines[][APRS_COLS + 1], int maxLines)
{
	int line = 0, col = 0;

	if ((text == NULL) || (text[0] == 0))
	{
		return 0;
	}
	for (int i = 0; (text[i] != 0) && (line < maxLines); i++)
	{
		char c = text[i];
		if ((c == '\n') || (c == '\r'))
		{
			lines[line][col] = 0;
			line++;
			col = 0;
			continue;
		}
		if (col >= APRS_COLS)
		{
			lines[line][col] = 0;
			line++;
			col = 0;
			if (line >= maxLines)
			{
				break;
			}
		}
		lines[line][col++] = c;
	}
	if ((line < maxLines) && ((col > 0) || (line == 0)))
	{
		lines[line][col] = 0;
		line++;
	}
	return line;
}

static const char *aprsTxResultText(aprsTxResult_t r)
{
	switch (r)
	{
		case APRS_TX_OK:          return currentLanguage->sms_sent;
		case APRS_TX_SENDING:     return currentLanguage->sms_sending;
		case APRS_TX_BUSY:        return currentLanguage->sms_busy;
		case APRS_TX_NOT_ANALOG:  return currentLanguage->aprs_not_analog;
		case APRS_TX_RX_ONLY:     return currentLanguage->rx_only;
		case APRS_TX_OUT_OF_BAND: return currentLanguage->out_of_band;
		case APRS_TX_NO_CALL:     return currentLanguage->aprs_no_call;
		case APRS_TX_NO_POS:      return currentLanguage->aprs_no_pos;
		case APRS_TX_BAD_DEST:    return currentLanguage->aprs_bad_dest;
		case APRS_TX_BAD_TEXT:    return currentLanguage->aprs_bad_text;
		default:                  return currentLanguage->aprs_failed;
	}
}

static bool aprsAsciiText(const char *text)
{
	for (const char *p = text; *p != 0; p++)
	{
		uint8_t c = (uint8_t)*p;
		if ((c < 0x20U) || (c > 0x7EU))
		{
			return false;
		}
	}
	return true;
}

/* --- text input helpers ----------------------------------------------------------------- */
static void aprsMoveLeft(char *str, int *pos, bool del)
{
	int len = (int)strlen(str);
	if (*pos > 0)
	{
		(*pos)--;
		if (del && (*pos < len))
		{
			memmove(&str[*pos], &str[*pos + 1], (size_t)(len - *pos));
		}
	}
}

static void aprsMoveRight(char *str, int *pos, int maxChars, bool insert)
{
	int len = (int)strlen(str);
	if (insert && (*pos <= len) && (len < maxChars))
	{
		memmove(&str[*pos + 1], &str[*pos], (size_t)(len - *pos + 1));
		str[*pos] = ' ';
		len++;
	}
	if (*pos < len)
	{
		(*pos)++;
	}
}

static bool aprsCharAllowed(char c, bool callsignOnly)
{
	if (callsignOnly)
	{
		return (((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9')));
	}
	return ((c >= 0x20) && (c < 0x7F));
}

static bool aprsTextInputEvent(uiEvent_t *ev, char *buf, int *pos, int maxChars, bool callsignOnly)
{
	if (ev->keys.event == KEY_MOD_PREVIEW)
	{
		char c = ev->keys.key;
		if ((*pos >= 0) && (*pos < maxChars) && aprsCharAllowed(c, callsignOnly))
		{
			int len = (int)strlen(buf);
			buf[*pos] = c;
			if (*pos >= len)
			{
				buf[*pos + 1] = 0;
			}
		}
		return true;
	}
	if (ev->keys.event == KEY_MOD_PRESS)
	{
		char c = ev->keys.key;
		if ((*pos >= 0) && (*pos < maxChars) && aprsCharAllowed(c, callsignOnly))
		{
			int len = (int)strlen(buf);
			buf[*pos] = c;
			if (*pos >= len)
			{
				buf[*pos + 1] = 0;
			}
			(*pos)++;
			return true;
		}
	}
	return false;
}

static void aprsTextNavigation(uiEvent_t *ev, char *buf, int *pos, int maxChars)
{
	if (KEYCHECK_LONGDOWN(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_LEFT))
	{
		*pos = 0;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_LEFT))
	{
		aprsMoveLeft(buf, pos, BUTTONCHECK_DOWN(ev, BUTTON_SK2));
	}
	else if (KEYCHECK_LONGDOWN(ev->keys, KEY_RIGHT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_RIGHT))
	{
		*pos = (int)strlen(buf);
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_RIGHT))
	{
		aprsMoveRight(buf, pos, maxChars, BUTTONCHECK_DOWN(ev, BUTTON_SK2));
	}
}

static void aprsDrawInput(const char *text, int pos, int yTop, int visibleLines, int *scroll, bool cursorOn)
{
	char lines[APRS_MAX_LINES][APRS_COLS + 1];
	int line = 0, col = 0;
	int total = aprsWrapText(text, lines, APRS_MAX_LINES);

	for (int i = 0; i < pos; i++)
	{
		if ((text[i] == '\n') || (text[i] == '\r'))
		{
			line++;
			col = 0;
		}
		else
		{
			if (col >= APRS_COLS)
			{
				line++;
				col = 0;
			}
			col++;
		}
	}
	if (line < *scroll)
	{
		*scroll = line;
	}
	if (line >= (*scroll + visibleLines))
	{
		*scroll = line - visibleLines + 1;
	}
	if (*scroll > (total - visibleLines))
	{
		*scroll = total - visibleLines;
	}
	if (*scroll < 0)
	{
		*scroll = 0;
	}
	for (int i = 0; i < visibleLines; i++)
	{
		int idx = *scroll + i;
		if (idx < total)
		{
			ucPrintAt(0, (uint8_t)(yTop + (i * 8)), lines[idx], FONT_SIZE_1);
		}
		if (cursorOn && (idx == line))
		{
			ucDrawFastHLine(col * 6, (int16_t)(yTop + (i * 8) + 7), 6, true);
		}
	}
}

/* --- generic text editor (callsign / comment) ------------------------------------------- */
enum { APRS_EDIT_CALL = 0, APRS_EDIT_COMMENT };
static char editBuf[APRS_COMMENT_MAX + 2];
static int editPos;
static int editScroll;
static uint8_t editMode;

static void aprsTextEditDraw(bool cursorOn)
{
	ucClearBuf();
	menuDisplayTitle((editMode == APRS_EDIT_CALL) ? currentLanguage->aprs_callsign : currentLanguage->aprs_comment);
	aprsDrawInput(editBuf, editPos, 24, 4, &editScroll, cursorOn);
	ucRender();
}

menuStatus_t menuAPRSTextEdit(uiEvent_t *ev, bool isFirstRun)
{
	static uint32_t lastBlink;
	static bool blinkOn = true;

	if (isFirstRun)
	{
		if (editMode == APRS_EDIT_CALL)
		{
			snprintf(editBuf, sizeof(editBuf), "%s", nonVolatileSettings.aprs.callsign);
		}
		else
		{
			snprintf(editBuf, sizeof(editBuf), "%s", nonVolatileSettings.aprs.comment);
		}
		editPos = (int)strlen(editBuf);
		editScroll = 0;
		keypadAlphaEnable = true;
		lastBlink = ev->time;
		blinkOn = true;
		aprsTextEditDraw(blinkOn);
		return MENU_STATUS_INPUT_TYPE;
	}
	uint32_t now = ev->time;
	int maxChars = (editMode == APRS_EDIT_CALL) ? (int)APRS_CALL_MAX : (int)APRS_COMMENT_MAX;

	if (ev->events & BUTTON_EVENT)
	{
		if (repeatVoicePromptOnSK1(ev))
		{
			return MENU_STATUS_SUCCESS;
		}
	}
	if (ev->events & KEY_EVENT)
	{
		if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
		{
			if ((editMode == APRS_EDIT_CALL) && (aprsCallsignValid(editBuf) == false))
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				return MENU_STATUS_ERROR;
			}
			if (editMode == APRS_EDIT_CALL)
			{
				snprintf(nonVolatileSettings.aprs.callsign, sizeof(nonVolatileSettings.aprs.callsign), "%s", editBuf);
			}
			else
			{
				snprintf(nonVolatileSettings.aprs.comment, sizeof(nonVolatileSettings.aprs.comment), "%s", editBuf);
			}
			settingsSaveSettings(false);
			keypadAlphaEnable = false;
			menuSystemPopPreviousMenu();
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
		{
			keypadAlphaEnable = false;
			menuSystemPopPreviousMenu();
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_LONGDOWN(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_LEFT) ||
				KEYCHECK_SHORTUP(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN(ev->keys, KEY_RIGHT) ||
				KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_RIGHT) || KEYCHECK_SHORTUP(ev->keys, KEY_RIGHT))
		{
			aprsTextNavigation(ev, editBuf, &editPos, maxChars);
			blinkOn = true;
			lastBlink = now;
			aprsTextEditDraw(blinkOn);
			return MENU_STATUS_SUCCESS;
		}
		else if (aprsTextInputEvent(ev, editBuf, &editPos, maxChars, (editMode == APRS_EDIT_CALL)))
		{
			blinkOn = true;
			lastBlink = now;
			aprsTextEditDraw(blinkOn);
			return MENU_STATUS_SUCCESS;
		}
	}
	else if ((now - lastBlink) >= 500U)
	{
		lastBlink = now;
		blinkOn = !blinkOn;
		aprsTextEditDraw(blinkOn);
	}
	return MENU_STATUS_SUCCESS;
}

/* --- coordinate editor ---------------------------------------------------------------- */
static char coordDigits[10];
static int  coordLen;
static bool coordNeg;
static bool coordLon;

static void coordBuildString(char *out, size_t size)
{
	int maxDigits = coordLon ? 7 : 6;
	int degDigits = coordLon ? 3 : 2;
	char digits[10];
	int n = 0;

	for (int i = 0; i < coordLen && i < maxDigits; i++)
	{
		digits[n++] = coordDigits[i];
	}
	while (n < maxDigits)
	{
		digits[n++] = '0';
	}
	digits[n] = 0;
	int dot = degDigits + 2;
	snprintf(out, size, "%.*s.%.*s%c", dot, digits, 2, &digits[dot],
			coordLon ? (coordNeg ? 'W' : 'E') : (coordNeg ? 'S' : 'N'));
}

static void coordDraw(bool cursorOn)
{
	char coord[16];
	ucClearBuf();
	menuDisplayTitle(coordLon ? currentLanguage->aprs_longitude : currentLanguage->aprs_latitude);
	coordBuildString(coord, sizeof(coord));
	ucPrintCentered(24, coord, FONT_SIZE_3);
	if (cursorOn)
	{
		ucPrintCentered(40, "_", FONT_SIZE_3);
	}
	ucRender();
}

menuStatus_t menuAPRSCoordEdit(uiEvent_t *ev, bool isFirstRun)
{
	static uint32_t lastBlink;
	static bool blinkOn = true;

	if (isFirstRun)
	{
		char coord[16];
		aprsFormatCoord(coordLon ? nonVolatileSettings.aprs.lonE6 : nonVolatileSettings.aprs.latE6, coordLon, coord, sizeof(coord));
		coordNeg = ((coord[strlen(coord) - 1] == 'W') || (coord[strlen(coord) - 1] == 'S'));
		coordLen = 0;
		memset(coordDigits, 0, sizeof(coordDigits));
		int32_t currentCoord = coordLon ? nonVolatileSettings.aprs.lonE6 : nonVolatileSettings.aprs.latE6;
		if (((nonVolatileSettings.aprs.flags & APRS_FLAG_POS_VALID) != 0U) && (currentCoord != 0))
		{
			for (size_t i = 0; coord[i] != 0; i++)
			{
				if ((coord[i] >= '0') && (coord[i] <= '9') && (coordLen < (int)sizeof(coordDigits) - 1))
				{
					coordDigits[coordLen++] = coord[i];
				}
			}
		}
		coordDigits[coordLen] = 0;
		lastBlink = ev->time;
		blinkOn = true;
		coordDraw(blinkOn);
		return MENU_STATUS_INPUT_TYPE;
	}
	uint32_t now = ev->time;
	int maxDigits = coordLon ? 7 : 6;

	if (ev->events & BUTTON_EVENT)
	{
		if (repeatVoicePromptOnSK1(ev))
		{
			return MENU_STATUS_SUCCESS;
		}
	}
	if (ev->events & KEY_EVENT)
	{
		if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
		{
			char coord[16];
			int32_t e6 = 0;
			if (coordLen == 0)
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				return MENU_STATUS_ERROR;
			}
			coordBuildString(coord, sizeof(coord));
			if (aprsParseCoord(coord, &e6) == false)
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				return MENU_STATUS_ERROR;
			}
			if (coordLon)
			{
				nonVolatileSettings.aprs.lonE6 = e6;
			}
			else
			{
				nonVolatileSettings.aprs.latE6 = e6;
			}
			nonVolatileSettings.aprs.flags |= APRS_FLAG_POS_VALID;
			settingsSaveSettings(false);
			menuSystemPopPreviousMenu();
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
		{
			menuSystemPopPreviousMenu();
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_SHORTUP(ev->keys, KEY_HASH))
		{
			coordNeg = !coordNeg;
			coordDraw(true);
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_LONGDOWN(ev->keys, KEY_LEFT))
		{
			coordLen = 0;
			coordDigits[0] = 0;
			coordDraw(true);
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_SHORTUP(ev->keys, KEY_LEFT))
		{
			if (coordLen > 0)
			{
				coordLen--;
				coordDigits[coordLen] = 0;
			}
			coordDraw(true);
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_SHORTUP_NUMBER(ev->keys) && (coordLen < maxDigits))
		{
			coordDigits[coordLen++] = ev->keys.key;
			coordDigits[coordLen] = 0;
			coordDraw(true);
			return MENU_STATUS_SUCCESS;
		}
	}
	else if ((now - lastBlink) >= 500U)
	{
		lastBlink = now;
		blinkOn = !blinkOn;
		coordDraw(blinkOn);
	}
	return MENU_STATUS_SUCCESS;
}

/* --- settings ------------------------------------------------------------------------- */
enum
{
	APRS_SET_CALL = 0,
	APRS_SET_SSID,
	APRS_SET_LAT,
	APRS_SET_LON,
	APRS_SET_COMMENT,
	APRS_SET_PATH,
	APRS_SET_AUTO_BEACON,
	APRS_SET_INTERVAL,
	APRS_SET_BAUD,
	APRS_SET_BG_RX,
	APRS_SET_AUTO_ACK,
	NUM_APRS_SET_ITEMS
};

static void aprsSettingsDraw(void)
{
	char buf[24];

	ucClearBuf();
	menuDisplayTitle(currentLanguage->aprs_settings);
	for (int i = -1; i <= 1; i++)
	{
		int mNum = menuGetMenuOffset(NUM_APRS_SET_ITEMS, i);
		if (mNum >= NUM_APRS_SET_ITEMS)
		{
			continue;
		}
		buf[0] = 0;
		switch (mNum)
		{
			case APRS_SET_CALL:
				snprintf(buf, sizeof(buf), "%s:%s", currentLanguage->aprs_callsign,
						(nonVolatileSettings.aprs.callsign[0] != 0) ? nonVolatileSettings.aprs.callsign : "--");
				break;
			case APRS_SET_SSID:
				snprintf(buf, sizeof(buf), "%s:%u", currentLanguage->aprs_ssid, nonVolatileSettings.aprs.ssid);
				break;
			case APRS_SET_LAT:
			{
				char c[12];
				aprsFormatCoord(nonVolatileSettings.aprs.latE6, false, c, sizeof(c));
				snprintf(buf, sizeof(buf), "%s:%s", currentLanguage->aprs_latitude, c);
				break;
			}
			case APRS_SET_LON:
			{
				char c[12];
				aprsFormatCoord(nonVolatileSettings.aprs.lonE6, true, c, sizeof(c));
				snprintf(buf, sizeof(buf), "%s:%s", currentLanguage->aprs_longitude, c);
				break;
			}
			case APRS_SET_COMMENT:
				snprintf(buf, sizeof(buf), "%s:%.10s", currentLanguage->aprs_comment, nonVolatileSettings.aprs.comment);
				break;
			case APRS_SET_PATH:
				snprintf(buf, sizeof(buf), "%s:%s", currentLanguage->aprs_path,
						pathNames[nonVolatileSettings.aprs.pathMode & 3U]);
				break;
			case APRS_SET_AUTO_BEACON:
				snprintf(buf, sizeof(buf), "%s:%s", currentLanguage->aprs_auto_beacon,
						((nonVolatileSettings.aprs.flags & APRS_FLAG_AUTO_BEACON) != 0U) ? currentLanguage->on : currentLanguage->off);
				break;
			case APRS_SET_INTERVAL:
				snprintf(buf, sizeof(buf), "%s:%umin", currentLanguage->aprs_interval, nonVolatileSettings.aprs.beaconIntervalMin);
				break;
			case APRS_SET_BAUD:
				snprintf(buf, sizeof(buf), "%s:%s", currentLanguage->aprs_baud,
						((nonVolatileSettings.aprs.flags & APRS_FLAG_BAUD300) != 0U) ? "300" : "1200");
				break;
			case APRS_SET_BG_RX:
				snprintf(buf, sizeof(buf), "%s:%s", currentLanguage->aprs_bg_rx,
						((nonVolatileSettings.aprs.flags & APRS_FLAG_BG_RX) != 0U) ? currentLanguage->on : currentLanguage->off);
				break;
			case APRS_SET_AUTO_ACK:
				snprintf(buf, sizeof(buf), "%s:%s", currentLanguage->aprs_auto_ack,
						((nonVolatileSettings.aprs.flags & APRS_FLAG_AUTO_ACK) != 0U) ? currentLanguage->on : currentLanguage->off);
				break;
			default:
				break;
		}
		menuDisplayEntry(i, mNum, buf);
	}
	ucRender();
}

static void aprsSettingsChange(int dir, bool bigStep)
{
	aprsSettings_t *a = &nonVolatileSettings.aprs;
	bool changed = true;

	switch (menuDataGlobal.currentItemIndex)
	{
		case APRS_SET_SSID:
			if (dir > 0) a->ssid = (uint8_t)((a->ssid + 1U) & 15U);
			else a->ssid = (uint8_t)((a->ssid + 15U) & 15U);
			break;
		case APRS_SET_PATH:
			if (dir > 0) a->pathMode = (uint8_t)((a->pathMode + 1U) & 3U);
			else a->pathMode = (uint8_t)((a->pathMode + 3U) & 3U);
			break;
		case APRS_SET_AUTO_BEACON:
			a->flags ^= APRS_FLAG_AUTO_BEACON;
			break;
		case APRS_SET_INTERVAL:
		{
			int step = bigStep ? 5 : 1;
			int v = (int)a->beaconIntervalMin + (dir * step);
			if (v < 1) v = 1;
			if (v > 60) v = 60;
			a->beaconIntervalMin = (uint16_t)v;
			break;
		}
		case APRS_SET_BAUD:
			a->flags ^= APRS_FLAG_BAUD300;
			break;
		case APRS_SET_BG_RX:
			a->flags ^= APRS_FLAG_BG_RX;
			break;
		case APRS_SET_AUTO_ACK:
			a->flags ^= APRS_FLAG_AUTO_ACK;
			break;
		default:
			changed = false;
			break;
	}
	if (changed)
	{
		settingsSaveSettings(false);
		aprsSettingsDraw();
	}
}

menuStatus_t menuAPRSSettings(uiEvent_t *ev, bool isFirstRun)
{
	if (isFirstRun)
	{
		menuDataGlobal.endIndex = NUM_APRS_SET_ITEMS;
		if (menuDataGlobal.currentItemIndex >= NUM_APRS_SET_ITEMS)
		{
			menuDataGlobal.currentItemIndex = 0;
		}
		aprsSettingsDraw();
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
	}
	if (ev->events & BUTTON_EVENT)
	{
		if (repeatVoicePromptOnSK1(ev))
		{
			return MENU_STATUS_SUCCESS;
		}
	}
	if ((ev->events & KEY_EVENT) == 0)
	{
		return MENU_STATUS_SUCCESS;
	}
	if (KEYCHECK_PRESS(ev->keys, KEY_DOWN))
	{
		aprsMenuIncrement(&menuDataGlobal.currentItemIndex, NUM_APRS_SET_ITEMS);
		aprsSettingsDraw();
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_UP))
	{
		aprsMenuDecrement(&menuDataGlobal.currentItemIndex, NUM_APRS_SET_ITEMS);
		aprsSettingsDraw();
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
	{
		if (menuDataGlobal.currentItemIndex == APRS_SET_CALL)
		{
			editMode = APRS_EDIT_CALL;
			menuSystemPushNewMenu(MENU_APRS_TEXTEDIT);
		}
		else if (menuDataGlobal.currentItemIndex == APRS_SET_COMMENT)
		{
			editMode = APRS_EDIT_COMMENT;
			menuSystemPushNewMenu(MENU_APRS_TEXTEDIT);
		}
		else if (menuDataGlobal.currentItemIndex == APRS_SET_LAT)
		{
			coordLon = false;
			menuSystemPushNewMenu(MENU_APRS_COORDEDIT);
		}
		else if (menuDataGlobal.currentItemIndex == APRS_SET_LON)
		{
			coordLon = true;
			menuSystemPushNewMenu(MENU_APRS_COORDEDIT);
		}
		else
		{
			aprsSettingsChange(1, false);
		}
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
	{
		settingsSaveSettings(false);
		menuSystemPopPreviousMenu();
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_RIGHT))
	{
		aprsSettingsChange(1, BUTTONCHECK_DOWN(ev, BUTTON_SK2));
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_LEFT))
	{
		aprsSettingsChange(-1, BUTTONCHECK_DOWN(ev, BUTTON_SK2));
	}
	return MENU_STATUS_SUCCESS;
}

/* --- send beacon ---------------------------------------------------------------------- */
static bool beaconSending;
static uint32_t beaconStatusUntil;
static aprsTxResult_t beaconResult;
static bool beaconShownResult;

static void aprsBeaconDraw(void)
{
	char c1[12], c2[12], line[24];
	ucClearBuf();
	menuDisplayTitle(currentLanguage->aprs_beacon);
	if (beaconSending)
	{
		ucPrintCentered(32, currentLanguage->sms_sending, FONT_SIZE_3);
	}
	else if (beaconShownResult)
	{
		ucPrintCentered(32, aprsTxResultText(beaconResult), FONT_SIZE_3);
	}
	else
	{
		aprsFormatCoord(nonVolatileSettings.aprs.latE6, false, c1, sizeof(c1));
		aprsFormatCoord(nonVolatileSettings.aprs.lonE6, true, c2, sizeof(c2));
		snprintf(line, sizeof(line), "%s%s", c1, c2);
		ucPrintAt(0, 20, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "%.20s", nonVolatileSettings.aprs.comment);
		ucPrintAt(0, 32, line, FONT_SIZE_1);
		if ((nonVolatileSettings.aprs.flags & APRS_FLAG_POS_VALID) == 0U)
		{
			ucPrintCentered(44, currentLanguage->aprs_no_pos, FONT_SIZE_1);
		}
		else if (aprsCallsignValid(nonVolatileSettings.aprs.callsign) == false)
		{
			ucPrintCentered(44, currentLanguage->aprs_no_call, FONT_SIZE_1);
		}
	}
	ucRender();
}

menuStatus_t menuAPRSBeacon(uiEvent_t *ev, bool isFirstRun)
{
	uint32_t now = ev->time;
	if (isFirstRun)
	{
		beaconSending = false;
		beaconShownResult = false;
		beaconStatusUntil = 0;
		aprsBeaconDraw();
		return MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS;
	}
	if (beaconSending)
	{
		if (aprsIsTransmitting() == false)
		{
			beaconSending = false;
			beaconShownResult = true;
			beaconResult = aprsTxResult();
			beaconStatusUntil = now + 2000U;
			aprsBeaconDraw();
		}
		return MENU_STATUS_SUCCESS;
	}
	if (beaconShownResult && (now >= beaconStatusUntil))
	{
		beaconShownResult = false;
		aprsBeaconDraw();
	}
	if (ev->events & BUTTON_EVENT)
	{
		if (repeatVoicePromptOnSK1(ev))
		{
			return MENU_STATUS_SUCCESS;
		}
	}
	if ((ev->events & KEY_EVENT) == 0)
	{
		return MENU_STATUS_SUCCESS;
	}
	if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
	{
		aprsTxResult_t r = aprsSendBeacon();
		if (r == APRS_TX_OK)
		{
			beaconSending = true;
			beaconShownResult = false;
		}
		else
		{
			beaconSending = false;
			beaconShownResult = true;
			beaconResult = r;
			beaconStatusUntil = now + 2000U;
			soundSetMelody(MELODY_ERROR_BEEP);
		}
		aprsBeaconDraw();
		return MENU_STATUS_SUCCESS;
	}
	if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
	{
		menuSystemPopPreviousMenu();
		return MENU_STATUS_SUCCESS;
	}
	return MENU_STATUS_SUCCESS;
}

/* --- compose / send message ----------------------------------------------------------- */
static char composeCall[APRS_CALL_MAX + 2];
static int  composeCallPos;
static uint8_t composeSsid;
static char composeText[APRS_TEXT_MAX + 2];
static int  composePos;
static int  composeScroll;
static uint8_t composeStage;
static bool composePrefillValid;
static char composePrefillPeer[10];
static bool composeSending;
static bool composeShownSending;
static char composeStatus[24];
static uint32_t composeStatusUntil;

static void aprsComposePrefill(const char *peer)
{
	char call[7];
	uint8_t ssid;
	if (aprsParseCall(peer, call, &ssid))
	{
		aprsFormatCall(call, ssid, composePrefillPeer, sizeof(composePrefillPeer));
		composePrefillValid = true;
	}
}

static void composeBuildPeer(char *out, size_t size)
{
	aprsFormatCall(composeCall, composeSsid, out, size);
}

static void aprsComposeDraw(uint32_t now, bool cursorOn)
{
	char line[32];
	ucClearBuf();
	menuDisplayTitle(currentLanguage->aprs_send_msg);
	if (composeSending || (composeStatus[0] != 0))
	{
		const char *s = composeSending ? currentLanguage->sms_sending : composeStatus;
		ucPrintCentered(32, s, FONT_SIZE_3);
	}
	else if (composeStage == 0)
	{
		snprintf(line, sizeof(line), "To:%.6s", composeCall);
		ucPrintAt(0, 16, line, FONT_SIZE_1);
		aprsDrawInput(composeCall, composeCallPos, 24, 3, &composeScroll, cursorOn);
	}
	else if (composeStage == 1)
	{
		char peer[16];
		composeBuildPeer(peer, sizeof(peer));
		snprintf(line, sizeof(line), "To:%.16s", peer);
		ucPrintAt(0, 16, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "%s:%u", currentLanguage->aprs_ssid, composeSsid);
		ucPrintCentered(36, line, FONT_SIZE_3);
	}
	else
	{
		char peer[12];
		composeBuildPeer(peer, sizeof(peer));
		snprintf(line, sizeof(line), "To:%.16s", peer);
		ucPrintAt(0, 16, line, FONT_SIZE_1);
		aprsDrawInput(composeText, composePos, 24, 4, &composeScroll, cursorOn);
	}
	(void)now;
	ucRender();
}

menuStatus_t menuAPRSCompose(uiEvent_t *ev, bool isFirstRun)
{
	static uint32_t lastBlink;
	static bool blinkOn = true;

	if (isFirstRun)
	{
		composeCall[0] = 0;
		composeCallPos = 0;
		composeSsid = 0;
		composeText[0] = 0;
		composePos = 0;
		composeScroll = 0;
		composeStage = 0;
		composeSending = false;
		composeShownSending = false;
		composeStatus[0] = 0;
		composeStatusUntil = 0;
		if (composePrefillValid)
		{
			char call[7];
			uint8_t ssid;
			if (aprsParseCall(composePrefillPeer, call, &ssid))
			{
				snprintf(composeCall, sizeof(composeCall), "%s", call);
				composeCallPos = (int)strlen(composeCall);
				composeSsid = ssid;
				composeStage = 2;
			}
			composePrefillValid = false;
		}
		keypadAlphaEnable = true;
		lastBlink = ev->time;
		blinkOn = true;
		aprsComposeDraw(ev->time, blinkOn);
		return MENU_STATUS_INPUT_TYPE;
	}
	uint32_t now = ev->time;
	if (composeSending)
	{
		if (aprsIsTransmitting())
		{
			if (!composeShownSending)
			{
				composeShownSending = true;
				aprsComposeDraw(now, false);
			}
			return MENU_STATUS_SUCCESS;
		}
		if (composeShownSending)
		{
			composeShownSending = false;
			composeSending = false;
			snprintf(composeStatus, sizeof(composeStatus), "%s", aprsTxResultText(aprsTxResult()));
			composeStatusUntil = now + 2000U;
			aprsComposeDraw(now, false);
			return MENU_STATUS_SUCCESS;
		}
	}
	if (composeStatus[0] != 0)
	{
		if (now >= composeStatusUntil)
		{
			composeStatus[0] = 0;
			keypadAlphaEnable = true;
			lastBlink = now;
			blinkOn = true;
			aprsComposeDraw(now, blinkOn);
		}
		else if ((ev->events & KEY_EVENT) && (KEYCHECK_SHORTUP(ev->keys, KEY_RED) || KEYCHECK_SHORTUP(ev->keys, KEY_GREEN)))
		{
			composeStatus[0] = 0;
			keypadAlphaEnable = true;
			lastBlink = now;
			blinkOn = true;
			aprsComposeDraw(now, blinkOn);
		}
		return MENU_STATUS_SUCCESS;
	}
	if (ev->events & BUTTON_EVENT)
	{
		if (repeatVoicePromptOnSK1(ev))
		{
			return MENU_STATUS_SUCCESS;
		}
	}
	if (ev->events & KEY_EVENT)
	{
		if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
		{
			if (composeStage == 1)
			{
				composeStage = 0;
				lastBlink = now;
				blinkOn = true;
				aprsComposeDraw(now, blinkOn);
			}
			else if (composeStage == 2)
			{
				composeStage = 1;
				aprsComposeDraw(now, false);
			}
			else
			{
				keypadAlphaEnable = false;
				menuSystemPopPreviousMenu();
			}
			return MENU_STATUS_SUCCESS;
		}
		if (composeStage == 0)
		{
			if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
			{
				if (aprsCallsignValid(composeCall) == false)
				{
					soundSetMelody(MELODY_ERROR_BEEP);
					return MENU_STATUS_ERROR;
				}
				composeStage = 1;
				aprsComposeDraw(now, false);
			}
			else if (KEYCHECK_LONGDOWN(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_LEFT) ||
					KEYCHECK_SHORTUP(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN(ev->keys, KEY_RIGHT) ||
					KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_RIGHT) || KEYCHECK_SHORTUP(ev->keys, KEY_RIGHT))
			{
				aprsTextNavigation(ev, composeCall, &composeCallPos, APRS_CALL_MAX);
				blinkOn = true;
				lastBlink = now;
				aprsComposeDraw(now, blinkOn);
			}
			else if (aprsTextInputEvent(ev, composeCall, &composeCallPos, APRS_CALL_MAX, true))
			{
				blinkOn = true;
				lastBlink = now;
				aprsComposeDraw(now, blinkOn);
			}
			return MENU_STATUS_SUCCESS;
		}
		if (composeStage == 1)
		{
			if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
			{
				composeStage = 2;
				keypadAlphaEnable = true;
				lastBlink = now;
				blinkOn = true;
				aprsComposeDraw(now, blinkOn);
			}
			else if (KEYCHECK_PRESS(ev->keys, KEY_UP) || KEYCHECK_PRESS(ev->keys, KEY_RIGHT))
			{
				composeSsid = (uint8_t)((composeSsid + 1U) & 15U);
				aprsComposeDraw(now, false);
			}
			else if (KEYCHECK_PRESS(ev->keys, KEY_DOWN) || KEYCHECK_PRESS(ev->keys, KEY_LEFT))
			{
				composeSsid = (uint8_t)((composeSsid + 15U) & 15U);
				aprsComposeDraw(now, false);
			}
			return MENU_STATUS_SUCCESS;
		}
		// Stage 2: message text.
		if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
		{
			char peer[12];
			composeBuildPeer(peer, sizeof(peer));
			if ((composeText[0] == 0) || (strlen(composeText) > APRS_TEXT_MAX) || !aprsAsciiText(composeText))
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				snprintf(composeStatus, sizeof(composeStatus), "%s", currentLanguage->aprs_bad_text);
				composeStatusUntil = now + 1500U;
				aprsComposeDraw(now, false);
				return MENU_STATUS_ERROR;
			}
			aprsTxResult_t r = aprsSendMessage(peer, composeText);
			if (r != APRS_TX_OK)
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				snprintf(composeStatus, sizeof(composeStatus), "%s", aprsTxResultText(r));
				composeStatusUntil = now + 1800U;
				keypadAlphaEnable = false;
				aprsComposeDraw(now, false);
				return MENU_STATUS_ERROR;
			}
			composeSending = true;
			composeShownSending = true;
			composeStatus[0] = 0;
			keypadAlphaEnable = false;
			aprsComposeDraw(now, false);
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_LONGDOWN(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_LEFT) ||
				KEYCHECK_SHORTUP(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN(ev->keys, KEY_RIGHT) ||
				KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_RIGHT) || KEYCHECK_SHORTUP(ev->keys, KEY_RIGHT))
		{
			aprsTextNavigation(ev, composeText, &composePos, APRS_TEXT_MAX);
			blinkOn = true;
			lastBlink = now;
			aprsComposeDraw(now, blinkOn);
			return MENU_STATUS_SUCCESS;
		}
		else if (aprsTextInputEvent(ev, composeText, &composePos, APRS_TEXT_MAX, false))
		{
			blinkOn = true;
			lastBlink = now;
			aprsComposeDraw(now, blinkOn);
			return MENU_STATUS_SUCCESS;
		}
	}
	else if ((now - lastBlink) >= 500U)
	{
		lastBlink = now;
		blinkOn = !blinkOn;
		aprsComposeDraw(now, blinkOn);
	}
	return MENU_STATUS_SUCCESS;
}

/* --- inbox / sent lists ---------------------------------------------------------------- */
static aprsMessage_t viewMsg;
static bool viewOutgoing;
static int  viewScroll;
static int  viewTotalLines;
static char viewStatus[24];

static const char *messageStatusText(const aprsMessage_t *msg, bool outgoing)
{
	if (outgoing && ((msg->flags & APRS_MSG_FLAG_UNSENT) != 0U) &&
			((msg->flags & APRS_MSG_FLAG_ACKED) == 0U) && ((msg->flags & APRS_MSG_FLAG_REJECTED) == 0U))
	{
		return currentLanguage->sms_sending;
	}
	if ((msg->flags & APRS_MSG_FLAG_ACKED) != 0U)
	{
		return currentLanguage->aprs_ack;
	}
	if ((msg->flags & APRS_MSG_FLAG_REJECTED) != 0U)
	{
		return currentLanguage->aprs_rejected;
	}
	return outgoing ? currentLanguage->sent : currentLanguage->inbox;
}

static void aprsFolderDraw(bool outgoing, int unread)
{
	char buf[24];
	aprsMessage_t msg;
	int count = aprsMsgGetCount(outgoing);

	ucClearBuf();
	if (!outgoing && (unread > 0))
	{
		snprintf(buf, sizeof(buf), "%s(%d)", currentLanguage->inbox, unread);
		menuDisplayTitle(buf);
	}
	else
	{
		menuDisplayTitle(outgoing ? currentLanguage->sent : currentLanguage->inbox);
	}
	if (count == 0)
	{
		ucPrintCentered(32, currentLanguage->empty_list, FONT_SIZE_3);
		ucRender();
		return;
	}
	for (int i = -1; i <= 1; i++)
	{
		int idx = menuGetMenuOffset(count, i);
		if (idx >= count)
		{
			continue;
		}
		if (aprsMsgGet(outgoing, idx, &msg))
		{
			if (!outgoing && ((msg.flags & APRS_MSG_FLAG_UNREAD) != 0U))
			{
				snprintf(buf, sizeof(buf), "*%.15s", msg.peer);
			}
			else
			{
				snprintf(buf, sizeof(buf), "%.16s", msg.peer);
			}
			menuDisplayEntry(i, idx, buf);
		}
	}
	ucRender();
}

menuStatus_t menuAPRSFolder(uiEvent_t *ev, bool isFirstRun)
{
	static uint32_t lastSerial;
	bool outgoing = (menuSystemGetCurrentMenuNumber() == MENU_APRS_SENT);

	if (isFirstRun)
	{
		int count = aprsMsgGetCount(outgoing);
		lastSerial = aprsMsgSerial();
		menuDataGlobal.endIndex = count;
		if (menuDataGlobal.currentItemIndex >= count)
		{
			menuDataGlobal.currentItemIndex = 0;
		}
		aprsFolderDraw(outgoing, aprsMsgUnreadCount());
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
	}
	if (ev->events & BUTTON_EVENT)
	{
		if (repeatVoicePromptOnSK1(ev))
		{
			return MENU_STATUS_SUCCESS;
		}
	}
	if ((ev->events & KEY_EVENT) == 0)
	{
		if (lastSerial != aprsMsgSerial())
		{
			int count = aprsMsgGetCount(outgoing);
			lastSerial = aprsMsgSerial();
			menuDataGlobal.endIndex = count;
			if (menuDataGlobal.currentItemIndex >= count)
			{
				menuDataGlobal.currentItemIndex = (count > 0) ? (count - 1) : 0;
			}
			aprsFolderDraw(outgoing, aprsMsgUnreadCount());
		}
		return MENU_STATUS_SUCCESS;
	}
	int count = aprsMsgGetCount(outgoing);
	lastSerial = aprsMsgSerial();
	menuDataGlobal.endIndex = count;
	if ((KEYCHECK_PRESS(ev->keys, KEY_DOWN) || KEYCHECK_PRESS(ev->keys, KEY_UP)) && (count > 0))
	{
		if (KEYCHECK_PRESS(ev->keys, KEY_DOWN))
		{
			aprsMenuIncrement(&menuDataGlobal.currentItemIndex, count);
		}
		else
		{
			aprsMenuDecrement(&menuDataGlobal.currentItemIndex, count);
		}
		aprsFolderDraw(outgoing, aprsMsgUnreadCount());
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
	{
		if ((count > 0) && aprsMsgGet(outgoing, menuDataGlobal.currentItemIndex, &viewMsg))
		{
			viewOutgoing = outgoing;
			viewScroll = 0;
			viewStatus[0] = 0;
			if (!outgoing)
			{
				aprsMsgMarkRead(viewMsg.seq);
			}
			menuSystemPushNewMenu(MENU_APRS_MESSAGE);
		}
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_HASH))
	{
		if ((count > 0) && aprsMsgDeleteIndex(outgoing, menuDataGlobal.currentItemIndex))
		{
			soundSetMelody(MELODY_ACK_BEEP);
			count = aprsMsgGetCount(outgoing);
			menuDataGlobal.endIndex = count;
			if (menuDataGlobal.currentItemIndex >= count)
			{
				menuDataGlobal.currentItemIndex = (count > 0) ? (count - 1) : 0;
			}
			aprsFolderDraw(outgoing, aprsMsgUnreadCount());
		}
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
	{
		menuSystemPopPreviousMenu();
		return MENU_STATUS_SUCCESS;
	}
	return MENU_STATUS_SUCCESS;
}

/* --- message view --------------------------------------------------------------------- */
static void aprsMessageDraw(void)
{
	char lines[APRS_MAX_LINES][APRS_COLS + 1];
	int drawn = aprsWrapText(viewMsg.text, lines, APRS_MAX_LINES);
	char line[32];

	ucClearBuf();
	menuDisplayTitle(viewMsg.peer);
	if (viewOutgoing)
	{
		snprintf(line, sizeof(line), "%s", messageStatusText(&viewMsg, true));
		if (viewMsg.msgId[0] != 0)
		{
			size_t l = strlen(line);
			snprintf(&line[l], sizeof(line) - l, " ID:%s", viewMsg.msgId);
		}
	}
	else
	{
		if (viewMsg.msgId[0] != 0)
		{
			snprintf(line, sizeof(line), "ID:%s", viewMsg.msgId);
		}
		else
		{
			snprintf(line, sizeof(line), "%s", currentLanguage->inbox);
		}
	}
	ucPrintAt(0, 15, line, FONT_SIZE_1);
	for (int i = 0; i < 5; i++)
	{
		int idx = viewScroll + i;
		if (idx < drawn)
		{
			ucPrintAt(0, (uint8_t)(24 + (i * 8)), lines[idx], FONT_SIZE_1);
		}
	}
	if (viewStatus[0] != 0)
	{
		ucPrintAt(0, 56, viewStatus, FONT_SIZE_1);
	}
	ucRender();
}

menuStatus_t menuAPRSMessage(uiEvent_t *ev, bool isFirstRun)
{
	if (isFirstRun)
	{
		char lines[APRS_MAX_LINES][APRS_COLS + 1];
		viewTotalLines = aprsWrapText(viewMsg.text, lines, APRS_MAX_LINES);
		viewScroll = 0;
		viewStatus[0] = 0;
		aprsMessageDraw();
		return MENU_STATUS_SUCCESS;
	}
	if (ev->events & BUTTON_EVENT)
	{
		if (repeatVoicePromptOnSK1(ev))
		{
			return MENU_STATUS_SUCCESS;
		}
	}
	if ((ev->events & KEY_EVENT) == 0)
	{
		return MENU_STATUS_SUCCESS;
	}
	if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
	{
		menuSystemPopPreviousMenu();
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_HASH))
	{
		aprsMsgDeleteSeq(viewMsg.seq);
		soundSetMelody(MELODY_ACK_BEEP);
		menuSystemPopPreviousMenu();
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
	{
		aprsComposePrefill(viewMsg.peer);
		menuSystemPushNewMenu(MENU_APRS_COMPOSE);
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_DOWN))
	{
		if ((viewScroll + 5) < viewTotalLines)
		{
			viewScroll++;
			aprsMessageDraw();
		}
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_UP))
	{
		if (viewScroll > 0)
		{
			viewScroll--;
			aprsMessageDraw();
		}
	}
	return MENU_STATUS_SUCCESS;
}

/* --- live monitor --------------------------------------------------------------------- */
static uint32_t monitorSerialSeen;
static uint32_t monitorIndexSeen;
static bool monitorActiveSeen;
static uint32_t monitorDiagSeen;
static uint8_t monitorDiagPage;

static void aprsMonitorDrawDebugPage(const aprsRxDiag_t *d)
{
	char line[32];

	if (monitorDiagPage == 1U)
	{
		snprintf(line, sizeof(line), "rcsr %08lX", (unsigned long)d->saiRcsr);
		ucPrintAt(0, 16, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "rcr3 %08lX", (unsigned long)d->saiRcr3);
		ucPrintAt(0, 24, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "rfr  %08lX", (unsigned long)d->saiRfr);
		ucPrintAt(0, 32, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "erq  %08lX", (unsigned long)d->dmaErq);
		ucPrintAt(0, 40, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "csr  %08lX", (unsigned long)d->dmaCsr);
		ucPrintAt(0, 48, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "cit  %08lX", (unsigned long)d->dmaCiter);
		ucPrintAt(0, 56, line, FONT_SIZE_1);
	}
	else if (monitorDiagPage == 3U)
	{
		snprintf(line, sizeof(line), "mux %02lX hrs %08lX",
				(unsigned long)(d->dmaMuxCfg & 0xFFU), (unsigned long)d->dmaHrs);
		ucPrintAt(0, 16, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "cr  %08lX", (unsigned long)d->dmaCr);
		ucPrintAt(0, 24, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "err %08lX", (unsigned long)d->dmaErr);
		ucPrintAt(0, 32, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "es  %08lX", (unsigned long)d->dmaEs);
		ucPrintAt(0, 40, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "att %04lX nb %08lX",
				(unsigned long)(d->dmaAttr & 0xFFFFU), (unsigned long)d->dmaNbytes);
		ucPrintAt(0, 48, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "s6 %04lX s7 %04lX",
				(unsigned long)(d->simScgc & 0xFFFFU), (unsigned long)((d->simScgc >> 16) & 0xFFFFU));
		ucPrintAt(0, 56, line, FONT_SIZE_1);
	}
	else
	{
		uint32_t v = d->hrcI2s;
		snprintf(line, sizeof(line), "22 %02lX 2F %02lX",
				(unsigned long)(v & 0xFFU), (unsigned long)((v >> 8) & 0xFFU));
		ucPrintAt(0, 16, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "32 %02lX 33 %02lX",
				(unsigned long)((v >> 16) & 0xFFU), (unsigned long)((v >> 24) & 0xFFU));
		ucPrintAt(0, 24, line, FONT_SIZE_1);
		v = d->hrcAudio;
		snprintf(line, sizeof(line), "36 %02lX 10 %02lX",
				(unsigned long)(v & 0xFFU), (unsigned long)((v >> 24) & 0xFFU));
		ucPrintAt(0, 32, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "E0 %02lX E2 %02lX",
				(unsigned long)((v >> 8) & 0xFFU), (unsigned long)((v >> 16) & 0xFFU));
		ucPrintAt(0, 40, line, FONT_SIZE_1);
		v = d->hrcMisc;
		snprintf(line, sizeof(line), "26 %02lX 34 %02lX",
				(unsigned long)(v & 0xFFU), (unsigned long)((v >> 8) & 0xFFU));
		ucPrintAt(0, 48, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "E4 %02lX 06 %02lX",
				(unsigned long)((v >> 16) & 0xFFU), (unsigned long)((v >> 24) & 0xFFU));
		ucPrintAt(0, 56, line, FONT_SIZE_1);
	}
}

static void aprsMonitorDraw(void)
{
	char lines[APRS_MAX_LINES][APRS_COLS + 1];
	uint32_t count = aprsRxHistoryCount();
	uint32_t idx = (uint32_t)menuDataGlobal.currentItemIndex;

	ucClearBuf();
	menuDisplayTitle(currentLanguage->aprs_monitor);
	if (count == 0U)
	{
		char line[48];
		aprsRxDiag_t d;
		aprsRxGetDiag(&d);

		if (monitorDiagPage != 0U)
		{
			aprsMonitorDrawDebugPage(&d);
			ucRender();
			return;
		}
		ucPrintAt(0, 16, aprsRxI2SActive() ? currentLanguage->aprs_listening : currentLanguage->aprs_paused, FONT_SIZE_1);
		snprintf(line, sizeof(line), "cb %lu pk %lu",
				(unsigned long)d.callbacks, (unsigned long)d.peak);
		ucPrintAt(0, 24, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "s0 %lu s1 %lu",
				(unsigned long)d.lastPeak0, (unsigned long)d.lastPeak1);
		ucPrintAt(0, 32, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "bt %lu fl %lu",
				(unsigned long)d.bits, (unsigned long)d.flags);
		ucPrintAt(0, 40, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "ce %lu ok %lu",
				(unsigned long)d.crcErrors, (unsigned long)d.framesOk);
		ucPrintAt(0, 48, line, FONT_SIZE_1);
		snprintf(line, sizeof(line), "%s rf %lu", currentLanguage->aprs_no_frames,
				(unsigned long)d.reqFails);
		ucPrintAt(0, 56, line, FONT_SIZE_1);
		ucRender();
		return;
	}
	if (idx >= count)
	{
		idx = count - 1U;
		menuDataGlobal.currentItemIndex = (int)idx;
	}
	const aprsRxRecord_t *rec = aprsRxHistoryGet(idx);
	if (rec != NULL)
	{
		int drawn = aprsWrapText(rec->line, lines, 5);
		for (int i = 0; i < 5; i++)
		{
			if (i < drawn)
			{
				ucPrintAt(0, (uint8_t)(16 + (i * 8)), lines[i], FONT_SIZE_1);
			}
		}
		if (rec->flags & 0x01U)
		{
			char c1[12], c2[12], line[24];
			aprsFormatCoord(rec->latE6, false, c1, sizeof(c1));
			aprsFormatCoord(rec->lonE6, true, c2, sizeof(c2));
			snprintf(line, sizeof(line), "%s%s", c1, c2);
			ucPrintAt(0, 56, line, FONT_SIZE_1);
		}
		else if (aprsRxI2SActive())
		{
			ucPrintAt(0, 56, currentLanguage->aprs_listening, FONT_SIZE_1);
		}
	}
	ucRender();
}

menuStatus_t menuAPRSMonitor(uiEvent_t *ev, bool isFirstRun)
{
	if (isFirstRun)
	{
		menuDataGlobal.currentItemIndex = 0;
		monitorDiagPage = 0U;
		monitorSerialSeen = aprsRxHistorySerial();
		monitorIndexSeen = 0;
		monitorActiveSeen = aprsRxI2SActive();
		monitorDiagSeen = ev->time;
		aprsMonitorDraw();
		return MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS;
	}
	uint32_t serial = aprsRxHistorySerial();
	uint32_t idx = (uint32_t)menuDataGlobal.currentItemIndex;
	bool active = aprsRxI2SActive();
	bool diagDue = (aprsRxHistoryCount() == 0U) && ((uint32_t)(ev->time - monitorDiagSeen) >= 250U);
	if ((serial != monitorSerialSeen) || (idx != monitorIndexSeen) ||
			(active != monitorActiveSeen) || diagDue)
	{
		monitorSerialSeen = serial;
		monitorIndexSeen = idx;
		monitorActiveSeen = active;
		monitorDiagSeen = ev->time;
		aprsMonitorDraw();
	}
	if (ev->events & BUTTON_EVENT)
	{
		if (repeatVoicePromptOnSK1(ev))
		{
			return MENU_STATUS_SUCCESS;
		}
	}
	if ((ev->events & KEY_EVENT) == 0)
	{
		return MENU_STATUS_SUCCESS;
	}
	uint32_t count = aprsRxHistoryCount();
	if ((count == 0U) && KEYCHECK_SHORTUP(ev->keys, KEY_STAR))
	{
		monitorDiagPage = (uint8_t)((monitorDiagPage + 1U) % 4U);
		aprsMonitorDraw();
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_DOWN) && (count > 0))
	{
		menuDataGlobal.currentItemIndex = (menuDataGlobal.currentItemIndex + 1) % (int)count;
		aprsMonitorDraw();
		return MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_UP) && (count > 0))
	{
		menuDataGlobal.currentItemIndex = (menuDataGlobal.currentItemIndex + (int)count - 1) % (int)count;
		aprsMonitorDraw();
		return MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_HASH))
	{
		aprsRxHistoryClear();
		menuDataGlobal.currentItemIndex = 0;
		aprsMonitorDraw();
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
	{
		menuSystemPopPreviousMenu();
		return MENU_STATUS_SUCCESS;
	}
	return MENU_STATUS_SUCCESS;
}
