/* 
	Apollo PS2 main.c
*/

#include <stdio.h>
#include <malloc.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>
#include <kernel.h>
#include <sifrpc.h>
#include <loadfile.h>
#include <libmc.h>
#include <elf-loader.h>
#include <sbv_patches.h>
#include <ps2_cdfs_driver.h>
#include <mini18n.h>
#include <rom0_info.h>

#include "lan_host.h"
#include "saves.h"
#include "ramcache.h"
#include "mx4sio.h"
#include "udpfs_vfs.h"
#include "music.h"
#include "utils.h"
#include "common.h"
#include "ps2pad.h"

//Font
#include "libfont.h"
#include "ttf_render.h"
#include "font_adonais.h"
#include "font-8x16.h"
#include "zfont.h"

//Menus
#include "menu.h"
#include "menu_gui.h"

//Sound
extern const uint8_t _binary_data_inside_ahx_start;
extern const uint8_t _binary_data_inside_ahx_size;

static void *font_ttf = NULL;

#define load_menu_texture(name, type) \
	({ extern const uint8_t _binary_data_##name##_##type##_start; \
		extern const uint8_t _binary_data_##name##_##type##_size; \
		menu_textures[name##_##type##_index].buffer = &_binary_data_##name##_##type##_start; \
		menu_textures[name##_##type##_index].size = (int) &_binary_data_##name##_##type##_size; \
	}); \
		if (!LoadMenuTexture(NULL, name##_##type##_index)) return 0;

// A texture made from another texture's image (e.g. the FTP jar from the Saves DB one)
#define load_menu_texture_as(name, image, type) \
	({ extern const uint8_t _binary_data_##image##_##type##_start; \
		extern const uint8_t _binary_data_##image##_##type##_size; \
		menu_textures[name##_##type##_index].buffer = &_binary_data_##image##_##type##_start; \
		menu_textures[name##_##type##_index].size = (int) &_binary_data_##image##_##type##_size; \
	}); \
		if (!LoadMenuTexture(NULL, name##_##type##_index)) return 0;

void update_usb_path(char *p);
void update_hdd_path(char *p);
void update_vmc_path(char *p);
void update_db_path(char *p);
void update_ftp_path(char *p);

app_config_t apollo_config = {
    .app_name = "APOLLO",
    .app_ver = APOLLO_VERSION,
    .save_db = ONLINE_URL,
    .music = 1,
    .doSort = 1,
    .doAni = 1,
    .dbglog = 0,
    .storage = 0,
    .user_id = 0,
};

int close_app = 0;
int idle_time = 0;                          // Set by readPad

png_texture * menu_textures;                // png_texture array for main menu, initialized in LoadTexture
SDL_Window* window;                         // SDL window
SDL_Renderer* renderer;                     // SDL software renderer
uint32_t* texture_mem;                      // Pointers to texture memory
uint32_t* free_mem;                         // Pointer after last texture


/*
* HDD save list
*/
save_list_t hdd_saves = {
    .icon_id = cat_hdd_png_index,
    .title = "MemCard Saves",
    .list = NULL,
    .path = "",
    .ReadList = &ReadUserList,
    .ReadCodes = &ReadCodes,
    .UpdatePath = &update_hdd_path,
};

/*
* USB save list
*/
save_list_t usb_saves = {
    .icon_id = cat_usb_png_index,
    .title = "External Saves",
    .list = NULL,
    .path = "",
    .ReadList = &ReadUsbList,
    .ReadCodes = &ReadCodes,
    .UpdatePath = &update_usb_path,
};

/*
* PS1 VMC list
*/
save_list_t vmc1_saves = {
    .icon_id = cat_warning_png_index,
    .title = "Virtual MemCard",
    .list = NULL,
    .path = "",
    .ReadList = &ReadVmc1List,
    .ReadCodes = &ReadVmc1Codes,
    .UpdatePath = &update_vmc_path,
};

/*
* PS2 VMC list
*/
save_list_t vmc2_saves = {
    .icon_id = cat_warning_png_index,
    .title = "Virtual MemCard",
    .list = NULL,
    .path = "",
    .ReadList = &ReadVmc2List,
    .ReadCodes = &ReadVmc2Codes,
    .UpdatePath = &update_vmc_path,
};

/*
* Online code list
*/
save_list_t online_saves = {
	.icon_id = cat_db_png_index,
	.title = "Saves Database",
    .list = NULL,
    .path = "",
    .ReadList = &ReadDatabaseList,
    .ReadCodes = &ReadDatabaseSaves,
    .UpdatePath = &update_db_path,
};

/*
* FTP server backup list
*/
save_list_t ftp_saves = {
	.icon_id = cat_db_png_index,
	.title = "FTP Server",
    .list = NULL,
    .path = "",
    .ReadList = &ReadOnlineList,
    .ReadCodes = &ReadDatabaseSaves,
    .UpdatePath = &update_ftp_path,
};

/*
* User Backup code list
*/
save_list_t user_backup = {
    .icon_id = cat_bup_png_index,
    .title = "User Tools",
    .list = NULL,
    .path = "",
    .ReadList = &ReadBackupList,
    .ReadCodes = &ReadBackupCodes,
    .UpdatePath = NULL,
};


static const char* get_menu_help(int id)
{
	static char prompt[256];

	switch (id)
	{
	case MENU_PS1VMC_SAVES:
	case MENU_PS2VMC_SAVES:
	case MENU_USB_SAVES:
	case MENU_MEMCARD_SAVES:
	case MENU_ONLINE_DB:
	case MENU_FTP_SAVES:
		snprintf(prompt, sizeof(prompt), "%c %s    %c %s    %c %s    %c %s", CHAR_BTN_X, _("Select"), CHAR_BTN_O, _("Back"), CHAR_BTN_T, _("Details"), CHAR_BTN_S, _("Refresh"));
		break;

	case MENU_HEX_EDITOR:
		snprintf(prompt, sizeof(prompt), "%c %s  %c %s   %c %s", CHAR_BTN_X, _("Value Up"), CHAR_BTN_S, _("Value Down"), CHAR_BTN_O, _("Exit"));
		break;

	case MENU_CREDITS:
	case MENU_PATCH_VIEW:
	case MENU_SAVE_DETAILS:
		snprintf(prompt, sizeof(prompt), "%c %s", CHAR_BTN_O, _("Back"));
		break;

	case MENU_USER_BACKUP:
		snprintf(prompt, sizeof(prompt), "%c %s    %c %s    %c %s", CHAR_BTN_X, _("Select"), CHAR_BTN_O, _("Back"), CHAR_BTN_S, _("Refresh"));
		break;

	case MENU_SETTINGS:
	case MENU_CODE_OPTIONS:
		snprintf(prompt, sizeof(prompt), "%c %s    %c %s", CHAR_BTN_X, _("Select"), CHAR_BTN_O, _("Back"));
		break;

	case MENU_PATCHES:
		snprintf(prompt, sizeof(prompt), "%c %s    %c %s    %c %s", CHAR_BTN_X, _("Select"), CHAR_BTN_T, _("View Code"), CHAR_BTN_O, _("Back"));
		break;

	default:
		return "";
	}

	return prompt;
}

static int initPad(void)
{
    // Set sampling mode
    if (ps2PadInit() < 0)
    {
        LOG("[ERROR] Failed to open pad!");
        return 0;
    }

    return 1;
}

/*
 * Picks the GS video mode, before the renderer is created (that's when SDL
 * sets it up). Apollo builds with an SDL 2.32.10 patched to read the
 * SDL_HINT_PS2_GS_* hints (patches/sdl2-2.32.10-ps2.patch, a backport
 * of SDL2 commit 7b28fb29bd); the stock 2.32.10 renderer always uses NTSC.
 *
 * The frame stays 640x448 in both modes: on PAL that's a 50 Hz picture with
 * black borders above and below, and no layout changes.
 */
#ifndef SDL_HINT_PS2_GS_MODE
#define SDL_HINT_PS2_GS_MODE	"SDL_PS2_GS_MODE"
#endif

static int isPalConsole(void)
{
	char romname[15];

	// ROMVER is "VVVVRTYYYYMMDD", R = region: 'E' on PAL consoles. Same check
	// gsKit uses (gsKit_check_rom) to pick its default mode.
	GetRomName(romname);
	romname[14] = 0;
	return (romname[4] == 'E');
}

static void setVideoMode(void)
{
	int pal;

	switch (apollo_config.video_mode)
	{
	case VIDEO_MODE_NTSC:
		pal = 0;
		break;

	case VIDEO_MODE_PAL:
		pal = 1;
		break;

	default:
		pal = isPalConsole();
		break;
	}

	// Holding SELECT while Apollo starts switches to the other mode, for when
	// the TV can't show the configured one (the setting stays unchanged)
	for (int i = 0; i < 30; i++)
	{
		ps2PadUpdate();
		if (ps2PadGetConf()->padDataCurrent & PAD_SELECT)
		{
			pal = !pal;
			LOG("SELECT held: switching video mode");
			break;
		}
		usleep(10000);
	}

	LOG("Video mode: %s (setting %d)", pal ? "PAL" : "NTSC", apollo_config.video_mode);
	SDL_SetHint(SDL_HINT_PS2_GS_MODE, pal ? "PAL" : "NTSC");
}

// Used only in initialization. Allocates 64 mb for textures and loads the font
static int LoadTextures_Menu(void)
{
	font_ttf = malloc(size_font_ttf);
	texture_mem = malloc(256 * 8 * 4);
	menu_textures = (png_texture *)calloc(TOTAL_MENU_TEXTURES, sizeof(png_texture));

	if(!texture_mem || !menu_textures || !font_ttf)
		return 0; // fail!

	ResetFont();
	free_mem = (u32 *) AddFontFromBitmapArray((u8 *) data_font_Adonais, (u8 *) texture_mem, 0x20, 0x7e, 32, 31, 1, BIT7_FIRST_PIXEL);
	free_mem = (u32 *) AddFontFromBitmapArray((u8 *) console_font_8x16, (u8 *) free_mem, 0, 0xFF, 8, 16, 1, BIT7_FIRST_PIXEL);

	uncompress(font_ttf, &size_font_ttf, (const Bytef *) zfont, sizeof(zfont));
	if (TTFLoadFont(0, NULL, font_ttf, size_font_ttf) != SUCCESS)
		return 0;

	// Optional font with more characters (e.g. NotoSansJP) on USB, used
	// before the BIOS font for anything the Latin font doesn't have. Not read
	// from disc: FreeType loads glyphs with small scattered reads, and each
	// new glyph would cost a disc seek (~125 ms in PCSX2)
	if (TTFLoadFont(1, APOLLO_DATA_PATH "FONT.OTF", NULL, 0) == SUCCESS)
		LOG("Loaded " APOLLO_DATA_PATH "FONT.OTF");
	else
		LOG("No FONT.OTF: Japanese text uses the BIOS font (rom0:KROM)");

	free_mem = (u32*) init_ttf_table((u8*) free_mem);
	set_ttf_window(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, WIN_SKIP_LF);

	//Init Main Menu textures
	load_menu_texture(bgimg, png);
	load_menu_texture(cheat, png);
	load_menu_texture(leon_luna, png);

	load_menu_texture(circle_loading_bg, png);
	load_menu_texture(circle_loading_seek, png);
	load_menu_texture(edit_shadow, png);

	load_menu_texture(footer_ico_circle, png);
	load_menu_texture(footer_ico_cross, png);
	load_menu_texture(footer_ico_square, png);
	load_menu_texture(footer_ico_triangle, png);
	load_menu_texture(header_dot, png);
	load_menu_texture(header_line, png);

	load_menu_texture(mark_arrow, png);
	load_menu_texture(mark_line, png);
	load_menu_texture(opt_off, png);
	load_menu_texture(opt_on, png);
	load_menu_texture(scroll_bg, png);
	load_menu_texture(scroll_lock, png);
	load_menu_texture(help, png);
	load_menu_texture(buk_scr, png);
	load_menu_texture(cat_about, png);
	load_menu_texture(cat_cheats, png);
	load_menu_texture(cat_opt, png);
	load_menu_texture(cat_usb, png);
	load_menu_texture(cat_bup, png);
	load_menu_texture(cat_db, png);
	load_menu_texture(cat_hdd, png);
	load_menu_texture(cat_sav, png);
	load_menu_texture(cat_warning, png);
	load_menu_texture(column_1, png);
	load_menu_texture(column_2, png);
	load_menu_texture(column_3, png);
	load_menu_texture(column_4, png);
	load_menu_texture(column_5, png);
	load_menu_texture(column_6, png);
	load_menu_texture(column_7, png);
	load_menu_texture(jar_about, png);
	load_menu_texture(jar_about_hover, png);
	load_menu_texture(jar_bup, png);
	load_menu_texture(jar_bup_hover, png);
	load_menu_texture(jar_db, png);
	load_menu_texture(jar_db_hover, png);
	load_menu_texture_as(jar_ftp, jar_db, png);
	load_menu_texture_as(jar_ftp_hover, jar_db_hover, png);
	load_menu_texture(jar_hdd, png);
	load_menu_texture(jar_hdd_hover, png);
	load_menu_texture(jar_opt, png);
	load_menu_texture(jar_opt_hover, png);
	load_menu_texture(jar_usb, png);
	load_menu_texture(jar_usb_hover, png);
	load_menu_texture(logo, png);
	load_menu_texture(logo_text, png);
	load_menu_texture(tag_lock, png);
	load_menu_texture(tag_own, png);
	load_menu_texture(tag_pack, png);
	load_menu_texture(tag_ps1, png);
	load_menu_texture(tag_ps2, png);
	load_menu_texture(tag_vmc, png);
	load_menu_texture(tag_warning, png);
	load_menu_texture(tag_zip, png);
	load_menu_texture(tag_net, png);
	load_menu_texture(tag_apply, png);
	load_menu_texture(tag_transfer, png);

	load_menu_texture(trp_sync, png);
	load_menu_texture(trp_gold, png);

	menu_textures[icon_png_file_index].texture = NULL;

	u32 tBytes = free_mem - texture_mem;
	LOG("LoadTextures_Menu() :: Allocated %db (%.02fkb, %.02fmb) for textures", tBytes, tBytes / (float)1024, tBytes / (float)(1024 * 1024));
	return 1;
}

static void LoadSounds(void)
{
	// AHX song decoded on the EE, played through SDL audio (music.c)
	if (!music_init(&_binary_data_inside_ahx_start, (int) &_binary_data_inside_ahx_size))
		LOG("[ERROR] Failed to start background music");
}

// The External Saves source picked this session, when the setting is
// Auto-detect: an index into Settings' list (-1: none)
static int usb_pick = -1;

static int usb_source(void)
{
	return (apollo_config.storage != STORAGE_AUTO) ? apollo_config.storage : usb_pick;
}

// The External Saves source folder ("mass:/"), NULL if there's none yet
const char* usb_source_name(void)
{
	return (usb_source() > 0) ? menu_options[3].options[usb_source()] : NULL;
}

// Forget the source picked this session (Settings changed it)
void reset_usb_source(void)
{
	usb_pick = -1;
}

/*
 * External Saves is opened with no list loaded (the first time, or after
 * Settings changed the source), or refreshed. A source set in Settings is
 * read as it is; with Auto-detect, every source is offered, and the one picked
 * is read (update_usb_path). They aren't looked for first: the MX4SIO driver
 * takes Memory Card slot 2 for good, and UDPFS brings the network up and
 * searches for the server, so that's only done for the one picked. Returns 0
 * if the user cancelled.
 */
int select_usb_source(void)
{
	static const struct {
		const char* dev;
		const char* label;
	} ext_dev[] = {
		{ USB_PATH,    _i18n("USB Storage (mass:/)") },
		{ HOST_PATH,   _i18n("Host (host:/)") },
		{ DISC_PATH,   _i18n("Apollo Disc (cdfs:/)") },
		{ MX4SIO_PATH, _i18n("MX4SIO SD card (mx4sio:/)") },
		{ UDPFS_PATH,  _i18n("UDPFS server (udpfs:/)") },
	};
	const char* labels[countof(ext_dev) + 1];
	int sel;

	if (apollo_config.storage != STORAGE_AUTO)
		return 1;

	for (int i = 0; i < countof(ext_dev); i++)
		labels[i] = _(ext_dev[i].label);
	labels[countof(ext_dev)] = NULL;

	if ((sel = show_multi_dialog(labels, _("External Saves Source"))) < 0)
		return 0;

	// the source's index in Settings' list
	for (usb_pick = 1; menu_options[3].options[usb_pick]; usb_pick++)
		if (strcmp(menu_options[3].options[usb_pick], ext_dev[sel].dev) == 0)
			break;

	return 1;
}

void update_usb_path(char* path)
{
	path[0] = 0;
	if (!usb_source_name())
		return;

	sprintf(path, "%s", usb_source_name());

	// the SD card is one of the "massN:" units
	if (strcmp(path, MX4SIO_PATH) == 0 && !mx4sio_get_path(path, sizeof(((save_list_t*)0)->path)))
	{
		path[0] = 0;
		return;
	}

	// the UDPFS server: brings the network up and looks for it (once)
	if (strcmp(path, UDPFS_PATH) == 0 && !udpfs_vfs_connect())
	{
		show_message("%s\n%s", _("UDPFS server not found."), _("Check the network and UDPFSCONFIG.DAT"));
		path[0] = 0;
		return;
	}

	if (dir_exists(path) == SUCCESS)
		return;

	path[0] = 0;
}

void update_hdd_path(char* path)
{
	int sel;
	const char* memcard_opt[] = {_("Memory Card 1"), _("Memory Card 2"), NULL};

	path[0] = 0;
	if (dir_exists(MC0_PATH) == SUCCESS && dir_exists(MC1_PATH) == SUCCESS)
	{
		if ((sel = show_multi_dialog(memcard_opt, _("Select Memory Card"))) < 0)
			return;

		strcpy(path, sel ? MC1_PATH : MC0_PATH);
		return;
	}
	else if (dir_exists(MC0_PATH) == SUCCESS)
		strcpy(path, MC0_PATH);

	else if (dir_exists(MC1_PATH) == SUCCESS)
		strcpy(path, MC1_PATH);
}

void update_vmc_path(char* path)
{
	if (file_exists(path) == SUCCESS)
		return;

	path[0] = 0;
}

// A local save database: APOLLO/PS1/games.txt or APOLLO/PS2/games.txt on that device
static int has_local_db(const char* dev)
{
	char path[64];

	snprintf(path, sizeof(path), "%s" APOLLO_PATH "PS2/games.txt", dev);
	if (file_exists(path) == SUCCESS)
		return 1;

	snprintf(path, sizeof(path), "%s" APOLLO_PATH "PS1/games.txt", dev);
	return (file_exists(path) == SUCCESS);
}

/*
 * Save database source: the online database is always offered (the network is
 * only brought up when it's picked), local ones when their games.txt is found.
 * With more than one, the user picks; cancelling leaves the path empty.
 */
void update_db_path(char* path)
{
	static const struct {
		const char* dev;
		const char* label;
	} local_db[] = {
		{ DISC_PATH, _i18n("Apollo Disc (cdfs:/)") },
		{ USB_PATH,  _i18n("USB Storage (mass:/)") },
		{ HOST_PATH, _i18n("Host (host:/)") },
	};
	const char* labels[countof(local_db) + 2];
	const char* paths[countof(local_db) + 1];
	int count = 0, sel;

	// connected to a LAN host ("LAN Save Sharing: Connect to a host"): no need to ask
	if (lan_db_url[0])
	{
		strcpy(path, lan_db_url);
		return;
	}

	for (int i = 0; i < countof(local_db); i++)
	{
		if (!has_local_db(local_db[i].dev))
			continue;

		labels[count] = _(local_db[i].label);
		paths[count++] = local_db[i].dev;
	}

	labels[count] = _("Online Database");
	paths[count++] = NULL;
	labels[count] = NULL;

	path[0] = 0;
	sel = (count > 1) ? show_multi_dialog(labels, _("Select Save Database")) : 0;
	if (sel < 0)
		return;

	if (paths[sel])
		sprintf(path, "%s" APOLLO_PATH, paths[sel]);
	else
		strcpy(path, apollo_config.save_db);

	LOG("Save database: %s", path);
}

// The FTP backup list: empty (no list) if no server is set
void update_ftp_path(char* path)
{
	path[0] = 0;
	if (apollo_config.ftp_url[0])
		snprintf(path, 256, "%s" FTP_USER_FOLDER, apollo_config.ftp_url);  // save_list_t.path
}

// data/langs/lang_xx.po, zipped at build time (see CMakeLists.txt)
extern const uint8_t _binary_langs_zip_start;
extern const uint8_t _binary_langs_zip_size;

// Loads the translation for the console's language: lang_xx.po from the app data folder on USB if there's one there
// (e.g. to try out a translation), or else the one built into the app.
// mini18n reads it from a file, so the built-in one is written to the cache
// folder (kept in RAM without USB storage) and deleted once loaded.
static void initLocalization(void)
{
	char path[256];
	uint8_t* data;
	size_t size;
	const char* lang = get_language_code(get_system_language());

	snprintf(path, sizeof(path), APOLLO_DATA_PATH "lang_%s.po", lang);
	if (file_exists(path) == SUCCESS && mini18n_set_locale(path) == SUCCESS)
		LOG("Language '%s': loaded %s", lang, path);

	else if ((data = read_zip_buffer_file(&_binary_langs_zip_start, (size_t)(uintptr_t) &_binary_langs_zip_size, strrchr(path, '/') + 1, &size)) != NULL)
	{
		strcpy(path, APOLLO_LOCAL_CACHE "lang.po");
		if (write_buffer(path, data, size) == SUCCESS && mini18n_set_locale(path) == SUCCESS)
			LOG("Language '%s': loaded the built-in translation", lang);
		else
			LOG("Language '%s': can't load the built-in translation", lang);

		unlink_secure(path);
		free(data);
	}
	else
		LOG("Language '%s': no translation, using English", lang);

	hdd_saves.title = (char*) _("MemCard Saves");
	usb_saves.title = (char*) _("External Saves");
	vmc1_saves.title = (char*) _("Virtual MemCard");
	vmc2_saves.title = (char*) _("Virtual MemCard");
	online_saves.title = (char*) _("Saves Database");
	ftp_saves.title = (char*) _("FTP Server");
	user_backup.title = (char*) _("User Tools");
	translate_settings();
}

static void registerSpecialChars(void)
{
	// Register save tags
	RegisterSpecialCharacter(CHAR_TAG_PS1, 0, 1.5, &menu_textures[tag_ps1_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_PS2, 0, 1.5, &menu_textures[tag_ps2_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_VMC, 0, 1.0, &menu_textures[tag_vmc_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_PACK, 0, 0.8, &menu_textures[tag_pack_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_LOCKED, 0, 1.3, &menu_textures[tag_lock_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_OWNER, 0, 1.3, &menu_textures[tag_own_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_WARNING, 0, 1.3, &menu_textures[tag_warning_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_APPLY, 2, 1.0, &menu_textures[tag_apply_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_ZIP, 0, 1.0, &menu_textures[tag_zip_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_NET, 0, 1.0, &menu_textures[tag_net_png_index]);
	RegisterSpecialCharacter(CHAR_TAG_TRANSFER, 0, 1.0, &menu_textures[tag_transfer_png_index]);

	// Register button icons
	RegisterSpecialCharacter(CHAR_BTN_X, 0, 1.2, &menu_textures[footer_ico_cross_png_index]);
	RegisterSpecialCharacter(CHAR_BTN_S, 0, 1.2, &menu_textures[footer_ico_square_png_index]);
	RegisterSpecialCharacter(CHAR_BTN_T, 0, 1.2, &menu_textures[footer_ico_triangle_png_index]);
	RegisterSpecialCharacter(CHAR_BTN_O, 0, 1.2, &menu_textures[footer_ico_circle_png_index]);

	// Register trophy icons
	RegisterSpecialCharacter(CHAR_TRP_GOLD, 2, 0.9f, &menu_textures[trp_gold_png_index]);
	RegisterSpecialCharacter(CHAR_TRP_SYNC, 0, 1.2f, &menu_textures[trp_sync_png_index]);
}

static void check_boot(const char* bootpath)
{
	if (file_exists(bootpath) == SUCCESS)
	{
		LOG("Launching BOOT.ELF from %s", bootpath);
		LoadELFFromFile(bootpath, 0, NULL);
	}
}

static void terminate(void)
{
	char bootpath[28] = "mc0:/BADATA-SYSTEM/BOOT.ELF";
	char region[4] = {'A', 'E', 'I', 'C'};

	LOG("Exiting...");
	mini18n_close();

	sbv_patch_disable_prefix_check();

	for (int i = 0; i < 4; i++)
	{
		bootpath[6] = region[i];
		check_boot(bootpath);
	}

	check_boot("mc0:/BOOT/BOOT.ELF");
	check_boot("mc1:/BOOT/BOOT.ELF");
	check_boot("mc0:/MATRIXTEAM/MANAGER.ELF");
	check_boot("mass:/BOOT/BOOT.ELF");
}

static int initInternal(void)
{
	// load common modules
	int ret;

	// Initialise
	SifInitRpc(0);

	if(mcInit(MC_TYPE_XMC) < 0) {
		LOG("Failed to initialise memcard server!");
		return(0);
	}

	// SDL's startup loads the memcard/USB/fileXio drivers but not CDFS, which
	// "cdfs:/" (an Apollo disc with the saves database and patches) needs.
	// Without a disc in the drive, cdfs access just fails right away.
	if ((ret = init_cdfs_driver()) != CDFS_INIT_STATUS_IRX_OK)
		LOG("Failed to load CDFS driver (%d)", ret);

	return 1;
}

/*
	Program start
*/
int main(int argc, char *argv[])
{
#ifdef APOLLO_ENABLE_LOGGING
	// Frame tracking info for debugging
	uint32_t lastFrameTicks  = 0;
	uint32_t startFrameTicks = 0;
	uint32_t deltaFrameTicks = 0;

	dbglogger_init_mode(TTY_LOGGER, NULL, 0);
#endif

	// The main thread starts at priority 1, above SDL's audio thread, which
	// then only gets to run (and feed the music) while the main thread sleeps:
	// any long operation - card dumps, imports, zip extraction - silenced it.
	// Run below it, so the audio thread preempts the main loop when it's due.
	// And below the network threads too (TCP/IP and NETMAN, 86-89): a busy
	// main loop (a long save list draws slower than the vsync, so it never
	// waits) otherwise starves them while the network is up, received frames
	// pile up, and after a few minutes the console hangs.
	ChangeThreadPriority(GetThreadId(), 100);

	// Initialize SDL functions
	LOG("Initializing SDL");
	if (SDL_Init(SDL_INIT_VIDEO) != SUCCESS)
	{
		LOG("Failed to initialize SDL: %s", SDL_GetError());
		return (-1);
	}

	initInternal();
	http_init();
	initPad();

	// Load application settings from the launch folder (the video mode is needed before the renderer)
	set_settings_path((argc > 0) ? argv[0] : NULL);
	load_app_settings(&apollo_config);
	log_startup();
	setVideoMode();

	// Create a window context
	LOG("Creating a window");
	window = SDL_CreateWindow("main", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, SCREEN_WIDTH, SCREEN_HEIGHT, SDL_WINDOW_FULLSCREEN);
	if (!window) {
		LOG("SDL_CreateWindow: %s", SDL_GetError());
		return (-1);
	}

	// Create a renderer (OpenGL ES2)
	renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
	if (!renderer) {
		LOG("SDL_CreateRenderer: %s", SDL_GetError());
		return (-1);
	}

	mkdirs(APOLLO_DATA_PATH);

	// No USB storage for the cache folder: keep cached files in RAM instead
	if (mkdirs(APOLLO_LOCAL_CACHE) != SUCCESS)
		ramcache_enable();

	// Load texture
	if (!LoadTextures_Menu())
	{
		LOG("Failed to load menu textures!");
		return (-1);
	}
	registerSpecialChars();
	initMenuOptions();
	LoadSounds();

	initLocalization();

	// Unpack application data on first run
	if (file_exists(APOLLO_LOCAL_CACHE "appdata.zip") == SUCCESS)
	{
//		clean_directory(APOLLO_DATA_PATH);
		if (extract_zip(APOLLO_LOCAL_CACHE "appdata.zip", APOLLO_DATA_PATH))
			show_message(_("Successfully installed local application data"));

		unlink_secure(APOLLO_LOCAL_CACHE "appdata.zip");
	}

	// dedicated to Luna ~ in loving memory (2011 - 2023)
	// Splash screen logo (fade-in)
	drawSplashLogo(1);
	sleep(2);
 
	// Setup font
	SetExtraSpace(-10);
	SetCurrentFont(font_adonais_regular);

	// Splash screen logo (fade-out)
	drawSplashLogo(-1);
	SDL_DestroyTexture(menu_textures[buk_scr_png_index].texture);

	// Start BGM audio thread
	music_callback(!apollo_config.music);
	Draw_MainMenu_Ani();

	while (!close_app)
	{
#ifdef APOLLO_ENABLE_LOGGING
        startFrameTicks = SDL_GetTicks();
        deltaFrameTicks = startFrameTicks - lastFrameTicks;
        lastFrameTicks  = startFrameTicks;
#endif
		// Clear the canvas
		SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0x80);
		SDL_RenderClear(renderer);

		ps2PadUpdate();
		drawScene();

		//Draw help
		if (menu_id)
		{
			u8 alpha = 0xFF;
			if (ps2PadGetConf()->idle > 0x100)
			{
				int dec = (ps2PadGetConf()->idle - 0x100) * 4;
				alpha = (dec > 0xFF) ? 0 : (alpha - dec);
			}
			
			SetFontSize(APP_FONT_SIZE_DESCRIPTION);
			SetCurrentFont(font_adonais_regular);
			SetFontAlign(FONT_ALIGN_SCREEN_CENTER);
			SetFontColor(APP_FONT_COLOR | alpha, 0);
			DrawString(0, SCREEN_HEIGHT - 40, get_menu_help(menu_id));
			SetFontAlign(FONT_ALIGN_LEFT);
		}

#ifdef APOLLO_ENABLE_LOGGING
		// Calculate FPS and ms/frame
		SetFontColor(APP_FONT_COLOR | 0xFF, 0);
		DrawFormatString(50, 400, "FPS: %d", (1000 / deltaFrameTicks));
#endif
		// Propagate the updated window to the screen
		SDL_RenderPresent(renderer);
	}

	drawEndLogo();

	// Cleanup resources
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	// Stop all SDL sub-systems
	music_end();
	SDL_Quit();
	http_end();
	ps2PadFinish();
	terminate();

	return 0;
}
