#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include "menu.h"
#include "saves.h"
#include "libfont.h"
#include "ps2pad.h"

#define DIALOG_WINDOW_WIDTH						(500)
#define DIALOG_WINDOW_HEIGHT					(250)

int init_loading_screen(const char* msg);
void stop_loading_screen(void);

static char progress_bar[128];

static void drawDialog(const char* msg, const char *dialog_opts[], int selected)
{
    SDL_Rect dialog_rect = {
        (SCREEN_WIDTH - DIALOG_WINDOW_WIDTH)/2,
        (SCREEN_HEIGHT - DIALOG_WINDOW_HEIGHT)/2,
        DIALOG_WINDOW_WIDTH,
        DIALOG_WINDOW_HEIGHT };

    SDL_SetRenderDrawColor(renderer, 0xA0, 0xA0, 0xA0, SDL_ALPHA_OPAQUE);
    SDL_RenderFillRect(renderer, &dialog_rect);
    DrawTexture(&menu_textures[help_png_index], dialog_rect.x +4, dialog_rect.y +4, 0, dialog_rect.w -4, dialog_rect.h -4, 0xFFFFFF00 | 0xFF);

    SetFontSize(APP_FONT_SIZE_DESCRIPTION);
    SetFontColor(0xFFFFFF00 | 0xFF, 0);
    SetFontAlign(FONT_ALIGN_SCREEN_CENTER);

    if (selected < 0)
    {
        char *tmp = strdup(msg);
        dialog_rect.h = dialog_rect.y + 70;

        for (char *line = strtok(tmp, "\n"); line != NULL; line = strtok(NULL, "\n"), dialog_rect.h += 16)
            DrawString(0, dialog_rect.h, line);

        DrawString(0, dialog_rect.y + DIALOG_WINDOW_HEIGHT - 30, dialog_opts[0]);
        SetFontAlign(FONT_ALIGN_LEFT);
        free(tmp);
        return;
    }

    DrawString(0, dialog_rect.y + 0x10, msg);
    for (int i = 0; dialog_opts[i] != NULL; i++)
    {
        DrawString(0, dialog_rect.y + 0x30 + (i*16), dialog_opts[i]);

        if (selected == i)
        {
            DrawTexture(&menu_textures[mark_line_png_index], dialog_rect.x, dialog_rect.y + 0x30 + (i*16), 0, dialog_rect.w, menu_textures[mark_line_png_index].height, 0xFFFFFF00 | 0xFF);
//            DrawTextureCenteredX(&menu_textures[mark_arrow_png_index], MENU_ICON_OFF + MENU_TITLE_OFF, y_off, 0, (2 * APP_LINE_OFFSET) / 3, APP_LINE_OFFSET + 2, 0xFFFFFF00 | alpha);
        }
    }

    DrawFormatString(0, dialog_rect.y + DIALOG_WINDOW_HEIGHT - 30, "%c %s   %c %s", CHAR_BTN_X, _("OK"), CHAR_BTN_O, _("Cancel"));
    SetFontAlign(FONT_ALIGN_LEFT);
}

int show_dialog(int tdialog, const char * format, ...)
{
    va_list opt;
    char buf[512];
    char ok_str[64], yesno_str[128];
    const char* ok_opt[] = {ok_str, NULL};
    const char* yesno_opt[] = {yesno_str, NULL};

    snprintf(ok_str, sizeof(ok_str), "%c %s", CHAR_BTN_X, _("OK"));
    snprintf(yesno_str, sizeof(yesno_str), "%c %s   %c %s", CHAR_BTN_X, _("Yes"), CHAR_BTN_O, _("No"));

    va_start(opt, format);
    vsnprintf(buf, sizeof(buf), format, opt);
    va_end(opt);

    do {
        SDL_RenderClear(renderer);
        DrawBackgroundTexture(0, 0xFF);

        drawDialog(buf, (tdialog == DIALOG_TYPE_YESNO) ? yesno_opt : ok_opt, -1);
        ps2PadUpdate();
        if (ps2PadGetButtonPressed(PAD_CIRCLE))
            return 0;

        SDL_RenderPresent(renderer);
    } while (!ps2PadGetButtonPressed(PAD_CROSS));

    return (1);
}

int show_multi_dialog(const char** options, const char * msg)
{
    int sel = 0;

    do {
        SDL_RenderClear(renderer);
        DrawBackgroundTexture(0, 0xFF);

        drawDialog(msg, options, sel);
        ps2PadUpdate();
        if (ps2PadGetButtonPressed(PAD_CIRCLE))
            return (-1);

        if (ps2PadGetButtonPressed(PAD_UP) && sel > 0)
            sel--;

        if (ps2PadGetButtonPressed(PAD_DOWN) && options[sel+1] != NULL)
            sel++;

        SDL_RenderPresent(renderer);
    } while (!ps2PadGetButtonPressed(PAD_CROSS));

    return (sel);
}

void init_progress_bar(const char* msg)
{
    SetExtraSpace(0);
    SetCurrentFont(font_console_8x16);
    strncpy(progress_bar, msg, sizeof(progress_bar) - 1);
    init_loading_screen(progress_bar);
    SetFontSize(8, 16);
}

void end_progress_bar(void)
{
    stop_loading_screen();
    SetCurrentFont(font_adonais_regular);
    SetExtraSpace(-10);
}

void update_progress_bar(uint64_t progress, const uint64_t total_size, const char* msg)
{
    float bar_value = (100.0f * ((double) progress)) / ((double) (total_size ? total_size : ~0));

    snprintf(progress_bar, sizeof(progress_bar), "%44.0f%%", bar_value);
    bar_value /= 2.5f;

    for (int i = 0; i < 40; i++)
        progress_bar[i] = (i+1 <= (int)bar_value) ? '\xDB' : '\xB0';
}


/*
 * On-screen keyboard (the PS2 has no system one)
 *
 * A 10-column grid of keys in three layouts (lowercase, uppercase, symbols),
 * and a bottom row of special keys. Only ASCII text can be typed.
 *
 *   D-pad      move between keys       Cross      press the key
 *   Square     delete (before cursor)  Triangle   space
 *   L1 / R1    move the text cursor    Select     next layout
 *   Start      done                    Circle     cancel
 */
#define OSK_COLS            10
#define OSK_ROWS            4                       // character rows; the special keys row is below them
#define OSK_KEY_W           48
#define OSK_KEY_H           30
#define OSK_KEY_GAP         4
#define OSK_WINDOW_WIDTH    (OSK_COLS * (OSK_KEY_W + OSK_KEY_GAP) + 36)
#define OSK_WINDOW_HEIGHT   350
#define OSK_MAX_TEXT        256

enum osk_layout { OSK_LOWER, OSK_UPPER, OSK_SYMBOLS, OSK_LAYOUTS };

// the special keys, two columns wide each
enum osk_special { OSK_KEY_CASE, OSK_KEY_SYMBOLS, OSK_KEY_SPACE, OSK_KEY_DELETE, OSK_KEY_DONE, OSK_SPECIAL_KEYS };

static const char* const osk_keys[OSK_LAYOUTS][OSK_ROWS] = {
    { "1234567890", "qwertyuiop", "asdfghjkl:", "zxcvbnm./-" },
    { "1234567890", "QWERTYUIOP", "ASDFGHJKL:", "ZXCVBNM./-" },
    { "!@#$%^&*()", "_+=[]{}\\|~", ";'\",<>?`  ", "-./:      " },
};

// a key in a layout, 0 for an empty slot
static char osk_key_char(int layout, int row, int col)
{
    char c = osk_keys[layout][row][col];
    return (c == ' ') ? 0 : c;
}

static const char* osk_special_label(int key, int layout)
{
    switch (key)
    {
    case OSK_KEY_CASE:
        return (layout == OSK_UPPER) ? "abc" : "ABC";
    case OSK_KEY_SYMBOLS:
        return (layout == OSK_SYMBOLS) ? "abc" : "#+=";
    case OSK_KEY_SPACE:
        return _("Space");
    case OSK_KEY_DELETE:
        return _("Delete");
    default:
        return _("OK");
    }
}

static void osk_draw_key(int x, int y, int w, const char* label, int selected)
{
    SDL_Rect key = { x, y, w, OSK_KEY_H };

    if (selected)
        SDL_SetRenderDrawColor(renderer, 0xF0, 0xC0, 0x30, SDL_ALPHA_OPAQUE);
    else
        SDL_SetRenderDrawColor(renderer, 0x50, 0x50, 0x50, SDL_ALPHA_OPAQUE);
    SDL_RenderFillRect(renderer, &key);

    // shrink labels that don't fit (translated special keys)
    SetFontSize(APP_FONT_SIZE_DESCRIPTION);
    if (WidthFromStr(label) > w - 6)
        SetFontSize(APP_FONT_SIZE_SUBTEXT);

    SetFontColor((selected ? 0x00000000 : 0xFFFFFF00) | 0xFF, 0);
    DrawString(x + (w - WidthFromStr(label)) / 2, y + (OSK_KEY_H - 21) / 2, label);
}

// The text box: shows the part of the text around the cursor that fits
static void osk_draw_text(int x, int y, int w, const char* text, int cursor)
{
    char part[OSK_MAX_TEXT];
    int start = 0, end, len = strlen(text);
    SDL_Rect box = { x, y, w, OSK_KEY_H + 4 };

    SDL_SetRenderDrawColor(renderer, 0x20, 0x20, 0x20, SDL_ALPHA_OPAQUE);
    SDL_RenderFillRect(renderer, &box);

    SetFontSize(APP_FONT_SIZE_DESCRIPTION);
    SetFontColor(0xFFFFFF00 | 0xFF, 0);
    x += 6;
    w -= 12;

    // first visible character: the text before the cursor has to fit
    do {
        snprintf(part, sizeof(part), "%.*s", cursor - start, text + start);
    } while (WidthFromStr(part) > w && ++start < cursor);

    // last visible character
    for (end = cursor; end < len; end++)
    {
        snprintf(part, sizeof(part), "%.*s", end + 1 - start, text + start);
        if (WidthFromStr(part) > w)
            break;
    }

    snprintf(part, sizeof(part), "%.*s", end - start, text + start);
    DrawString(x, y + 6, part);

    // blinking cursor
    if ((SDL_GetTicks() / 400) % 2 == 0)
    {
        snprintf(part, sizeof(part), "%.*s", cursor - start, text + start);
        SDL_Rect caret = { x + WidthFromStr(part), y + 4, 2, OSK_KEY_H - 4 };
        SDL_SetRenderDrawColor(renderer, 0xFF, 0xFF, 0xFF, SDL_ALPHA_OPAQUE);
        SDL_RenderFillRect(renderer, &caret);
    }
}

static void osk_draw(const char* title, const char* text, int cursor, int layout, int row, int col)
{
    SDL_Rect win = {
        (SCREEN_WIDTH - OSK_WINDOW_WIDTH) / 2,
        (SCREEN_HEIGHT - OSK_WINDOW_HEIGHT) / 2,
        OSK_WINDOW_WIDTH,
        OSK_WINDOW_HEIGHT };
    int x0 = win.x + 18, y0 = win.y + 96;
    char key[2] = {0, 0};

    SDL_SetRenderDrawColor(renderer, 0xA0, 0xA0, 0xA0, SDL_ALPHA_OPAQUE);
    SDL_RenderFillRect(renderer, &win);
    DrawTexture(&menu_textures[help_png_index], win.x + 4, win.y + 4, 0, win.w - 4, win.h - 4, 0xFFFFFF00 | 0xFF);

    SetFontAlign(FONT_ALIGN_LEFT);
    SetFontSize(APP_FONT_SIZE_DESCRIPTION);
    SetFontColor(0xFFFFFF00 | 0xFF, 0);
    DrawString(x0, win.y + 14, title);

    osk_draw_text(x0, win.y + 46, OSK_COLS * (OSK_KEY_W + OSK_KEY_GAP) - OSK_KEY_GAP, text, cursor);

    for (int r = 0; r < OSK_ROWS; r++)
        for (int c = 0; c < OSK_COLS; c++)
        {
            if ((key[0] = osk_key_char(layout, r, c)) == 0)
                continue;

            osk_draw_key(x0 + c * (OSK_KEY_W + OSK_KEY_GAP), y0 + r * (OSK_KEY_H + OSK_KEY_GAP), OSK_KEY_W, key, (r == row && c == col));
        }

    for (int k = 0; k < OSK_SPECIAL_KEYS; k++)
        osk_draw_key(x0 + k * 2 * (OSK_KEY_W + OSK_KEY_GAP), y0 + OSK_ROWS * (OSK_KEY_H + OSK_KEY_GAP),
            2 * OSK_KEY_W + OSK_KEY_GAP, osk_special_label(k, layout), (row == OSK_ROWS && col / 2 == k));

    SetFontSize(APP_FONT_SIZE_SUBTEXT);
    SetFontColor(0xFFFFFF00 | 0xFF, 0);
    SetFontAlign(FONT_ALIGN_SCREEN_CENTER);
    DrawFormatString(0, win.y + win.h - 26, "%c %s   %c %s   %c %s   %c %s   START %s",
        CHAR_BTN_X, _("Select"), CHAR_BTN_S, _("Delete"), CHAR_BTN_T, _("Space"), CHAR_BTN_O, _("Cancel"), _("OK"));
    SetFontAlign(FONT_ALIGN_LEFT);
}

static void osk_insert(char* text, size_t max_len, int* cursor, char c)
{
    size_t len = strlen(text);

    if (len >= max_len)
        return;

    memmove(text + *cursor + 1, text + *cursor, len - *cursor + 1);
    text[(*cursor)++] = c;
}

static void osk_delete(char* text, int* cursor)
{
    if (*cursor == 0)
        return;

    memmove(text + *cursor - 1, text + *cursor, strlen(text + *cursor) + 1);
    (*cursor)--;
}

// Moves the selection to the next key in a direction, skipping empty slots
static void osk_move(int layout, int* row, int* col, int drow, int dcol)
{
    if (dcol)
    {
        if (*row == OSK_ROWS)
        {
            // special keys: two columns each
            int k = (*col / 2 + dcol + OSK_SPECIAL_KEYS) % OSK_SPECIAL_KEYS;
            *col = k * 2;
            return;
        }

        for (int i = 0; i < OSK_COLS; i++)
        {
            *col = (*col + dcol + OSK_COLS) % OSK_COLS;
            if (osk_key_char(layout, *row, *col))
                return;
        }
        return;
    }

    for (int i = 0; i <= OSK_ROWS; i++)
    {
        *row = (*row + drow + OSK_ROWS + 1) % (OSK_ROWS + 1);
        if (*row == OSK_ROWS || osk_key_char(layout, *row, *col))
            return;
    }
}

/*
 * Asks for a line of text: text has the initial value, and gets the new one.
 * Returns 1 when it's confirmed (OK key or Start), 0 when it's cancelled
 * (Circle), leaving text unchanged.
 */
int osk_dialog_get_text(const char* title, char* text, uint32_t size)
{
    char buf[OSK_MAX_TEXT];
    size_t max_len;
    int cursor, layout = OSK_LOWER, row = 1, col = 0;

    if (size < 2)
        return 0;

    max_len = ((size < sizeof(buf)) ? size : sizeof(buf)) - 1;
    snprintf(buf, max_len + 1, "%s", text);
    cursor = strlen(buf);

    for (;;)
    {
        SDL_RenderClear(renderer);
        DrawBackgroundTexture(0, 0xFF);
        osk_draw(title, buf, cursor, layout, row, col);
        SDL_RenderPresent(renderer);

        ps2PadUpdate();

        if (ps2PadGetButtonPressed(PAD_CIRCLE))
            return 0;

        if (ps2PadGetButtonPressed(PAD_START))
            break;

        if (ps2PadGetButtonHold(PAD_UP))
            osk_move(layout, &row, &col, -1, 0);
        else if (ps2PadGetButtonHold(PAD_DOWN))
            osk_move(layout, &row, &col, 1, 0);
        else if (ps2PadGetButtonHold(PAD_LEFT))
            osk_move(layout, &row, &col, 0, -1);
        else if (ps2PadGetButtonHold(PAD_RIGHT))
            osk_move(layout, &row, &col, 0, 1);
        else if (ps2PadGetButtonHold(PAD_L1) && cursor > 0)
            cursor--;
        else if (ps2PadGetButtonHold(PAD_R1) && buf[cursor])
            cursor++;
        else if (ps2PadGetButtonHold(PAD_SQUARE))
            osk_delete(buf, &cursor);

        if (ps2PadGetButtonPressed(PAD_TRIANGLE))
            osk_insert(buf, max_len, &cursor, ' ');

        if (ps2PadGetButtonPressed(PAD_SELECT))
            layout = (layout + 1) % OSK_LAYOUTS;

        if (ps2PadGetButtonPressed(PAD_CROSS))
        {
            if (row < OSK_ROWS)
                osk_insert(buf, max_len, &cursor, osk_keys[layout][row][col]);

            else switch (col / 2)
            {
            case OSK_KEY_CASE:
                layout = (layout == OSK_LOWER) ? OSK_UPPER : OSK_LOWER;
                break;
            case OSK_KEY_SYMBOLS:
                layout = (layout == OSK_SYMBOLS) ? OSK_LOWER : OSK_SYMBOLS;
                break;
            case OSK_KEY_SPACE:
                osk_insert(buf, max_len, &cursor, ' ');
                break;
            case OSK_KEY_DELETE:
                osk_delete(buf, &cursor);
                break;
            case OSK_KEY_DONE:
                goto done;
            }
        }

        // the selected key may be an empty slot in the new layout
        if (row < OSK_ROWS && !osk_key_char(layout, row, col))
            osk_move(layout, &row, &col, -1, 0);
    }

done:
    strcpy(text, buf);
    return 1;
}
