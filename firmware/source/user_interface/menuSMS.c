/*
 * DMR SMS user interface: SMS menu, compose, inbox, sent, message view,
 * quick texts and SMS options.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <string.h>
#include <stdio.h>
#include "functions/settings.h"
#include "functions/trx.h"
#include "functions/ticks.h"
#include "functions/sound.h"
#include "functions/dmrSms.h"
#include "hardware/UC1701.h"
#include "user_interface/menuSystem.h"
#include "user_interface/uiLocalisation.h"
#include "user_interface/uiUtilities.h"

#define SMS_COLS        21
#define SMS_TEXT_LINES  4
#define SMS_VIEW_LINES  5
#define SMS_MAX_LINES   8

static char smsComposePrefill[DMR_SMS_COMPOSE_MAX + 1];
static bool smsComposePrefillValid;

static void smsMenuIncrement(int *idx, int count)
{
	*idx = (*idx + 1) % count;
}

static void smsMenuDecrement(int *idx, int count)
{
	*idx = (*idx + count - 1) % count;
}

/* --- shared helpers --------------------------------------------------------------------- */
static int smsLayoutText(const char *text, char lines[][SMS_COLS + 1], int maxLines)
{
	int line = 0;
	int col = 0;

	if (text[0] == 0)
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
		if (col >= SMS_COLS)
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

static void smsCursorLineCol(const char *text, int pos, int *lineOut, int *colOut, int *totalLines)
{
	int line = 0;
	int col = 0;
	int len = (int)strlen(text);
	char lines[SMS_MAX_LINES][SMS_COLS + 1];

	if (pos > len)
	{
		pos = len;
	}
	for (int i = 0; i < pos; i++)
	{
		if ((text[i] == '\n') || (text[i] == '\r'))
		{
			line++;
			col = 0;
		}
		else
		{
			if (col >= SMS_COLS)
			{
				line++;
				col = 0;
			}
			col++;
		}
	}
	if (col >= SMS_COLS)
	{
		line++;
		col = 0;
	}
	*lineOut = line;
	*colOut = col;
	int total = smsLayoutText(text, lines, SMS_MAX_LINES);
	if (total <= line)
	{
		total = line + 1;
	}
	if (total > SMS_MAX_LINES)
	{
		total = SMS_MAX_LINES;
	}
	*totalLines = total;
}

static void smsDrawInputText(const char *text, int pos, int yTop, int visibleLines, int *scroll, bool cursorOn)
{
	char lines[SMS_MAX_LINES][SMS_COLS + 1];
	int line, col, total;
	int totalDrawn = smsLayoutText(text, lines, SMS_MAX_LINES);

	smsCursorLineCol(text, pos, &line, &col, &total);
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
		if (idx < totalDrawn)
		{
			ucPrintAt(0, (uint8_t)(yTop + (i * 8)), lines[idx], FONT_SIZE_1);
		}
		if (cursorOn && (idx == line))
		{
			ucDrawFastHLine(col * 6, (int16_t)(yTop + (i * 8) + 7), 6, true);
		}
	}
}

static void smsMoveLeft(char *str, int *pos, bool del)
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

static void smsMoveRight(char *str, int *pos, int maxChars, bool insert)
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

static bool smsTextInputEvent(uiEvent_t *ev, char *buf, int *pos, int maxChars)
{
	if (ev->keys.event == KEY_MOD_PREVIEW)
	{
		if ((*pos >= 0) && (*pos < maxChars))
		{
			int len = (int)strlen(buf);
			buf[*pos] = ev->keys.key;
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
		if ((c >= 0x20) && (c < 0x7F) && (*pos >= 0) && (*pos < maxChars))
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

static void smsTextInputNavigation(uiEvent_t *ev, char *buf, int *pos, int maxChars)
{
	if (KEYCHECK_LONGDOWN(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_LEFT))
	{
		*pos = 0;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_LEFT))
	{
		smsMoveLeft(buf, pos, BUTTONCHECK_DOWN(ev, BUTTON_SK2));
	}
	else if (KEYCHECK_LONGDOWN(ev->keys, KEY_RIGHT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_RIGHT))
	{
		*pos = (int)strlen(buf);
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_RIGHT))
	{
		smsMoveRight(buf, pos, maxChars, BUTTONCHECK_DOWN(ev, BUTTON_SK2));
	}
}

static bool smsAsciiOnly(const char *text)
{
	for (const char *p = text; *p != 0; p++)
	{
		uint8_t c = (uint8_t)*p;
		if (!(((c >= 0x20U) && (c < 0x7FU)) || (c == '\r') || (c == '\n')))
		{
			return false;
		}
	}
	return true;
}

static const char *smsTxResultText(dmrSmsTxResult_t r)
{
	switch (r)
	{
		case DMR_SMS_TX_OK:          return currentLanguage->sms_sent;
		case DMR_SMS_TX_SENDING:     return currentLanguage->sms_sending;
		case DMR_SMS_TX_NOT_DMR:     return currentLanguage->sms_dmr_only;
		case DMR_SMS_TX_RX_ONLY:     return currentLanguage->rx_only;
		case DMR_SMS_TX_OUT_OF_BAND: return currentLanguage->out_of_band;
		case DMR_SMS_TX_NO_ID:       return currentLanguage->sms_no_id;
		case DMR_SMS_TX_BUSY:        return currentLanguage->sms_busy;
		case DMR_SMS_TX_BAD_TEXT:    return currentLanguage->sms_empty;
		case DMR_SMS_TX_NO_REPEATER: return currentLanguage->sms_no_repeater;
		case DMR_SMS_TX_TIMEOUT:     return currentLanguage->timeout;
		case DMR_SMS_TX_NO_ACK:      return currentLanguage->sms_no_ack;
		default:                     return currentLanguage->error;
	}
}

static bool smsCurrentPcDestination(uint32_t *dst, char *name, size_t nameSize)
{
	*dst = (trxTalkGroupOrPcId & 0x00FFFFFFU);
	if (((trxTalkGroupOrPcId >> 24) == PC_CALL_FLAG) && (*dst != 0U))
	{
		dmrSmsPeerName(*dst, false, name, nameSize);
		return true;
	}
	snprintf(name, nameSize, "%s", currentLanguage->sms_select_pc);
	return false;
}

/* --- SMS options ------------------------------------------------------------------------ */
enum SMS_OPTIONS_ITEMS { SMS_OPT_WAIT_ACK = 0, SMS_OPT_IN_FILTER, NUM_SMS_OPTIONS_ITEMS };

static void smsOptionsDraw(void)
{
	char buf[17];
	const char *left = NULL;
	const char *right = NULL;

	ucClearBuf();
	menuDisplayTitle(currentLanguage->sms_options);

	for (int i = -1; i <= 1; i++)
	{
		int mNum = menuGetMenuOffset(NUM_SMS_OPTIONS_ITEMS, i);
		if (mNum >= NUM_SMS_OPTIONS_ITEMS)
		{
			continue;
		}
		if (mNum == SMS_OPT_WAIT_ACK)
		{
			left = currentLanguage->wait_ack;
			right = (nonVolatileSettings.smsAckWait != 0U) ? currentLanguage->on : currentLanguage->off;
		}
		else if (mNum == SMS_OPT_IN_FILTER)
		{
			left = currentLanguage->in_filter;
			right = (nonVolatileSettings.smsInFilter == SMS_IN_FILTER_PC) ? currentLanguage->pc : currentLanguage->none;
		}
		else
		{
			continue;
		}
		snprintf(buf, sizeof(buf), "%s:%s", left, right);
		menuDisplayEntry(i, mNum, buf);
	}
	ucRender();
}

menuStatus_t menuSMSOptions(uiEvent_t *ev, bool isFirstRun)
{
	if (isFirstRun)
	{
		menuDataGlobal.endIndex = NUM_SMS_OPTIONS_ITEMS;
		menuDataGlobal.currentItemIndex = 0;
		smsOptionsDraw();
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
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
		bool changed = false;

		if (KEYCHECK_PRESS(ev->keys, KEY_DOWN))
		{
			smsMenuIncrement(&menuDataGlobal.currentItemIndex, NUM_SMS_OPTIONS_ITEMS);
			smsOptionsDraw();
			return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
		}
		else if (KEYCHECK_PRESS(ev->keys, KEY_UP))
		{
			smsMenuDecrement(&menuDataGlobal.currentItemIndex, NUM_SMS_OPTIONS_ITEMS);
			smsOptionsDraw();
			return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
		}
		else if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
		{
			settingsSaveSettings(false);
			menuSystemPopPreviousMenu();
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
		{
			settingsSaveSettings(false);
			menuSystemPopPreviousMenu();
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_PRESS(ev->keys, KEY_RIGHT) || KEYCHECK_PRESS(ev->keys, KEY_LEFT))
		{
			if (menuDataGlobal.currentItemIndex == SMS_OPT_WAIT_ACK)
			{
				settingsSet(nonVolatileSettings.smsAckWait, (nonVolatileSettings.smsAckWait != 0U) ? 0U : 1U);
				changed = true;
			}
			else if (menuDataGlobal.currentItemIndex == SMS_OPT_IN_FILTER)
			{
				settingsSet(nonVolatileSettings.smsInFilter,
						(nonVolatileSettings.smsInFilter == SMS_IN_FILTER_PC) ? SMS_IN_FILTER_NONE : SMS_IN_FILTER_PC);
				changed = true;
			}
		}
		if (changed)
		{
			settingsSaveSettings(false);
			smsOptionsDraw();
		}
	}
	return MENU_STATUS_SUCCESS;
}

/* --- quick text list -------------------------------------------------------------------- */
static int  qtEditSlot;
static bool qtEditExisting;
static int  qtStage;
static char qtTitle[DMR_SMS_QUICKTEXT_TITLE + 2];
static char qtText[DMR_SMS_COMPOSE_MAX + 2];
static int  qtPos;
static int  qtScroll;

static int smsQuickTextNewSlot(void)
{
	return dmrSmsQuickTextFirstFree();
}

static void smsQuickTextDraw(void)
{
	char buf[17];
	char title[DMR_SMS_QUICKTEXT_TITLE + 1];
	bool anyValid = false;

	ucClearBuf();
	menuDisplayTitle(currentLanguage->quick_text);

	for (int i = -1; i <= 1; i++)
	{
		int slot = menuGetMenuOffset(DMR_SMS_QUICKTEXT_MAX, i);
		if (slot >= DMR_SMS_QUICKTEXT_MAX)
		{
			continue;
		}
		if (dmrSmsQuickTextGet(slot, title, sizeof(title), NULL, 0))
		{
			snprintf(buf, sizeof(buf), "%.16s", title);
			anyValid = true;
		}
		else
		{
			snprintf(buf, sizeof(buf), "%s", currentLanguage->none);
		}
		menuDisplayEntry(i, slot, buf);
	}
	(void)anyValid;
	ucRender();
}

menuStatus_t menuSMSQuickText(uiEvent_t *ev, bool isFirstRun)
{
	if (isFirstRun)
	{
		menuDataGlobal.endIndex = DMR_SMS_QUICKTEXT_MAX;
		if (menuDataGlobal.currentItemIndex >= DMR_SMS_QUICKTEXT_MAX)
		{
			menuDataGlobal.currentItemIndex = 0;
		}
		smsQuickTextDraw();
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

	int slot = menuDataGlobal.currentItemIndex;
	char title[DMR_SMS_QUICKTEXT_TITLE + 1];
	bool valid = dmrSmsQuickTextGet(slot, title, sizeof(title), NULL, 0);

	if (KEYCHECK_PRESS(ev->keys, KEY_DOWN))
	{
		smsMenuIncrement(&menuDataGlobal.currentItemIndex, DMR_SMS_QUICKTEXT_MAX);
		smsQuickTextDraw();
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_UP))
	{
		smsMenuDecrement(&menuDataGlobal.currentItemIndex, DMR_SMS_QUICKTEXT_MAX);
		smsQuickTextDraw();
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_0) && !BUTTONCHECK_DOWN(ev, BUTTON_SK2))
	{
		int freeSlot = smsQuickTextNewSlot();
		if (freeSlot < 0)
		{
			soundSetMelody(MELODY_ERROR_BEEP);
			return MENU_STATUS_ERROR;
		}
		qtEditSlot = freeSlot;
		qtEditExisting = false;
		menuSystemPushNewMenu(MENU_SMS_QUICKTEXT_EDIT);
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
	{
		if (valid)
		{
			dmrSmsQuickTextGet(slot, NULL, 0, smsComposePrefill, sizeof(smsComposePrefill));
			smsComposePrefillValid = true;
			menuSystemPushNewMenu(MENU_SMS_COMPOSE);
		}
		else
		{
			int freeSlot = smsQuickTextNewSlot();
			if (freeSlot >= 0)
			{
				qtEditSlot = freeSlot;
				qtEditExisting = false;
				menuSystemPushNewMenu(MENU_SMS_QUICKTEXT_EDIT);
			}
		}
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_HASH))
	{
		if (valid)
		{
			dmrSmsQuickTextDelete(slot);
			soundSetMelody(MELODY_ACK_BEEP);
			smsQuickTextDraw();
		}
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_LONGDOWN(ev->keys, KEY_3))
	{
		if (valid)
		{
			qtEditSlot = slot;
			qtEditExisting = true;
			menuSystemPushNewMenu(MENU_SMS_QUICKTEXT_EDIT);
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

static void smsQuickTextEditDraw(uint32_t now, bool cursorOn)
{
	ucClearBuf();
	menuDisplayTitle((qtStage == 0) ? currentLanguage->sms_message : currentLanguage->sms_title);
	if (qtStage == 0)
	{
		smsDrawInputText(qtText, qtPos, 24, SMS_TEXT_LINES, &qtScroll, cursorOn);
	}
	else
	{
		int dummyScroll = 0;
		smsDrawInputText(qtTitle, qtPos, 24, 2, &dummyScroll, cursorOn);
	}
	(void)now;
	ucRender();
}

menuStatus_t menuSMSQuickTextEdit(uiEvent_t *ev, bool isFirstRun)
{
	static uint32_t lastBlink = 0;
	static bool blinkOn = true;

	if (isFirstRun)
	{
		qtStage = 0;
		qtScroll = 0;
		qtPos = 0;
		qtTitle[0] = 0;
		qtText[0] = 0;
		if (qtEditExisting)
		{
			dmrSmsQuickTextGet(qtEditSlot, qtTitle, sizeof(qtTitle), qtText, sizeof(qtText));
		}
		qtPos = (int)strlen(qtText);
		keypadAlphaEnable = true;
		lastBlink = ev->time;
		blinkOn = true;
		smsQuickTextEditDraw(ev->time, blinkOn);
		return MENU_STATUS_INPUT_TYPE;
	}

	char *buf = (qtStage == 0) ? qtText : qtTitle;
	int maxChars = (qtStage == 0) ? DMR_SMS_COMPOSE_MAX : DMR_SMS_QUICKTEXT_TITLE;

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
			if (qtStage == 0)
			{
				if (qtText[0] == 0)
				{
					soundSetMelody(MELODY_ERROR_BEEP);
					return MENU_STATUS_ERROR;
				}
				qtStage = 1;
				qtPos = (int)strlen(qtTitle);
				blinkOn = true;
				lastBlink = ev->time;
				smsQuickTextEditDraw(ev->time, blinkOn);
			}
			else
			{
				if (qtTitle[0] == 0)
				{
					soundSetMelody(MELODY_ERROR_BEEP);
					return MENU_STATUS_ERROR;
				}
				if (dmrSmsQuickTextSave(qtEditSlot, qtTitle, qtText))
				{
					soundSetMelody(MELODY_ACK_BEEP);
				}
				else
				{
					soundSetMelody(MELODY_ERROR_BEEP);
				}
				menuSystemPopPreviousMenu();
			}
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
		{
			if (qtStage == 1)
			{
				qtStage = 0;
				qtPos = (int)strlen(qtText);
				blinkOn = true;
				lastBlink = ev->time;
				smsQuickTextEditDraw(ev->time, blinkOn);
			}
			else
			{
				menuSystemPopPreviousMenu();
			}
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_LONGDOWN(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_LEFT) ||
				KEYCHECK_SHORTUP(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN(ev->keys, KEY_RIGHT) ||
				KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_RIGHT) || KEYCHECK_SHORTUP(ev->keys, KEY_RIGHT))
		{
			smsTextInputNavigation(ev, buf, &qtPos, maxChars);
			blinkOn = true;
			lastBlink = ev->time;
			smsQuickTextEditDraw(ev->time, blinkOn);
			return MENU_STATUS_SUCCESS;
		}
		else if (smsTextInputEvent(ev, buf, &qtPos, maxChars))
		{
			blinkOn = true;
			lastBlink = ev->time;
			smsQuickTextEditDraw(ev->time, blinkOn);
			return MENU_STATUS_SUCCESS;
		}
	}
	else if ((ev->time - lastBlink) >= 500U)
	{
		lastBlink = ev->time;
		blinkOn = !blinkOn;
		smsQuickTextEditDraw(ev->time, blinkOn);
	}
	return MENU_STATUS_SUCCESS;
}

/* --- compose ---------------------------------------------------------------------------- */
static char composeText[DMR_SMS_COMPOSE_MAX + 2];
static int  composePos;
static int  composeScroll;
static bool composeStatusTx;
static bool composeShownBusy;
static char composeStatusMsg[24];
static uint32_t composeStatusUntil;

static void smsComposeDraw(uint32_t now, bool cursorOn)
{
	char dest[24];
	uint32_t dst;
	bool hasDest = smsCurrentPcDestination(&dst, dest, sizeof(dest));
	char line[32];

	ucClearBuf();
	menuDisplayTitle(currentLanguage->send_sms);

	if (hasDest)
	{
		snprintf(line, sizeof(line), "%s:%.20s", currentLanguage->sms_to, dest);
	}
	else
	{
		snprintf(line, sizeof(line), "%s", dest);
	}
	ucPrintAt(0, 16, line, FONT_SIZE_1);

	if (composeStatusTx || (composeStatusMsg[0] != 0))
	{
		const char *status = composeStatusMsg;

		if (composeStatusTx)
		{
			if (dmrSmsTxBusy())
			{
				status = (nonVolatileSettings.smsAckWait != 0U) ? currentLanguage->sms_wait_ack : currentLanguage->sms_sending;
			}
			else
			{
				status = smsTxResultText(dmrSmsTxResult());
			}
		}
		ucPrintCentered(32, status, FONT_SIZE_3);
	}
	else
	{
		smsDrawInputText(composeText, composePos, 24, SMS_TEXT_LINES, &composeScroll, cursorOn);
	}
	(void)now;
	ucRender();
}

static void smsComposeSetStatus(const char *text, uint32_t until)
{
	snprintf(composeStatusMsg, sizeof(composeStatusMsg), "%s", text);
	composeStatusUntil = until;
}

menuStatus_t menuSMSCompose(uiEvent_t *ev, bool isFirstRun)
{
	static uint32_t lastBlink = 0;
	static bool blinkOn = true;

	if (isFirstRun)
	{
		if (smsComposePrefillValid)
		{
			snprintf(composeText, sizeof(composeText), "%s", smsComposePrefill);
			smsComposePrefillValid = false;
			smsComposePrefill[0] = 0;
		}
		else
		{
			composeText[0] = 0;
		}
		composePos = (int)strlen(composeText);
		composeScroll = 0;
		composeStatusTx = false;
		composeShownBusy = false;
		composeStatusMsg[0] = 0;
		composeStatusUntil = 0;
		keypadAlphaEnable = true;
		lastBlink = ev->time;
		blinkOn = true;
		smsComposeDraw(ev->time, blinkOn);
		return MENU_STATUS_INPUT_TYPE;
	}

	uint32_t now = ev->time;

	if (composeStatusTx)
	{
		if (dmrSmsTxBusy())
		{
			if (!composeShownBusy)
			{
				composeShownBusy = true;
				smsComposeDraw(now, false);
			}
			return MENU_STATUS_SUCCESS;
		}
		if (composeShownBusy)
		{
			composeShownBusy = false;
			composeStatusUntil = now + 2000U;
			smsComposeDraw(now, false);
			return MENU_STATUS_SUCCESS;
		}
		if (now >= composeStatusUntil)
		{
			composeStatusTx = false;
			composeStatusMsg[0] = 0;
			keypadAlphaEnable = true;
			menuSystemPopPreviousMenu();
			return MENU_STATUS_SUCCESS;
		}
		if (ev->events & KEY_EVENT)
		{
			if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN) || KEYCHECK_SHORTUP(ev->keys, KEY_RED))
			{
				composeStatusTx = false;
				composeStatusMsg[0] = 0;
				keypadAlphaEnable = true;
				menuSystemPopPreviousMenu();
				return MENU_STATUS_SUCCESS;
			}
		}
		return MENU_STATUS_SUCCESS;
	}

	if (composeStatusMsg[0] != 0)
	{
		if (now >= composeStatusUntil)
		{
			composeStatusMsg[0] = 0;
			keypadAlphaEnable = true;
			lastBlink = now;
			blinkOn = true;
			smsComposeDraw(now, blinkOn);
			return MENU_STATUS_SUCCESS;
		}
		if ((ev->events & KEY_EVENT) &&
				(KEYCHECK_SHORTUP(ev->keys, KEY_RED) || KEYCHECK_SHORTUP(ev->keys, KEY_GREEN) || KEYCHECK_PRESS(ev->keys, KEY_DOWN)))
		{
			composeStatusMsg[0] = 0;
			keypadAlphaEnable = true;
			lastBlink = now;
			blinkOn = true;
			smsComposeDraw(now, blinkOn);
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
		if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
		{
			uint32_t dst;
			char dest[24];

			if (composeText[0] == 0)
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				smsComposeSetStatus(currentLanguage->sms_empty, now + 1500U);
				smsComposeDraw(now, false);
				return MENU_STATUS_ERROR;
			}
			if (strlen(composeText) > DMR_SMS_COMPOSE_MAX)
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				smsComposeSetStatus(currentLanguage->sms_too_long, now + 1500U);
				smsComposeDraw(now, false);
				return MENU_STATUS_ERROR;
			}
			if (smsAsciiOnly(composeText) == false)
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				smsComposeSetStatus(currentLanguage->sms_ascii_only, now + 1500U);
				smsComposeDraw(now, false);
				return MENU_STATUS_ERROR;
			}
			if (smsCurrentPcDestination(&dst, dest, sizeof(dest)) == false)
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				smsComposeSetStatus(currentLanguage->sms_select_pc, now + 1500U);
				smsComposeDraw(now, false);
				return MENU_STATUS_ERROR;
			}
			dmrSmsTxResult_t r = dmrSmsSend(composeText, dst, false);
			if (r != DMR_SMS_TX_OK)
			{
				soundSetMelody(MELODY_ERROR_BEEP);
				smsComposeSetStatus(smsTxResultText(r), now + 1500U);
				smsComposeDraw(now, false);
				return MENU_STATUS_ERROR;
			}
			composeStatusTx = true;
			composeShownBusy = true;
			composeStatusMsg[0] = 0;
			composeStatusUntil = 0;
			keypadAlphaEnable = false;
			smsComposeDraw(now, false);
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_SHORTUP(ev->keys, KEY_RED))
		{
			menuSystemPopPreviousMenu();
			return MENU_STATUS_SUCCESS;
		}
		else if (KEYCHECK_LONGDOWN(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_LEFT) ||
				KEYCHECK_SHORTUP(ev->keys, KEY_LEFT) || KEYCHECK_LONGDOWN(ev->keys, KEY_RIGHT) ||
				KEYCHECK_LONGDOWN_REPEAT(ev->keys, KEY_RIGHT) || KEYCHECK_SHORTUP(ev->keys, KEY_RIGHT))
		{
			smsTextInputNavigation(ev, composeText, &composePos, DMR_SMS_COMPOSE_MAX);
			blinkOn = true;
			lastBlink = now;
			smsComposeDraw(now, blinkOn);
			return MENU_STATUS_SUCCESS;
		}
		else if (smsTextInputEvent(ev, composeText, &composePos, DMR_SMS_COMPOSE_MAX))
		{
			blinkOn = true;
			lastBlink = now;
			smsComposeDraw(now, blinkOn);
			return MENU_STATUS_SUCCESS;
		}
	}
	else if ((now - lastBlink) >= 500U)
	{
		lastBlink = now;
		blinkOn = !blinkOn;
		smsComposeDraw(now, blinkOn);
	}
	return MENU_STATUS_SUCCESS;
}

/* --- inbox / sent lists ----------------------------------------------------------------- */
static dmrSmsMessage_t viewMsg;
static bool viewOutgoing;
static int  viewScroll;
static dmrSmsTxResult_t viewLastResult;
static bool viewResending;
static bool viewShownBusy;
static uint32_t viewStatusUntil;

static void smsFolderDraw(bool outgoing, int unread)
{
	char buf[17];
	dmrSmsMessage_t msg;
	int count = dmrSmsGetCount(outgoing);

	ucClearBuf();
	if (outgoing)
	{
		menuDisplayTitle(currentLanguage->sent);
	}
	else if (unread > 0)
	{
		snprintf(buf, sizeof(buf), "%s(%d)", currentLanguage->inbox, unread);
		menuDisplayTitle(buf);
	}
	else
	{
		menuDisplayTitle(currentLanguage->inbox);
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
		if (dmrSmsGet(outgoing, idx, &msg))
		{
			char peer[24];
			uint32_t peerId = outgoing ? msg.dst : msg.src;
			dmrSmsPeerName(peerId, outgoing && ((msg.flags & DMR_SMS_FLAG_GROUP) != 0U), peer, sizeof(peer));
			if (!outgoing && ((msg.flags & DMR_SMS_FLAG_UNREAD) != 0U))
			{
				snprintf(buf, sizeof(buf), "*%.15s", peer);
			}
			else
			{
				snprintf(buf, sizeof(buf), "%.16s", peer);
			}
			menuDisplayEntry(i, idx, buf);
		}
	}
	ucRender();
}

menuStatus_t menuSMSFolder(uiEvent_t *ev, bool isFirstRun)
{
	static uint32_t lastSerial;
	bool outgoing = (menuSystemGetCurrentMenuNumber() == MENU_SMS_SENT);

	if (isFirstRun)
	{
		int count = dmrSmsGetCount(outgoing);
		lastSerial = dmrSmsSerial();
		menuDataGlobal.endIndex = count;
		if (menuDataGlobal.currentItemIndex >= count)
		{
			menuDataGlobal.currentItemIndex = 0;
		}
		smsFolderDraw(outgoing, dmrSmsUnreadCount());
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
		if (lastSerial != dmrSmsSerial())
		{
			int count = dmrSmsGetCount(outgoing);
			lastSerial = dmrSmsSerial();
			menuDataGlobal.endIndex = count;
			if (menuDataGlobal.currentItemIndex >= count)
			{
				menuDataGlobal.currentItemIndex = (count > 0) ? (count - 1) : 0;
			}
			smsFolderDraw(outgoing, dmrSmsUnreadCount());
		}
		return MENU_STATUS_SUCCESS;
	}

	int count = dmrSmsGetCount(outgoing);
	lastSerial = dmrSmsSerial();
	menuDataGlobal.endIndex = count;

	if ((KEYCHECK_PRESS(ev->keys, KEY_DOWN) || KEYCHECK_PRESS(ev->keys, KEY_UP)) && (count > 0))
	{
		if (KEYCHECK_PRESS(ev->keys, KEY_DOWN))
		{
			smsMenuIncrement(&menuDataGlobal.currentItemIndex, count);
		}
		else
		{
			smsMenuDecrement(&menuDataGlobal.currentItemIndex, count);
		}
		smsFolderDraw(outgoing, dmrSmsUnreadCount());
		return (MENU_STATUS_LIST_TYPE | MENU_STATUS_SUCCESS);
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_GREEN))
	{
		if ((count > 0) && dmrSmsGet(outgoing, menuDataGlobal.currentItemIndex, &viewMsg))
		{
			viewOutgoing = outgoing;
			viewScroll = 0;
			viewResending = false;
			viewShownBusy = false;
			viewStatusUntil = 0;
			viewLastResult = DMR_SMS_TX_OK;
			if (!outgoing)
			{
				dmrSmsMarkRead(viewMsg.seq);
			}
			menuSystemPushNewMenu(MENU_SMS_MESSAGE);
		}
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_SHORTUP(ev->keys, KEY_HASH))
	{
		if ((count > 0) && dmrSmsDeleteIndex(outgoing, menuDataGlobal.currentItemIndex))
		{
			soundSetMelody(MELODY_ACK_BEEP);
			count = dmrSmsGetCount(outgoing);
			menuDataGlobal.endIndex = count;
			if (menuDataGlobal.currentItemIndex >= count)
			{
				menuDataGlobal.currentItemIndex = (count > 0) ? (count - 1) : 0;
			}
			smsFolderDraw(outgoing, dmrSmsUnreadCount());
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

/* --- message view ----------------------------------------------------------------------- */
static void smsMessageDraw(int totalLines)
{
	char peer[24];
	char lines[SMS_MAX_LINES][SMS_COLS + 1];
	int drawn = smsLayoutText(viewMsg.text, lines, SMS_MAX_LINES);
	uint32_t peerId = viewOutgoing ? viewMsg.dst : viewMsg.src;

	dmrSmsPeerName(peerId, viewOutgoing && ((viewMsg.flags & DMR_SMS_FLAG_GROUP) != 0U), peer, sizeof(peer));

	ucClearBuf();
	menuDisplayTitle(peer);
	for (int i = 0; i < SMS_VIEW_LINES; i++)
	{
		int idx = viewScroll + i;
		if (idx < drawn)
		{
			ucPrintAt(0, (uint8_t)(16 + (i * 8)), lines[idx], FONT_SIZE_1);
		}
	}

	if (viewResending || (viewStatusUntil != 0U))
	{
		const char *status;
		if (viewResending)
		{
			if (dmrSmsTxBusy())
			{
				status = (nonVolatileSettings.smsAckWait != 0U) ? currentLanguage->sms_wait_ack : currentLanguage->sms_sending;
			}
			else
			{
				status = smsTxResultText(dmrSmsTxResult());
			}
		}
		else
		{
			status = smsTxResultText(viewLastResult);
		}
		ucPrintAt(0, 56, status, FONT_SIZE_1);
	}
	(void)totalLines;
	ucRender();
}

menuStatus_t menuSMSMessage(uiEvent_t *ev, bool isFirstRun)
{
	static int totalLines;

	if (isFirstRun)
	{
		char lines[SMS_MAX_LINES][SMS_COLS + 1];
		totalLines = smsLayoutText(viewMsg.text, lines, SMS_MAX_LINES);
		smsMessageDraw(totalLines);
		return MENU_STATUS_SUCCESS;
	}

	uint32_t now = ev->time;

	if (viewResending)
	{
		bool busy = dmrSmsTxBusy();
		if (busy != viewShownBusy)
		{
			viewShownBusy = busy;
			smsMessageDraw(totalLines);
		}
		if (!busy)
		{
			viewResending = false;
			viewLastResult = dmrSmsTxResult();
			viewStatusUntil = now + 2000U;
			smsMessageDraw(totalLines);
		}
		return MENU_STATUS_SUCCESS;
	}
	if ((viewStatusUntil != 0U) && (now >= viewStatusUntil))
	{
		viewStatusUntil = 0;
		smsMessageDraw(totalLines);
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
		dmrSmsDeleteSeq(viewMsg.seq);
		soundSetMelody(MELODY_ACK_BEEP);
		menuSystemPopPreviousMenu();
		return MENU_STATUS_SUCCESS;
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_DOWN))
	{
		if ((viewScroll + SMS_VIEW_LINES) < totalLines)
		{
			viewScroll++;
			smsMessageDraw(totalLines);
		}
	}
	else if (KEYCHECK_PRESS(ev->keys, KEY_UP))
	{
		if (viewScroll > 0)
		{
			viewScroll--;
			smsMessageDraw(totalLines);
		}
	}
	else if (KEYCHECK_LONGDOWN(ev->keys, KEY_6))
	{
		if (viewOutgoing && !viewResending)
		{
			dmrSmsTxResult_t r = dmrSmsSend(viewMsg.text, viewMsg.dst,
					(viewMsg.flags & DMR_SMS_FLAG_GROUP) != 0U);
			if (r == DMR_SMS_TX_OK)
			{
				viewResending = true;
				viewShownBusy = true;
				viewStatusUntil = 0;
			}
			else
			{
				viewLastResult = r;
				viewStatusUntil = now + 2000U;
				soundSetMelody(MELODY_ERROR_BEEP);
			}
			smsMessageDraw(totalLines);
		}
		return MENU_STATUS_SUCCESS;
	}
	return MENU_STATUS_SUCCESS;
}
