#include <unistd.h>
#include <string.h>

#include "lan_host.h"
#include "saves.h"
#include "menu.h"
#include "menu_gui.h"
#include "libfont.h"
#include "ttf_render.h"
#include "ps2pad.h"
#include "common.h"
#include "utils.h"
#include "ps1card.h"

extern save_list_t hdd_saves;
extern save_list_t usb_saves;
extern save_list_t vmc1_saves;
extern save_list_t vmc2_saves;
extern save_list_t online_saves;
extern save_list_t ftp_saves;
extern save_list_t user_backup;

extern int close_app;

int menu_options_maxopt = 0;
int * menu_options_maxsel;

int menu_id = 0;												// Menu currently in
int menu_sel = 0;												// Index of selected item (use varies per menu)
int menu_old_sel[TOTAL_MENU_IDS] = { 0 };						// Previous menu_sel for each menu
int last_menu_id[TOTAL_MENU_IDS] = { 0 };						// Last menu id called (for returning)

save_entry_t* selected_entry;
code_entry_t* selected_centry;
int option_index = 0;
static hexedit_data_t hex_data;

void mcio_vmcFinish(void);

void initMenuOptions(void)
{
	menu_options_maxopt = 0;
	while (menu_options[menu_options_maxopt].name)
		menu_options_maxopt++;
	
	menu_options_maxsel = (int *)calloc(menu_options_maxopt, sizeof(int));
	
	for (int i = 0; i < menu_options_maxopt; i++)
	{
		if (menu_options[i].type == APP_OPTION_LIST)
		{
			while (menu_options[i].options[menu_options_maxsel[i]])
				menu_options_maxsel[i]++;
		}
	}
}

static void LoadFileTexture(const char* fname, int idx)
{
	LOG("Loading '%s'", fname);
	if (menu_textures[idx].texture)
		SDL_DestroyTexture(menu_textures[idx].texture);

	menu_textures[idx].texture = NULL;
	menu_textures[idx].size = LoadMenuTexture(fname, idx);
}

static void sortUserSaves(save_list_t* save_list)
{
	if (apollo_config.doSort == SORT_BY_NAME)
		list_bubbleSort(save_list->list, &sortSaveList_Compare);
	else if (apollo_config.doSort == SORT_BY_TITLE_ID)
		list_bubbleSort(save_list->list, &sortSaveList_Compare_TitleID);
	else if (apollo_config.doSort == SORT_BY_TYPE)
		list_bubbleSort(save_list->list, &sortSaveList_Compare_Type);
}

// update_path: 0 keeps the current path (e.g. the memory card being browsed)
// instead of asking for it again
static int LoadUserSaves(save_list_t* save_list, int update_path)
{
	if (save_list->list)
	{
		UnloadGameList(save_list->list);
		save_list->list = NULL;
	}

	if (update_path && save_list->UpdatePath)
		save_list->UpdatePath(save_list->path);

	init_loading_screen("Loading saves...");

	save_list->list = save_list->ReadList(save_list->path);
	sortUserSaves(save_list);

    stop_loading_screen();

	if (!save_list->list)
	{
		show_message(_("No save-games found"));
		return 0;
	}

	return list_count(save_list->list);
}

static int ReloadUserSaves(save_list_t* save_list)
{
	return LoadUserSaves(save_list, 1);
}

// Width of the details text: from where DrawCodes() starts a line
// (Draw_CheatsMenu_View) to the scroll bar
#define DETAILS_TEXT_WIDTH		((SCREEN_WIDTH - 30) - (MENU_SPLIT_OFF + MENU_ICON_OFF + 20) - 10)

// Breaks the details text into lines that fit the screen (frees the original)
static char* fit_details_text(char* text)
{
	char* wrapped;

	if (!text)
		return NULL;

	SetFontSize(APP_FONT_SIZE_SELECTION);   // as DrawCodes() draws it
	wrapped = wrap_text(text, DETAILS_TEXT_WIDTH);
	free(text);

	return wrapped;
}

static code_entry_t* LoadRawPatch(void)
{
	char patchPath[256];
	code_entry_t* centry = calloc(1, sizeof(code_entry_t));

	centry->name = strdup(selected_entry->title_id);
	centry->codes = fit_details_text(readSavePatch(selected_entry->title_id, patchPath, sizeof(patchPath)));

	return centry;
}

static code_entry_t* LoadSaveDetails(void)
{
	code_entry_t* centry = calloc(1, sizeof(code_entry_t));
	centry->name = strdup(selected_entry->title_id);

	if (!get_save_details(selected_entry, &centry->codes))
		asprintf(&centry->codes, "%s (%s)", _("Error getting details"), selected_entry->name);

	LOG("%s", centry->codes);
	centry->codes = fit_details_text(centry->codes);
	return (centry);
}

// A save from the saves database (online or offline): its full description,
// which the code list can only show cut short
static code_entry_t* LoadOnlineSaveDetails(void)
{
	code_entry_t* centry = calloc(1, sizeof(code_entry_t));
	char* text;
	char url[256];

	centry->name = strdup(selected_entry->title_id);
	asprintf(&text, "%s: %s\n%s: %s\n%s: %s\n%s%s\n----- %s -----\n%s\n",
		_("Game"), selected_entry->name, _("Title ID"), selected_entry->title_id, _("File"), selected_centry->file,
		url_to_display(selected_entry->path, url, sizeof(url)), selected_centry->file, _("Details"), selected_centry->name + 2);    // name: icon + ' ' + description

	centry->codes = fit_details_text(text);
	return centry;
}

static void SetMenu(int id)
{
	switch (menu_id) //Leaving menu
	{
		case MENU_PS1VMC_SAVES:
			if (id == MENU_MAIN_SCREEN)
			{
				UnloadGameList(vmc1_saves.list);
				vmc1_saves.list = NULL;
			}
			break;

		case MENU_PS2VMC_SAVES:
			if (id == MENU_MAIN_SCREEN)
			{
				LOG("Saving VMC changes...");
				UnloadGameList(vmc2_saves.list);
				vmc2_saves.list = NULL;
				mcio_vmcFinish();
			}

		case MENU_MAIN_SCREEN: //Main Menu
		case MENU_USB_SAVES: //USB Saves Menu
		case MENU_ONLINE_DB: //Cheats Online Menu
			// leaving a LAN host: the next visit asks for the database again
			if (lan_db_url[0] && id == MENU_MAIN_SCREEN)
			{
				lan_db_url[0] = 0;
				UnloadGameList(online_saves.list);
				online_saves.list = NULL;
			}
			menu_textures[icon_png_file_index].size = 0;
			break;

		case MENU_FTP_SAVES: //FTP Server Menu
		case MENU_USER_BACKUP: //Backup Menu
			menu_textures[icon_png_file_index].size = 0;
			break;

		case MENU_MEMCARD_SAVES: //HHD Saves Menu
			// Back to the main menu: drop the list, so coming back asks again
			// which Memory Card to manage
			if (id == MENU_MAIN_SCREEN)
			{
				UnloadGameList(hdd_saves.list);
				hdd_saves.list = NULL;
			}
			menu_textures[icon_png_file_index].size = 0;
			break;

		case MENU_SETTINGS: //Options Menu
		case MENU_CREDITS: //About Menu
			break;

		case MENU_PATCHES: //Cheat Selection Menu
			// The patch menu's own screens (code options, hex editor, details)
			// come back to it: keep the flag until we leave to the save list
			if (selected_entry->flags & SAVE_FLAG_UPDATED &&
				id != MENU_PATCH_VIEW && id != MENU_CODE_OPTIONS && id != MENU_SAVE_DETAILS && id != MENU_HEX_EDITOR)
			{
				// Clear the flag first: reloading the list below frees every
				// entry, selected_entry included, and writing to it afterwards
				// corrupts whatever the new list allocated in its place.
				selected_entry->flags ^= SAVE_FLAG_UPDATED;

				// Same list, same path: don't ask for the memory card again.
				// If it can't be read anymore, the list is gone (and
				// selected_entry with it): go back to the main menu
				int ok = 1;
				switch (id)
				{
				case MENU_PS2VMC_SAVES:
					mcio_vmcFinish();
					ok = LoadUserSaves(&vmc2_saves, 0);
					break;
				
				case MENU_PS1VMC_SAVES:
					saveMemoryCard(vmc1_saves.path, 0, 0);
					ok = LoadUserSaves(&vmc1_saves, 0);
					break;

				case MENU_MEMCARD_SAVES:
					ok = LoadUserSaves(&hdd_saves, 0);
					break;

				case MENU_USB_SAVES:
					ok = LoadUserSaves(&usb_saves, 0);
					break;
				}

				if (!ok)
					id = MENU_MAIN_SCREEN;
			}
			break;

		case MENU_SAVE_DETAILS:
			if (apollo_config.doAni)
				Draw_CheatsMenu_View_Ani_Exit();

			if (selected_centry->name)
				free(selected_centry->name);
			if (selected_centry->codes)
				free(selected_centry->codes);
			free(selected_centry);
			break;

		case MENU_PATCH_VIEW: //Cheat View Menu
			if (apollo_config.doAni)
				Draw_CheatsMenu_View_Ani_Exit();
			break;

		case MENU_CODE_OPTIONS: //Cheat Option Menu
			if (apollo_config.doAni)
				Draw_CheatsMenu_Options_Ani_Exit();
			break;

		case MENU_HEX_EDITOR: //Hex Editor Menu
			//(hack) restore patch menu prev-id
			last_menu_id[MENU_PATCHES] = last_menu_id[MENU_HEX_EDITOR];
			last_menu_id[menu_id] = id;
			break;
	}
	
	switch (id) //going to menu
	{
		case MENU_MAIN_SCREEN: //Main Menu
			if (apollo_config.doAni || menu_id == MENU_MAIN_SCREEN) //if load animation
				Draw_MainMenu_Ani();
			break;

		case MENU_PS1VMC_SAVES: //PS1 VMC Menu
			if (!vmc1_saves.list && !ReloadUserSaves(&vmc1_saves))
				return;

			if (apollo_config.doAni)
				Draw_UserCheatsMenu_Ani(&vmc1_saves);
			break;

		case MENU_PS2VMC_SAVES: //PS2 VMC Menu
			if (!vmc2_saves.list && !ReloadUserSaves(&vmc2_saves))
				return;

			if (apollo_config.doAni)
				Draw_UserCheatsMenu_Ani(&vmc2_saves);
			break;

		case MENU_USB_SAVES: //USB saves Menu
			// no list yet: with Auto-detect, pick the source first
			if (!usb_saves.list && !select_usb_source())
				return;

			if (!usb_saves.list && !ReloadUserSaves(&usb_saves))
				return;
			
			if (apollo_config.doAni)
				Draw_UserCheatsMenu_Ani(&usb_saves);
			break;

		case MENU_MEMCARD_SAVES: //HDD saves Menu
			if (!hdd_saves.list && !ReloadUserSaves(&hdd_saves))
				return;

			if (apollo_config.doAni)
				Draw_UserCheatsMenu_Ani(&hdd_saves);
			break;

		case MENU_ONLINE_DB: //Cheats Online Menu
			// The network is brought up by the first download, if the database is online
			if (!online_saves.list && !ReloadUserSaves(&online_saves))
				return;

			if (apollo_config.doAni)
				Draw_UserCheatsMenu_Ani(&online_saves);
			break;

		case MENU_FTP_SAVES: //FTP Server Menu
			if (!apollo_config.ftp_url[0])
			{
				show_message("%s\n\n%s", _("No FTP Server URL set"), _("Set it in Settings > Set FTP Server URL"));
				return;
			}

			// from the main menu: always the server's current backups
			if (ftp_saves.list && menu_id == MENU_MAIN_SCREEN)
			{
				UnloadGameList(ftp_saves.list);
				ftp_saves.list = NULL;
			}

			if (!ftp_saves.list && !ReloadUserSaves(&ftp_saves))
				return;

			if (apollo_config.doAni)
				Draw_UserCheatsMenu_Ani(&ftp_saves);
			break;

		case MENU_CREDITS: //About Menu
			if (apollo_config.doAni)
				Draw_AboutMenu_Ani();
			break;

		case MENU_SETTINGS: //Options Menu
			if (apollo_config.doAni)
				Draw_OptionsMenu_Ani();
			break;

		case MENU_USER_BACKUP: //User Backup Menu
			if (!user_backup.list && !ReloadUserSaves(&user_backup))
				return;

			if (apollo_config.doAni)
				Draw_UserCheatsMenu_Ani(&user_backup);
			break;

		case MENU_PATCHES: //Cheat Selection Menu
			//if entering from game list, don't keep index, otherwise keep
			if (menu_id == MENU_USB_SAVES || menu_id == MENU_MEMCARD_SAVES || menu_id == MENU_ONLINE_DB || 
				menu_id == MENU_FTP_SAVES || menu_id == MENU_PS2VMC_SAVES || menu_id == MENU_PS1VMC_SAVES)
				menu_old_sel[MENU_PATCHES] = 0;

			char iconfile[256] = {0};

			menu_textures[icon_png_file_index].size = 0;
			if (selected_entry->flags & (SAVE_FLAG_ONLINE | SAVE_FLAG_OFFLINE))
			{
				// Online database icons are downloaded to the cache once
				if (selected_entry->flags & SAVE_FLAG_ONLINE)
				{
					// FTP backups keep their own copy: the user's server, not the database
					snprintf(iconfile, sizeof(iconfile), APOLLO_LOCAL_CACHE "%s%s.PNG",
						(selected_entry->flags & SAVE_FLAG_FTP) ? "FTP_" : "", selected_entry->title_id);
					if (file_exists(iconfile) != SUCCESS)
						http_download(selected_entry->path, "icon0.png", iconfile, 1);
				}
				else
					snprintf(iconfile, sizeof(iconfile), "%sicon0.png", selected_entry->path);

				// no icon if the download failed
				if (file_exists(iconfile) == SUCCESS)
					LoadFileTexture(iconfile, icon_png_file_index);
				menu_textures[icon_png_file_index].width = (selected_entry->flags & SAVE_FLAG_PS1) ? 64 : 128;
				menu_textures[icon_png_file_index].height = (selected_entry->flags & SAVE_FLAG_PS1) ? 64 : 128;
			}
			else if (selected_entry->flags & SAVE_FLAG_VMC && selected_entry->type == FILE_TYPE_PS2)
			{
				LoadRawIconTexture(128, 128, loadVmcIcon(selected_entry->dir_name, selected_entry->icon));
			}
			else if (selected_entry->flags & SAVE_FLAG_PS1 && selected_entry->type == FILE_TYPE_PS1)
			{
				uint8_t hdr[0x100];

				if (selected_entry->flags & SAVE_FLAG_VMC)
					// a save on the loaded PS1 memory card image: its slot
					LoadRawIconTexture(16, 16, getIconRGBA(selected_entry->icon[0], 0));
				else
				{
					// a save file (PS1 card, USB): its own "SC" header
					snprintf(iconfile, sizeof(iconfile), "%s%s", selected_entry->path, selected_entry->dir_name);
					LoadRawIconTexture(16, 16, (read_file(iconfile, hdr, sizeof(hdr)) == 0) ? decodeIconRGBA(hdr, 0) : NULL);
				}
				menu_textures[icon_png_file_index].width = 64;
				menu_textures[icon_png_file_index].height = 64;
			}
			else if ((selected_entry->flags & SAVE_FLAG_PS2) && selected_entry->icon)
			{
				snprintf(iconfile, sizeof(iconfile), "%s%s", selected_entry->path, selected_entry->icon);
				LoadIconTexture(iconfile);
			}

			if (apollo_config.doAni && menu_id != MENU_PATCH_VIEW && menu_id != MENU_CODE_OPTIONS)
				Draw_CheatsMenu_Selection_Ani();
			break;

		case MENU_PATCH_VIEW: //Cheat View Menu
			menu_old_sel[MENU_PATCH_VIEW] = 0;
			if (apollo_config.doAni)
				Draw_CheatsMenu_View_Ani(_("Patch view"));
			break;

		case MENU_SAVE_DETAILS: //Save Detail View Menu
			if (apollo_config.doAni)
				Draw_CheatsMenu_View_Ani(selected_entry->name);
			break;

		case MENU_CODE_OPTIONS: //Cheat Option Menu
			menu_old_sel[MENU_CODE_OPTIONS] = 0;
			if (apollo_config.doAni)
				Draw_CheatsMenu_Options_Ani();
			break;

		case MENU_HEX_EDITOR: //Hex Editor Menu
			//(hack) save patch menu prev-id
			last_menu_id[MENU_HEX_EDITOR] = last_menu_id[MENU_PATCHES];
			last_menu_id[menu_id] = id;

			if (apollo_config.doAni)
				Draw_HexEditor_Ani(&hex_data);
			break;
	}
	
	menu_old_sel[menu_id] = menu_sel;
	if (last_menu_id[menu_id] != id)
		last_menu_id[id] = menu_id;
	menu_id = id;
	
	menu_sel = menu_old_sel[menu_id];
}

static void move_selection_back(int game_count, int steps)
{
	menu_sel -= steps;
	if ((menu_sel == -1) && (steps == 1))
		menu_sel = game_count - 1;
	else if (menu_sel < 0)
		menu_sel = 0;
}

static void move_selection_fwd(int game_count, int steps)
{
	menu_sel += steps;
	if ((menu_sel == game_count) && (steps == 1))
		menu_sel = 0;
	else if (menu_sel >= game_count)
		menu_sel = game_count - 1;
}

static int updatePadSelection(int total)
{
	if(ps2PadGetButtonHold(PAD_UP))
		move_selection_back(total, 1);

	else if(ps2PadGetButtonHold(PAD_DOWN))
		move_selection_fwd(total, 1);

	else if (ps2PadGetButtonHold(PAD_LEFT))
		move_selection_back(total, 5);

	else if (ps2PadGetButtonHold(PAD_L1))
		move_selection_back(total, 25);

	else if (ps2PadGetButtonHold(PAD_L2))
		menu_sel = 0;

	else if (ps2PadGetButtonHold(PAD_RIGHT))
		move_selection_fwd(total, 5);

	else if (ps2PadGetButtonHold(PAD_R1))
		move_selection_fwd(total, 25);

	else if (ps2PadGetButtonHold(PAD_R2))
		menu_sel = total - 1;

	else return 0;

	return 1;
}

static void inject_ps1_fake_vmc(const save_entry_t* save)
{
	int r;
	uint8_t* buf;
	uint64_t save_len = 0;
	char outPath[256];

	snprintf(outPath, sizeof(outPath), "%s%s", save->path, save->dir_name);
	get_file_size(outPath, &save_len);
	buf = calloc(1, PS1CARD_SIZE);
	if (!buf)
		return;

	openMemoryCardStream(buf, PS1CARD_SIZE, 0);
	formatMemoryCard();

	buf[0] = 0x51;
	strncpy((char*) &buf[10], save->dir_name, 20);

	//Inject save data
	if ((read_file(outPath, &buf[PS1CARD_HEADER_SIZE], save_len) < 0) ||
		!setSaveBytes(buf, save_len + PS1CARD_HEADER_SIZE, &r))
		LOG("Error injecting: %s", outPath);

	free(buf);
}

/*
 * SELECT on the save database: shows the next platform (all, PS1, PS2).
 * Platforms with nothing to show are skipped, and if nothing loads at all the
 * current list stays.
 */
static void cycleOnlineFilter(save_list_t* save_list)
{
	list_t* list = NULL;
	int filter = online_filter;

	init_loading_screen("Loading saves...");
	for (int i = 0; i < ONLINE_FILTER_COUNT && !list; i++)
	{
		filter = (filter + 1) % ONLINE_FILTER_COUNT;
		list = ReadDatabaseListFiltered(save_list->path, filter);
	}
	stop_loading_screen();

	if (!list)
		return;

	UnloadGameList(save_list->list);
	save_list->list = list;
	sortUserSaves(save_list);
	menu_sel = 0;
	online_filter = filter;
}

static void doSaveMenu(save_list_t * save_list)
{
	if (updatePadSelection(list_count(save_list->list)))
		(void)0;

	else if (ps2PadGetButtonPressed(PAD_CIRCLE))
	{
		SetMenu(MENU_MAIN_SCREEN);
		return;
	}
	else if (ps2PadGetButtonPressed(PAD_CROSS))
	{
		selected_entry = list_get_item(save_list->list, menu_sel);

		if (selected_entry->type == FILE_TYPE_VMC && selected_entry->flags & SAVE_FLAG_VMC)
		{
			if (selected_entry->flags & SAVE_FLAG_PS1)
			{
				strncpy(vmc1_saves.path, selected_entry->path, sizeof(vmc1_saves.path));
				SetMenu(MENU_PS1VMC_SAVES);
			}
			else
			{
				strncpy(vmc2_saves.path, selected_entry->path, sizeof(vmc2_saves.path));
				SetMenu(MENU_PS2VMC_SAVES);
			}

			return;
		}

		if (!selected_entry->codes && !save_list->ReadCodes(selected_entry))
		{
			show_message("%s\n%s", _("No data found in folder:"), selected_entry->path);
			return;
		}

		if (apollo_config.doSort && 
			((save_list->icon_id == cat_bup_png_index) || (save_list->icon_id == cat_db_png_index)))
			list_bubbleSort(selected_entry->codes, &sortCodeList_Compare);

		if ((selected_entry->flags & SAVE_FLAG_MEMCARD) && (selected_entry->flags & SAVE_FLAG_PS1))
			inject_ps1_fake_vmc(selected_entry);

		SetMenu(MENU_PATCHES);
		return;
	}
	else if (ps2PadGetButtonPressed(PAD_TRIANGLE) && save_list->UpdatePath)
	{
		selected_entry = list_get_item(save_list->list, menu_sel);
		if (selected_entry->type != FILE_TYPE_MENU)
		{
			selected_centry = LoadSaveDetails();
			SetMenu(MENU_SAVE_DETAILS);
			return;
		}
	}
	else if (ps2PadGetButtonPressed(PAD_SELECT) && save_list == &online_saves)
	{
		cycleOnlineFilter(save_list);
	}
	else if (ps2PadGetButtonPressed(PAD_SELECT) && 
		(save_list->icon_id == cat_hdd_png_index || save_list->icon_id == cat_usb_png_index || save_list->icon_id == cat_warning_png_index))
	{
		selected_entry = list_get_item(save_list->list, menu_sel);
		if (selected_entry->type != FILE_TYPE_MENU)
			selected_entry->flags ^= SAVE_FLAG_SELECTED;
	}
	// External Saves: with Auto-detect, the source is picked again (cancel keeps the list)
	else if (ps2PadGetButtonPressed(PAD_SQUARE) && (save_list != &usb_saves || select_usb_source()) &&
		!ReloadUserSaves(save_list))
	{
		SetMenu(MENU_MAIN_SCREEN);
		return;
	}

	Draw_UserCheatsMenu(save_list, menu_sel, 0xFF);
}

static void doMainMenu(void)
{
	// Check the pads.
	if(ps2PadGetButtonHold(PAD_LEFT))
		move_selection_back(MENU_CREDITS, 1);

	else if(ps2PadGetButtonHold(PAD_RIGHT))
		move_selection_fwd(MENU_CREDITS, 1);

	else if (ps2PadGetButtonPressed(PAD_CROSS))
	{
		SetMenu(menu_sel+1);
		drawScene();
		return;
	}

	else if(ps2PadGetButtonPressed(PAD_CIRCLE) && show_dialog(DIALOG_TYPE_YESNO, _("Exit the app?")))
		close_app = 1;
	
	Draw_MainMenu();
}

static void doAboutMenu(void)
{
	static int ll = 0;
	// Check the pads.
	if (ps2PadGetButtonPressed(PAD_CIRCLE))
	{
		if (ll)
			music_callback(!(ll & 0x01));

		ll = 0;
		SetMenu(MENU_MAIN_SCREEN);
		return;
	}
	else if (!ll && ps2PadGetButtonPressed(PAD_SELECT))
	{
		ll = (0x02 | apollo_config.music);
		music_callback(0);
	}

	Draw_AboutMenu(ll);
}

static void doOptionsMenu(void)
{
	// Check the pads.
	if(ps2PadGetButtonHold(PAD_UP))
		move_selection_back(menu_options_maxopt, 1);

	else if(ps2PadGetButtonHold(PAD_DOWN))
		move_selection_fwd(menu_options_maxopt, 1);

	else if (ps2PadGetButtonPressed(PAD_CIRCLE))
	{
		// Memory Card writes take a moment: show that the app isn't frozen
		int own_screen = init_loading_screen("Saving settings...");

		save_app_settings(&apollo_config);

		if (own_screen)
			stop_loading_screen();

		SetMenu(MENU_MAIN_SCREEN);
		return;
	}
	else if (ps2PadGetButtonHold(PAD_LEFT))
	{
		if (menu_options[menu_sel].type == APP_OPTION_LIST)
		{
			if (*menu_options[menu_sel].value > 0)
				(*menu_options[menu_sel].value)--;
			else
				*menu_options[menu_sel].value = menu_options_maxsel[menu_sel] - 1;
		}
		else if (menu_options[menu_sel].type == APP_OPTION_INC)
			(*menu_options[menu_sel].value)--;
		
		if (menu_options[menu_sel].type != APP_OPTION_CALL)
			menu_options[menu_sel].callback(*menu_options[menu_sel].value);
	}
	else if (ps2PadGetButtonHold(PAD_RIGHT))
	{
		if (menu_options[menu_sel].type == APP_OPTION_LIST)
		{
			if (*menu_options[menu_sel].value < (menu_options_maxsel[menu_sel] - 1))
				*menu_options[menu_sel].value += 1;
			else
				*menu_options[menu_sel].value = 0;
		}
		else if (menu_options[menu_sel].type == APP_OPTION_INC)
			*menu_options[menu_sel].value += 1;

		if (menu_options[menu_sel].type != APP_OPTION_CALL)
			menu_options[menu_sel].callback(*menu_options[menu_sel].value);
	}
	else if (ps2PadGetButtonPressed(PAD_CROSS))
	{
		if (menu_options[menu_sel].type == APP_OPTION_BOOL)
			menu_options[menu_sel].callback(*menu_options[menu_sel].value);

		else if (menu_options[menu_sel].type == APP_OPTION_CALL)
			menu_options[menu_sel].callback(0);
	}
	
	Draw_OptionsMenu();
}

static void doHexEditor(void)
{
	// Check the pads.
	if(ps2PadGetButtonHold(PAD_UP))
	{
		if (hex_data.pos >= 0x10)
			hex_data.pos -= 0x10;
	}
	else if(ps2PadGetButtonHold(PAD_DOWN))
	{
		if (hex_data.pos + 0x10 < hex_data.size)
			hex_data.pos += 0x10;
	}
	else if (ps2PadGetButtonHold(PAD_LEFT))
	{
		if (hex_data.low_nibble)
			hex_data.low_nibble ^= 1;

		else if (hex_data.pos > 0)
		{
			hex_data.pos--;
			hex_data.low_nibble ^= 1;
		}
	}
	else if (ps2PadGetButtonHold(PAD_RIGHT))
	{
		if (!hex_data.low_nibble)
			hex_data.low_nibble ^= 1;

		else if (hex_data.pos + 1 < hex_data.size)
		{
			hex_data.pos++;
			hex_data.low_nibble ^= 1;
		}
	}
	else if (ps2PadGetButtonHold(PAD_L1))
	{
		hex_data.pos -= 0x140;
		if (hex_data.pos < 0)
			hex_data.pos = 0;
	}
	else if (ps2PadGetButtonHold(PAD_R1))
	{
		if (hex_data.pos + 0x140 < hex_data.size)
			hex_data.pos += 0x140;
	}
	else if (ps2PadGetButtonPressed(PAD_L2))
		hex_data.pos = 0;
	else if (ps2PadGetButtonPressed(PAD_R2))
		hex_data.pos = hex_data.size - 1;

	else if (ps2PadGetButtonPressed(PAD_CIRCLE))
	{
		if (selected_entry->flags & SAVE_FLAG_VMC)
		{
			// Write the changes straight to the memory card save
			if (show_dialog(DIALOG_TYPE_YESNO, _("Save changes to %s?"), strrchr(hex_data.filepath, '/') + 1))
			{
				if (vmc_write_save_file(selected_entry, strrchr(hex_data.filepath, '/') + 1, hex_data.data, hex_data.size))
					selected_entry->flags |= SAVE_FLAG_UPDATED;
				else
					show_message("%s\n%s", _("Error! Couldn't save changes to:"), hex_data.filepath);
			}
		}
		else if (show_dialog(DIALOG_TYPE_YESNO, _("Save changes to %s?"), strrchr(hex_data.filepath, '/') + 1) &&
			(write_buffer(hex_data.filepath, hex_data.data, hex_data.size) == SUCCESS))
		{
//			selected_centry->options[option_index].value[menu_sel][1] = CMD_IMPORT_DATA_FILE;
//			execCodeCommand(selected_centry, selected_centry->options[option_index].value[menu_sel]+1);
		}
		selected_centry->activated = 0;
		free(hex_data.data);

		SetMenu(MENU_PATCHES);
		return;
	}
	else if (ps2PadGetButtonPressed(PAD_CROSS))
	{
		if ((hex_data.data[hex_data.pos] & (0xF0 >> hex_data.low_nibble * 4)) == (0xF0 >> hex_data.low_nibble * 4))
			hex_data.data[hex_data.pos] &= (0x0F << hex_data.low_nibble * 4);
		else
			hex_data.data[hex_data.pos] += (0x10 >> hex_data.low_nibble * 4);
	}
	else if (ps2PadGetButtonPressed(PAD_SQUARE))
	{
		if ((hex_data.data[hex_data.pos] & (0xF0 >> hex_data.low_nibble * 4)) == 0)
			hex_data.data[hex_data.pos] |= (0xF0 >> hex_data.low_nibble * 4);
		else
			hex_data.data[hex_data.pos] -= (0x10 >> hex_data.low_nibble * 4);
	}

	if ((hex_data.pos < hex_data.start) || (hex_data.pos >= hex_data.start + 0x140))
		hex_data.start = (hex_data.pos) & ~15;

	Draw_HexEditor(&hex_data);
}

static int count_code_lines(const char * str)
{
	//Calc max
	int max = 0;

	for(max = 0; *str; ++str)
		max += (*str == '\n');

	if (max <= 0)
		max = 1;

	return max;
}

static void doPatchViewMenu(void)
{
	// Check the pads.
	if (updatePadSelection(count_code_lines(selected_centry->codes)))
		(void)0;

	else if (ps2PadGetButtonPressed(PAD_CIRCLE))
	{
		SetMenu(last_menu_id[MENU_PATCH_VIEW]);
		return;
	}
	
	Draw_CheatsMenu_View(_("Patch view"));
}

static void doCodeOptionsMenu(void)
{
    code_entry_t* code = selected_centry;
	// Check the pads.
	if(ps2PadGetButtonHold(PAD_UP))
		move_selection_back(list_count(selected_centry->options[option_index].opts), 1);

	else if(ps2PadGetButtonHold(PAD_DOWN))
		move_selection_fwd(list_count(selected_centry->options[option_index].opts), 1);

	else if (ps2PadGetButtonPressed(PAD_CIRCLE))
	{
		code->activated = 0;
		SetMenu(last_menu_id[MENU_CODE_OPTIONS]);
		return;
	}
	else if (ps2PadGetButtonPressed(PAD_CROSS))
	{
		code->options[option_index].sel = menu_sel;

		if (code->type == PATCH_COMMAND)
		{
			option_value_t* optval = list_get_item(code->options[option_index].opts, menu_sel);

			if (optval->value[0] == CMD_HEX_EDIT_FILE && selected_entry->flags & SAVE_FLAG_VMC)
			{
				// Edit the save file directly from the memory card
				memset(&hex_data, 0, sizeof(hex_data));
				snprintf(hex_data.filepath, sizeof(hex_data.filepath), "VMC:/%s/%s", selected_entry->dir_name, optval->name);
				// The editor needs at least one byte to put its cursor on
				if (!vmc_read_save_file(selected_entry, optval->name, &hex_data.data, &hex_data.size) || !hex_data.size)
				{
					if (hex_data.data && !hex_data.size)
						free(hex_data.data);

					show_message("%s\n%s", _("Unable to load"), hex_data.filepath);
					SetMenu(last_menu_id[MENU_CODE_OPTIONS]);
					return;
				}

				SetMenu(MENU_HEX_EDITOR);
				return;
			}

			if (optval->value[0] == CMD_HEX_EDIT_FILE)
			{
//				code->options[option_index].value[menu_sel][1] = CMD_DECRYPT_FILE;
//				execCodeCommand(code, code->options[option_index].value[menu_sel]+1);

				memset(&hex_data, 0, sizeof(hex_data));
				snprintf(hex_data.filepath, sizeof(hex_data.filepath), "%s%s", selected_entry->path, optval->name);
				if (read_buffer(hex_data.filepath, &hex_data.data, &hex_data.size) < 0)
				{
					show_message("%s\n%s", _("Unable to load"), hex_data.filepath);
					SetMenu(last_menu_id[MENU_CODE_OPTIONS]);
					return;
				}

				SetMenu(MENU_HEX_EDITOR);
				return;
			}

			execCodeCommand(code, optval->value);
		}

		option_index++;
		
		if (option_index >= code->options_count)
		{
			SetMenu(last_menu_id[MENU_CODE_OPTIONS]);
			return;
		}
		else
			menu_sel = 0;
	}
	
	Draw_CheatsMenu_Options();
}

static void doSaveDetailsMenu(void)
{
	// Check the pads.
	if (updatePadSelection(count_code_lines(selected_centry->codes)))
		(void)0;

	if (ps2PadGetButtonPressed(PAD_CIRCLE))
	{
		SetMenu(last_menu_id[MENU_SAVE_DETAILS]);
		return;
	}
	
	Draw_CheatsMenu_View(selected_entry->name);
}

static void openLanHost(void)
{
	if (online_saves.list)
	{
		UnloadGameList(online_saves.list);
		online_saves.list = NULL;
	}

	SetMenu(MENU_ONLINE_DB);

	// the host's lists couldn't be read: stay here
	if (menu_id != MENU_ONLINE_DB)
	{
		lan_db_url[0] = 0;
		return;
	}

	// SetMenu() only records where a menu was opened from when that isn't the
	// menu it was opened from itself: opened here, from the patch menu, the
	// Online DB would never be recorded as the games' menu, and leaving a game
	// would come back here. Its own way back is the main screen anyway.
	last_menu_id[MENU_ONLINE_DB] = MENU_MAIN_SCREEN;
}

static void doPatchMenu(void)
{
	// Check the pads.
	if (updatePadSelection(list_count(selected_entry->codes)))
		(void)0;

	else if (ps2PadGetButtonPressed(PAD_CIRCLE))
	{
		SetMenu(last_menu_id[MENU_PATCHES]);
		return;
	}
	else if (ps2PadGetButtonPressed(PAD_CROSS))
	{
		selected_centry = list_get_item(selected_entry->codes, menu_sel);

		if (selected_centry->type != PATCH_NULL && !(selected_centry->flags & APOLLO_CODE_FLAG_DISABLED))
			selected_centry->activated = !selected_centry->activated;

		if (selected_centry->type == PATCH_COMMAND)
			execCodeCommand(selected_centry, selected_centry->codes);

		// "LAN Save Sharing: Connect to a host" picked a host: browse it in the save database menu
		if (lan_connect_request)
		{
			lan_connect_request = 0;
			openLanHost();
			return;
		}

		if (selected_centry->activated)
		{
			// Only activate Required codes if a cheat is selected
			if (selected_centry->type == PATCH_GAMEGENIE || selected_centry->type == PATCH_BSD ||
				selected_centry->type == PATCH_PYTHON)
			{
				code_entry_t* code;
				list_node_t* node;

				for (node = list_head(selected_entry->codes); (code = list_get(node)); node = list_next(node))
					if (wildcard_match_icase(code->name, "*(REQUIRED)*") && code->options_count == 0 &&
						!(code->flags & APOLLO_CODE_FLAG_DISABLED))
						code->activated = 1;
			}
			/*
			if (!selected_centry->options)
			{
				int size;
				selected_entry->codes[menu_sel].options = ReadOptions(selected_entry->codes[menu_sel], &size);
				selected_entry->codes[menu_sel].options_count = size;
			}
			*/
			
			if (selected_centry->options)
			{
				option_index = 0;
				SetMenu(MENU_CODE_OPTIONS);
				return;
			}

			if (selected_centry->codes[0] == CMD_DELETE_SAVE)
			{
				selected_centry->activated = 0;
				SetMenu(last_menu_id[MENU_PATCHES]);
				return;
			}

			if (selected_centry->codes[0] == CMD_VIEW_RAW_PATCH)
			{
				selected_centry->activated = 0;
				selected_centry = LoadRawPatch();
				SetMenu(MENU_SAVE_DETAILS);
				return;
			}

			if (selected_centry->codes[0] == CMD_VIEW_DETAILS)
			{
				selected_centry->activated = 0;
				selected_centry = LoadSaveDetails();
				SetMenu(MENU_SAVE_DETAILS);
				return;
			}
		}
	}
	else if (ps2PadGetButtonPressed(PAD_TRIANGLE))
	{
		selected_centry = list_get_item(selected_entry->codes, menu_sel);

		// saves database: the save's full description
		if (selected_entry->flags & (SAVE_FLAG_ONLINE | SAVE_FLAG_OFFLINE))
		{
			selected_centry = LoadOnlineSaveDetails();
			SetMenu(MENU_SAVE_DETAILS);
			return;
		}

		if (selected_centry->type == PATCH_GAMEGENIE || selected_centry->type == PATCH_BSD ||
			selected_centry->type == PATCH_PYTHON)
		{
			SetMenu(MENU_PATCH_VIEW);
			return;
		}
	}
	
	Draw_CheatsMenu_Selection(menu_sel, 0xFFFFFFFF);
}

// Resets new frame
void drawScene(void)
{
	switch (menu_id)
	{
		case MENU_MAIN_SCREEN:
			doMainMenu();
			break;

		case MENU_PS1VMC_SAVES: //PS1 VMC Menu
			doSaveMenu(&vmc1_saves);
			break;

		case MENU_PS2VMC_SAVES: //VMC Menu
			doSaveMenu(&vmc2_saves);
			break;

		case MENU_USB_SAVES: //USB Saves Menu
			doSaveMenu(&usb_saves);
			break;

		case MENU_MEMCARD_SAVES: //HDD Saves Menu
			doSaveMenu(&hdd_saves);
			break;

		case MENU_ONLINE_DB: //Online Cheats Menu
			doSaveMenu(&online_saves);
			break;

		case MENU_FTP_SAVES: //FTP Server Menu
			doSaveMenu(&ftp_saves);
			break;

		case MENU_CREDITS: //About Menu
			doAboutMenu();
			break;

		case MENU_SETTINGS: //Options Menu
			doOptionsMenu();
			break;

		case MENU_USER_BACKUP: //User Backup Menu
			doSaveMenu(&user_backup);
			break;

		case MENU_PATCHES: //Cheats Selection Menu
			doPatchMenu();
			break;

		case MENU_PATCH_VIEW: //Cheat View Menu
			doPatchViewMenu();
			break;

		case MENU_CODE_OPTIONS: //Cheat Option Menu
			doCodeOptionsMenu();
			break;

		case MENU_SAVE_DETAILS: //Save Details Menu
			doSaveDetailsMenu();
			break;

		case MENU_HEX_EDITOR: //Hex Editor Menu
			doHexEditor();
			break;
	}
}
